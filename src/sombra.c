// Sombreados que MuPDF no dibuja en un tiempo razonable (o dibuja mal):
//
//   Tipo 1 (función de dos variables) con función PostScript: se evalúa en el centro de cada píxel con
//   funcion.c. MuPDF la muestrea en una rejilla fija, que no basta para funciones complicadas.
//
//   Tipo 5 (malla de Gouraud en retícula): los vértices se leen según se descomprimen, cada parte del stream
//   en el hilo al que le toque, y cada triángulo se rasteriza por muestreo (2 x 2 muestras por píxel si no
//   hay muchos más triángulos que píxeles; si no, una en el centro). Las mallas pueden plegarse sobre sí
//   mismas y manda el último triángulo del stream: cada muestra guarda, junto a su color, el orden del
//   triángulo que la pintó. Los hilos no tocan las muestras: apuntan lo que pinta su parte, y una etapa en
//   serie lo va aplicando (solo cambia una muestra si el triángulo nuevo va después). El resultado no depende
//   de cuántos hilos haya ni de en qué orden trabajen.
#include "quijote.h"
#include "funcion.h"
#include "inflar.h"
#include <stdatomic.h>
#if defined(__aarch64__) && !defined(SIN_NEON)
#include <arm_neon.h>
#endif

enum { MAX_FUNCIONES = 16 };
static struct {
    Doc *d;
    int num;
    Funcion *f;
} compiladas[MAX_FUNCIONES];
static int ncompiladas;

// Función compilada de un objeto (se conserva: compilar un programa largo cuesta).
static Funcion *funcion_de(Doc *d, const Obj *o) {
    if (!es_dic(o) || !o->dic.num) return NULL;
    for (int i = 0; i < ncompiladas; i++)
        if (compiladas[i].d == d && compiladas[i].num == o->dic.num) return compiladas[i].f;
    double t0 = reloj();
    Funcion *f = funcion_compilar(d, o);
    double ms = (reloj() - t0) * 1e3;
    if (ncompiladas == MAX_FUNCIONES) {
        funcion_liberar(compiladas[0].f);
        memmove(compiladas, compiladas + 1, sizeof compiladas[0] * (MAX_FUNCIONES - 1));
        ncompiladas--;
    }
    compiladas[ncompiladas].d = d;
    compiladas[ncompiladas].num = o->dic.num;
    compiladas[ncompiladas++].f = f;
    if (f)
        traza("función %d compilada en %.1f ms: %d operadores%s%s", o->dic.num, ms, funcion_operadores(f),
              funcion_repeticiones(f) ? ", con bloque reenrollado" : "", funcion_nativa(f) ? " y en código nativo" : "");
    return f;
}

static Doc *doc_tabla;  // documento de la tabla de luminosidad guardada (más abajo)

void sombra_cerrar(void) {
    for (int i = 0; i < ncompiladas; i++) funcion_liberar(compiladas[i].f);
    ncompiladas = 0;
    doc_tabla = NULL;
}

static int componentes(Doc *d, const Obj *sh) {
    Obj *cs = dic_get(d, sh, "ColorSpace");
    return es_nombre(cs, "DeviceRGB") ? 3 : es_nombre(cs, "DeviceGray") ? 1 : 0;
}

static int malla_admitida(Doc *d, const Obj *sh) {
    int64_t pos, len;
    int filtro = flujo_info(d, sh, &pos, &len);
    int bc = (int)num(dic_get(d, sh, "BitsPerCoordinate"), 0), bk = (int)num(dic_get(d, sh, "BitsPerComponent"), 0);
    int fila = (int)num(dic_get(d, sh, "VerticesPerRow"), 0), nc = componentes(d, sh);
    double dec[10];
    if (filtro == FILTRO_OTRO || !nc || dic_crudo(sh, "Function") || fila < 2 || fila > 1000000) return 0;
    if ((bc != 8 && bc != 16 && bc != 24 && bc != 32) || (bk != 8 && bk != 16)) return 0;
    if (!lista_nums(d, dic_get(d, sh, "Decode"), dec, 4 + 2 * nc)) return 0;
    // Las mallas pequeñas las dibuja bien MuPDF; esto es para las que tienen más triángulos que píxeles.
    return len >= (1 << 20);
}

int sombra_admitida(Doc *d, const Obj *sh) {
    int tipo = (int)num(dic_get(d, sh, "ShadingType"), 0);
    if (tipo == 5) return malla_admitida(d, sh) ? 2 : 0;
    if (tipo != 1 || dic_crudo(sh, "Background")) return 0;
    int nc = componentes(d, sh);
    Obj *fn = dic_get(d, sh, "Function");
    if (!nc || !es_flujo(fn)) return 0;
    Funcion *f = funcion_de(d, fn);
    if (!f || funcion_entradas(f) != 2 || funcion_salidas(f) != nc) return 0;
    // Una función corta la muestrea bien MuPDF en su rejilla; una larga, o con un bucle desenrollado, no.
    return funcion_repeticiones(f) || funcion_operadores(f) >= 64 ? 2 : 1;
}

// --------------------------------------------------------------------------------- tipo 1

typedef struct {
    const Funcion *f;
    // Si el dominio cae sobre un rectángulo alineado con los píxeles, cada eje se calcula desde el centro del
    // dominio: (i + 0,5) L / N - L / 2 + C. Es la misma cuenta, pero no arrastra el redondeo con que el PDF
    // escribe la matriz, y en una función caótica (un conjunto de Mandelbrot) eso se nota en el borde.
    int recto;
    double a[2], b[2], largo[2], centro[2];  // por eje: píxel donde empieza y acaba el dominio, L y C
    Mat inv;         // píxeles -> espacio del dominio
    Mat inv_ctm;     // píxeles -> espacio del sombreado (para /BBox)
    double dom[4], caja[4];
    int con_caja, nc;
    int x0, y0, w, h, tareas, lotes;
    atomic_int sig_lote;
    uint8_t *px;
} Plano;


static inline double eje(const Plano *p, int k, double centro_px) {
    double a = p->a[k], b = p->b[k], l = p->largo[k];
    return b > a ? (centro_px - a) * l / (b - a) - l / 2 + p->centro[k] : l / 2 - (centro_px - b) * l / (a - b) + p->centro[k];
}

// Los colores de los puntos que acaba el evaluador, a sus píxeles.
static void pixeles_funcion(void *ctx, const uint32_t *destino, double *const *sal, int n) {
    const Plano *p = ctx;
    for (int i = 0; i < n; i++) {
        uint8_t *q = p->px + (size_t)destino[i] * 4;
        if (p->nc == 3) {
            q[0] = (uint8_t)(sal[0][i] * 255 + 0.5);
            q[1] = (uint8_t)(sal[1][i] * 255 + 0.5);
            q[2] = (uint8_t)(sal[2][i] * 255 + 0.5);
        } else
            q[0] = q[1] = q[2] = (uint8_t)(sal[0][i] * 255 + 0.5);
        q[3] = 255;
    }
}

// Cada tarea va tomando lotes de filas y dándoselos a su evaluador. Un lote no son filas seguidas sino
// salteadas (la b, la b + lotes, la b + 2 lotes...): las zonas caras de una función suelen ir juntas, y así a
// todos los lotes les toca una parte parecida.
static void tarea_funcion(void *datos, size_t k) {
    (void)k;
    Plano *p = datos;
    size_t cap = (size_t)((p->h + p->lotes - 1) / p->lotes) * (size_t)p->w;
    double *mem = xmalloc(sizeof(double) * cap * 2);
    uint32_t *donde = xmalloc(sizeof(uint32_t) * cap);
    double *xs = mem, *ys = mem + cap;
    const double *ent[2] = {xs, ys};
    Evaluador *ev = evaluador_nuevo(p->f, pixeles_funcion, p);
    for (;;) {
        int lote = atomic_fetch_add_explicit(&p->sig_lote, 1, memory_order_relaxed);
        if (lote >= p->lotes) break;
        size_t n = 0;
        for (int y = lote; y < p->h; y += p->lotes) {
            double py = p->y0 + y + 0.5;
            for (int x = 0; x < p->w; x++) {
                double px = p->x0 + x + 0.5, u, v;
                if (p->recto) {
                    u = eje(p, 0, px);
                    v = eje(p, 1, py);
                } else
                    mat_pt(p->inv, px, py, &u, &v);
                if (u < p->dom[0] || u > p->dom[1] || v < p->dom[2] || v > p->dom[3]) continue;
                if (p->con_caja) {
                    double a, b;
                    mat_pt(p->inv_ctm, px, py, &a, &b);
                    if (a < p->caja[0] || a > p->caja[2] || b < p->caja[1] || b > p->caja[3]) continue;
                }
                xs[n] = u;
                ys[n] = v;
                donde[n++] = (uint32_t)((size_t)y * (size_t)p->w + (size_t)x);
            }
        }
        evaluador_poner(ev, ent, donde, n);
    }
    evaluador_terminar(ev);
    free(mem);
    free(donde);
}

static int dibujar_funcion(Doc *d, const Obj *sh, Mat ctm, int x0, int y0, int w, int h, Textura *t) {
    Plano p = {.x0 = x0, .y0 = y0, .w = w, .h = h, .nc = componentes(d, sh)};
    p.f = funcion_de(d, dic_get(d, sh, "Function"));
    if (!p.f) return 0;
    double m[6] = {1, 0, 0, 1, 0, 0};
    p.dom[0] = p.dom[2] = 0;
    p.dom[1] = p.dom[3] = 1;
    Obj *o;
    if ((o = dic_get(d, sh, "Domain")) && !lista_nums(d, o, p.dom, 4)) return 0;
    if ((o = dic_get(d, sh, "Matrix")) && !lista_nums(d, o, m, 6)) return 0;
    if ((o = dic_get(d, sh, "BBox"))) {
        if (!lista_nums(d, o, p.caja, 4)) return 0;
        p.con_caja = 1;
    }
    Mat total = mat_mul((Mat){m[0], m[1], m[2], m[3], m[4], m[5]}, ctm);
    if (!mat_inv(total, &p.inv) || !mat_inv(ctm, &p.inv_ctm)) return 0;
    if (total.b == 0 && total.c == 0) {
        p.recto = 1;
        for (int k = 0; k < 2; k++) {
            double escala = k ? total.d : total.a, tras = k ? total.f : total.e;
            p.a[k] = escala * p.dom[2 * k] + tras;
            p.b[k] = escala * p.dom[2 * k + 1] + tras;
            // A menos de una millonésima de un píxel entero, es que el borde cae justo ahí.
            if (fabs(p.a[k] - round(p.a[k])) < 1e-6) p.a[k] = round(p.a[k]);
            if (fabs(p.b[k] - round(p.b[k])) < 1e-6) p.b[k] = round(p.b[k]);
            p.largo[k] = p.dom[2 * k + 1] - p.dom[2 * k];
            p.centro[k] = (p.dom[2 * k] + p.dom[2 * k + 1]) / 2;
            if (p.a[k] == p.b[k]) p.recto = 0;
        }
    }
    t->w = w;
    t->h = h;
    t->n = 4;
    t->px = p.px = xcalloc((size_t)w * (size_t)h, 4);
    double t0 = reloj();
    atomic_init(&p.sig_lote, 0);
    // Lotes de unos 4000 puntos, y al menos cuatro por núcleo para que el reparto se equilibre solo.
    p.lotes = MAX(1, MIN(h, MAX(4 * nucleos(), (int)((size_t)w * (size_t)h / 4096))));
    p.tareas = MAX(1, MIN(p.lotes, nucleos()));
    paralelo((size_t)p.tareas, &p, tarea_funcion);
    traza("sombreado de función: %d x %d evaluado en %.1f ms", w, h, (reloj() - t0) * 1e3);
    return 1;
}

// --------------------------------------------------------------------------------- tipo 5

typedef VEC(uint64_t) Toques;

typedef struct {
    // Formato de un vértice en el stream.
    int bc, bk, nc, reg, fila;
    double dec[10];
    Mat ctm;                       // espacio del sombreado -> muestras
    double kx[3], ky[3], kc[3][2]; // de los enteros del stream a muestras y a color, ya todo junto
    int w, h, S;                   // muestras: w x h, S por lado de píxel
    // Por muestra: (orden del triángulo + 1) << 24 | color; 0 si no está pintada. Las mallas se pliegan sobre sí
    // mismas y manda el último triángulo del stream: solo se escribe si el nuevo va después del que hay.
    uint64_t *z;
    // Muestras que tocan los triángulos de cada parte del stream (por ranura de la tubería): posición y valor.
    // Las apuntan los hilos, cada uno en la lista de su parte, y se llevan a `z` en la etapa en serie, de modo
    // que nadie se disputa esa memoria.
    Toques toques[FLUJO_RANURAS + 1];
    // Un bit por muestra, también por ranura: las que ya ha tocado un triángulo posterior de la misma parte.
    uint64_t *vistas[FLUJO_RANURAS + 1];
    int con_caja;
    double caja[4];
    Mat inv_ctm;
    // Costura entre dos partes del stream: la última fila completa de la anterior y lo que hubiera de la siguiente.
    uint8_t *costura;
    size_t ncostura;
    uint64_t fila_costura;  // fila de la retícula con la que empieza `costura`
    int hay_costura;
    uint8_t *salida;
    int wpx;
} Malla;

// Una fila de la retícula, con cada campo en su lista (así se miran varios cuadriláteros de una vez).
typedef struct {
    float *x, *y, *c[3];
} FilaMalla;

// Decodifica una fila de la retícula.
static void fila_de(const Malla *m, const uint8_t *p, FilaMalla *v) {
    int nb = m->bc / 8, n16 = m->bk == 16;
    for (int i = 0; i < m->fila; i++) {
        uint32_t cx = 0, cy = 0;
        for (int k = 0; k < nb; k++) cx = cx << 8 | *p++;
        for (int k = 0; k < nb; k++) cy = cy << 8 | *p++;
        v->x[i] = (float)(m->kx[0] * cx + m->kx[1] * cy + m->kx[2]);
        v->y[i] = (float)(m->ky[0] * cx + m->ky[1] * cy + m->ky[2]);
        for (int k = 0; k < m->nc; k++) {
            uint32_t c = *p++;
            if (n16) c = c << 8 | *p++;
            v->c[k][i] = (float)(m->kc[k][0] + c * m->kc[k][1]);
        }
        if (m->nc == 1) v->c[1][i] = v->c[2][i] = v->c[0][i];
    }
}

// Medio triángulo ya preparado para probar muestras: origen, lados, inversa del determinante y su caja.
typedef struct {
    float ox, oy, bx, by, cx, cy, inv;
    int x0, x1, y0, y1;  // muestras que puede contener (vacío si no hay ninguna o el triángulo es degenerado)
} Lado;

static inline Lado preparar_triangulo(const Malla *m, float ax, float ay, float bx, float by, float cx, float cy) {
    Lado t = {.ox = ax, .oy = ay, .bx = bx - ax, .by = by - ay, .cx = cx - ax, .cy = cy - ay, .x0 = 1, .x1 = 0};
    float minx = fminf(ax, fminf(bx, cx)), maxx = fmaxf(ax, fmaxf(bx, cx));
    float miny = fminf(ay, fminf(by, cy)), maxy = fmaxf(ay, fmaxf(by, cy));
    float det = t.bx * t.cy - t.cx * t.by;
    if (!(maxx >= 0 && maxy >= 0 && minx <= m->w - 1 && miny <= m->h - 1) || det == 0) return t;
    t.inv = 1 / det;
    t.x0 = (int)ceilf(fmaxf(minx, 0));
    t.x1 = (int)floorf(fminf(maxx, (float)(m->w - 1)));
    t.y0 = (int)ceilf(fmaxf(miny, 0));
    t.y1 = (int)floorf(fminf(maxy, (float)(m->h - 1)));
    return t;
}

// ¿Cae la muestra (x, y) dentro? Deja en u y v sus coordenadas respecto a los dos lados.
static inline int dentro_de(const Lado *t, int x, int y, float *u, float *v) {
    float px = (float)x - t->ox, py = (float)y - t->oy;
    *u = (px * t->cy - py * t->cx) * t->inv;
    *v = (py * t->bx - px * t->by) * t->inv;
    return (x >= t->x0) & (x <= t->x1) & (y >= t->y0) & (y <= t->y1) & !(*u < 0 || *v < 0 || *u + *v > 1);
}

// Apunta las muestras cuyo centro cae en el cuadrilátero i entre dos filas: son dos triángulos, (a, b, c) y
// (b, d, c), y donde se pisan manda el segundo, que va después en el stream. [x0, x1] x [y0, y1] son las muestras
// que puede tocar. Los cuadriláteros de una parte se recorren del último al primero: una muestra que ya tocó
// otro (`vistas`) queda debajo y no hay ni que calcular su color.
static inline void cuadrilatero(const Malla *m, Toques *toques, uint64_t *vistas, uint64_t orden, const FilaMalla *arriba,
                                const FilaMalla *abajo, int i, int x0, int x1, int y0, int y1) {
    Lado t0 = preparar_triangulo(m, arriba->x[i], arriba->y[i], arriba->x[i + 1], arriba->y[i + 1], abajo->x[i], abajo->y[i]);
    Lado t1 = preparar_triangulo(m, arriba->x[i + 1], arriba->y[i + 1], abajo->x[i + 1], abajo->y[i + 1], abajo->x[i], abajo->y[i]);
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++) {
            float u0, v0, u1, v1;
            int en0 = dentro_de(&t0, x, y, &u0, &v0), en1 = dentro_de(&t1, x, y, &u1, &v1);
            if (!(en0 | en1)) continue;
            if (m->con_caja) {
                double sx, sy;
                mat_pt(m->inv_ctm, x + 0.5, y + 0.5, &sx, &sy);
                if (sx < m->caja[0] || sx > m->caja[2] || sy < m->caja[1] || sy > m->caja[3]) continue;
            }
            size_t donde = (size_t)y * (size_t)m->w + (size_t)x;
            uint64_t bit = (uint64_t)1 << (donde & 63);
            if (vistas[donde >> 6] & bit) continue;
            vistas[donde >> 6] |= bit;
            // Color: el del vértice de origen más lo que aportan los otros dos.
            const FilaMalla *fa = arriba, *fb = en1 ? abajo : arriba, *fc = abajo;
            int ia = en1 ? i + 1 : i, ib = i + 1, ic = i;
            float u = en1 ? u1 : u0, v = en1 ? v1 : v0;
            uint64_t nuevo = orden + (uint64_t)en1;
            for (int k = 0; k < 3; k++) {
                float ca = fa->c[k][ia];
                float val = ca + u * (fb->c[k][ib] - ca) + v * (fc->c[k][ic] - ca);
                int e = (int)(val + 0.5f);
                nuevo = nuevo << 8 | (uint64_t)(e < 0 ? 0 : e > 255 ? 255 : e);
            }
            vec_hueco(*toques, 2);
            toques->v[toques->n++] = (uint64_t)donde;
            toques->v[toques->n++] = nuevo;
        }
}

// Los cuadriláteros entre la fila r de la retícula y la siguiente, del último al primero.
static void par_de_filas(const Malla *m, Toques *toques, uint64_t *vistas, uint64_t r, const FilaMalla *arriba, const FilaMalla *abajo) {
    const int n = m->fila - 1;  // cuadriláteros
    const uint64_t base = r * (uint64_t)n * 2 + 1;
    int i = n;
#if defined(__aarch64__) && !defined(SIN_NEON)
    // Muchos cuadriláteros de una malla densa no contienen el centro de ninguna muestra: se miran de cuatro en
    // cuatro las muestras que puede tocar la caja de cada uno, y solo se sigue con los que tienen alguna.
    const float32x4_t cero = vdupq_n_f32(0), wmax = vdupq_n_f32((float)(m->w - 1)), hmax = vdupq_n_f32((float)(m->h - 1));
    for (; i >= 4; i -= 4) {
        const int j = i - 4;
        float32x4_t ax = vld1q_f32(arriba->x + j), bx = vld1q_f32(arriba->x + j + 1), cx = vld1q_f32(abajo->x + j), dx = vld1q_f32(abajo->x + j + 1);
        float32x4_t ay = vld1q_f32(arriba->y + j), by = vld1q_f32(arriba->y + j + 1), cy = vld1q_f32(abajo->y + j), dy = vld1q_f32(abajo->y + j + 1);
        float32x4_t minx = vminq_f32(vminq_f32(ax, bx), vminq_f32(cx, dx)), maxx = vmaxq_f32(vmaxq_f32(ax, bx), vmaxq_f32(cx, dx));
        float32x4_t miny = vminq_f32(vminq_f32(ay, by), vminq_f32(cy, dy)), maxy = vmaxq_f32(vmaxq_f32(ay, by), vmaxq_f32(cy, dy));
        float32x4_t fx0 = vrndpq_f32(vmaxq_f32(minx, cero)), fx1 = vrndmq_f32(vminq_f32(maxx, wmax));
        float32x4_t fy0 = vrndpq_f32(vmaxq_f32(miny, cero)), fy1 = vrndmq_f32(vminq_f32(maxy, hmax));
        uint32x4_t hay = vandq_u32(vcleq_f32(fx0, fx1), vcleq_f32(fy0, fy1));
        uint64_t mascara = vget_lane_u64(vreinterpret_u64_u16(vmovn_u32(hay)), 0);
        if (!mascara) continue;
        int32_t x0[4], x1[4], y0[4], y1[4];
        vst1q_s32(x0, vcvtq_s32_f32(fx0));
        vst1q_s32(x1, vcvtq_s32_f32(fx1));
        vst1q_s32(y0, vcvtq_s32_f32(fy0));
        vst1q_s32(y1, vcvtq_s32_f32(fy1));
        for (int k = 3; k >= 0; k--)
            if (mascara >> (16 * k) & 1) cuadrilatero(m, toques, vistas, base + 2 * (uint64_t)(j + k), arriba, abajo, j + k, x0[k], x1[k], y0[k], y1[k]);
    }
#endif
    for (i--; i >= 0; i--) {
        float minx = fminf(fminf(arriba->x[i], arriba->x[i + 1]), fminf(abajo->x[i], abajo->x[i + 1]));
        float maxx = fmaxf(fmaxf(arriba->x[i], arriba->x[i + 1]), fmaxf(abajo->x[i], abajo->x[i + 1]));
        float miny = fminf(fminf(arriba->y[i], arriba->y[i + 1]), fminf(abajo->y[i], abajo->y[i + 1]));
        float maxy = fmaxf(fmaxf(arriba->y[i], arriba->y[i + 1]), fmaxf(abajo->y[i], abajo->y[i + 1]));
        float fx0 = ceilf(fmaxf(minx, 0)), fx1 = floorf(fminf(maxx, (float)(m->w - 1)));
        float fy0 = ceilf(fmaxf(miny, 0)), fy1 = floorf(fminf(maxy, (float)(m->h - 1)));
        if (fx0 <= fx1 && fy0 <= fy1) cuadrilatero(m, toques, vistas, base + 2 * (uint64_t)i, arriba, abajo, i, (int)fx0, (int)fx1, (int)fy0, (int)fy1);
    }
}

// Lleva a `z` las muestras apuntadas: gana el triángulo que va después en el stream.
static void aplicar(Malla *m, Toques *toques) {
    uint64_t *restrict z = m->z;
    const uint64_t *restrict t = toques->v;
    for (size_t i = 0; i < toques->n; i += 2)
        if (t[i + 1] > z[t[i]]) z[t[i]] = t[i + 1];
    toques->n = 0;
}

// Apunta lo que pintan los pares de filas seguidas que hay en `filas` filas completas, empezando por la fila r0.
// `n` es la ranura cuyas listas se usan.
static void pintar_filas(Malla *m, int n, const uint8_t *datos, uint64_t r0, size_t filas) {
    if (filas < 2) return;
    size_t ancho = (size_t)m->reg * (size_t)m->fila, palabras = ((size_t)m->w * (size_t)m->h + 63) / 64;
    if (!m->vistas[n]) m->vistas[n] = xmalloc(sizeof(uint64_t) * palabras);
    memset(m->vistas[n], 0, sizeof(uint64_t) * palabras);
    float *mem = xmalloc(sizeof(float) * 10 * (size_t)(m->fila + 4));
    FilaMalla f[2];
    for (int k = 0; k < 2; k++) {
        float *q = mem + (size_t)k * 5 * (size_t)(m->fila + 4);
        f[k].x = q;
        f[k].y = q + (m->fila + 4);
        for (int c = 0; c < 3; c++) f[k].c[c] = q + (size_t)(2 + c) * (size_t)(m->fila + 4);
    }
    // De la última fila a la primera: lo que va después en el stream tapa lo anterior.
    fila_de(m, datos + (filas - 1) * ancho, &f[(filas - 1) & 1]);
    for (size_t j = filas - 1; j-- > 0;) {
        fila_de(m, datos + j * ancho, &f[j & 1]);
        par_de_filas(m, m->toques + n, m->vistas[n], r0 + j, &f[j & 1], &f[(j + 1) & 1]);
    }
    free(mem);
}

// Etapa en paralelo: los pares de filas que están enteros dentro de la parte.
static void mapa_malla(void *ctx, const Parte *p) {
    Malla *m = ctx;
    uint64_t ancho = (uint64_t)m->reg * (uint64_t)m->fila;
    uint64_t a = (p->pos + ancho - 1) / ancho, b = (p->pos + p->n) / ancho;  // filas completas: [a, b)
    if (b > a + 1) pintar_filas(m, p->ranura, p->datos + (a * ancho - p->pos), a, (size_t)(b - a));
}

// Etapa en serie: los pares de filas que quedan a caballo entre la parte anterior y esta, y llevar a las
// muestras lo que apuntó la parte.
static int orden_malla(void *ctx, const Parte *p) {
    Malla *m = ctx;
    uint64_t ancho = (uint64_t)m->reg * (uint64_t)m->fila;
    uint64_t a = (p->pos + ancho - 1) / ancho, b = (p->pos + p->n) / ancho;
    Toques *costura = m->toques + FLUJO_RANURAS;
    aplicar(m, m->toques + p->ranura);
    if (b <= a) {
        // Ni una fila completa: todo a la costura.
        if (!m->hay_costura) {
            m->hay_costura = 1;
            m->fila_costura = p->pos / ancho;
            m->ncostura = 0;
            // (Solo puede pasar al principio del stream o con filas mayores que una parte.)
            if (p->pos % ancho) return -1;
        }
        m->costura = xrealloc(m->costura, m->ncostura + p->n + 1);
        memcpy(m->costura + m->ncostura, p->datos, p->n);
        m->ncostura += p->n;
        size_t filas = m->ncostura / ancho;
        if (filas >= 2) {
            pintar_filas(m, FLUJO_RANURAS, m->costura, m->fila_costura, filas);
            aplicar(m, costura);
            memmove(m->costura, m->costura + (filas - 1) * ancho, m->ncostura - (filas - 1) * ancho);
            m->ncostura -= (filas - 1) * ancho;
            m->fila_costura += filas - 1;
        }
        return 0;
    }
    if (m->hay_costura) {
        // La costura llega hasta la primera fila completa de esta parte, incluida.
        size_t mas = (size_t)((a + 1) * ancho - p->pos);
        m->costura = xrealloc(m->costura, m->ncostura + mas + 1);
        memcpy(m->costura + m->ncostura, p->datos, mas);
        m->ncostura += mas;
        pintar_filas(m, FLUJO_RANURAS, m->costura, m->fila_costura, m->ncostura / ancho);
        aplicar(m, costura);
    }
    // Para la siguiente: la última fila completa y lo que venga detrás.
    size_t desde = (size_t)((b - 1) * ancho - p->pos);
    m->ncostura = p->n - desde;
    m->costura = xrealloc(m->costura, m->ncostura + 1);
    memcpy(m->costura, p->datos + desde, m->ncostura);
    m->fila_costura = b - 1;
    m->hay_costura = 1;
    return 0;
}

static void tarea_promediar(void *datos, size_t y) {
    Malla *m = datos;
    int S = m->S, area = S * S, w = m->wpx;
    for (int x = 0; x < w; x++) {
        unsigned suma[4] = {0, 0, 0, 0};
        for (int j = 0; j < S; j++)
            for (int i = 0; i < S; i++) {
                uint64_t v = m->z[(y * (size_t)S + (size_t)j) * (size_t)m->w + (size_t)(x * S + i)];
                if (!v) continue;
                suma[0] += (unsigned)(v >> 16) & 255;
                suma[1] += (unsigned)(v >> 8) & 255;
                suma[2] += (unsigned)v & 255;
                suma[3] += 255;
            }
        uint8_t *q = m->salida + (y * (size_t)w + (size_t)x) * 4;
        for (int k = 0; k < 4; k++) q[k] = (uint8_t)((suma[k] + (unsigned)area / 2) / (unsigned)area);
    }
}

static int dibujar_malla(Doc *d, const Obj *sh, Mat ctm, int x0, int y0, int w, int h, Textura *t) {
    Malla m = {0};
    int64_t pos, len;
    int filtro = flujo_info(d, sh, &pos, &len);
    m.bc = (int)num(dic_get(d, sh, "BitsPerCoordinate"), 0);
    m.bk = (int)num(dic_get(d, sh, "BitsPerComponent"), 0);
    m.fila = (int)num(dic_get(d, sh, "VerticesPerRow"), 0);
    m.nc = componentes(d, sh);
    if (filtro == FILTRO_OTRO || !lista_nums(d, dic_get(d, sh, "Decode"), m.dec, 4 + 2 * m.nc)) return 0;
    m.reg = 2 * m.bc / 8 + m.nc * m.bk / 8;
    // Dos por dos muestras por píxel mientras salga a cuenta; con decenas de triángulos por píxel el coste
    // es el de las muestras tocadas y se queda en una, en el centro.
    double triangulos = 2.0 * (double)len / m.reg * (filtro == FILTRO_FLATE ? 1.2 : 1);
    m.S = (size_t)w * (size_t)h <= ((size_t)1 << 22) && triangulos <= 8.0 * w * h ? 2 : 1;
    m.w = w * m.S;
    m.h = h * m.S;
    // Sombreado -> muestras de la ventana.
    m.ctm = mat_mul(ctm, (Mat){m.S, 0, 0, m.S, -(double)x0 * m.S, -(double)y0 * m.S});
    Obj *bb = dic_get(d, sh, "BBox");
    if (bb) {
        if (!lista_nums(d, bb, m.caja, 4) || !mat_inv(m.ctm, &m.inv_ctm)) return 0;
        if (m.caja[0] > m.caja[2]) { double t0 = m.caja[0]; m.caja[0] = m.caja[2]; m.caja[2] = t0; }
        if (m.caja[1] > m.caja[3]) { double t0 = m.caja[1]; m.caja[1] = m.caja[3]; m.caja[3] = t0; }
        m.con_caja = 1;
    }
    // Enteros del stream -> muestras (con los centros en (i + 0,5)) y -> color de 0 a 255.
    double maxc = m.bc == 32 ? 4294967295.0 : (double)((1u << m.bc) - 1), maxk = m.bk == 16 ? 65535.0 : 255.0;
    double sx = (m.dec[1] - m.dec[0]) / maxc, sy = (m.dec[3] - m.dec[2]) / maxc;
    m.kx[0] = m.ctm.a * sx;
    m.kx[1] = m.ctm.c * sy;
    m.kx[2] = m.ctm.a * m.dec[0] + m.ctm.c * m.dec[2] + m.ctm.e - 0.5;
    m.ky[0] = m.ctm.b * sx;
    m.ky[1] = m.ctm.d * sy;
    m.ky[2] = m.ctm.b * m.dec[0] + m.ctm.d * m.dec[2] + m.ctm.f - 0.5;
    for (int k = 0; k < m.nc; k++) {
        m.kc[k][0] = 255 * m.dec[4 + 2 * k];
        m.kc[k][1] = 255 * (m.dec[5 + 2 * k] - m.dec[4 + 2 * k]) / maxk;
    }
    // El orden de un triángulo debe caber en los 40 bits altos de cada muestra.
    size_t ancho = (size_t)m.reg * (size_t)m.fila;
    if ((double)len * 8 / (double)ancho * (double)m.fila * 2 > 5e11) return 0;
    m.z = xcalloc((size_t)m.w * (size_t)m.h, sizeof *m.z);
    double t0 = reloj();
    FlujoCfg cfg = {.fd = doc_fd(d), .pos = pos, .len = len, .flate = filtro == FILTRO_FLATE, .trozo = 512 * 1024,
                    .mapa = mapa_malla, .orden = orden_malla, .ctx = &m};
    int r = flujo_tuberia(&cfg);
    traza("malla: %d partes (%d tramos, %d descartados, %d seguidas) en %.1f ms; entre todos los hilos: leer %.0f, decodificar %.0f, "
          "coser %.0f, pintar %.0f, costuras %.0f, espera %.0f ms", flujo_estad.partes, flujo_estad.tramos_ok, flujo_estad.tramos_descartados,
          flujo_estad.seguidas, (reloj() - t0) * 1e3, flujo_estad.t_leer * 1e3, flujo_estad.t_decodificar * 1e3,
          flujo_estad.t_coser * 1e3, flujo_estad.t_mapa * 1e3, flujo_estad.t_orden * 1e3, flujo_estad.t_espera * 1e3);
    free(m.costura);
    for (int i = 0; i <= FLUJO_RANURAS; i++) {
        free(m.toques[i].v);
        free(m.vistas[i]);
    }
    if (r) {
        free(m.z);
        return 0;
    }
    // Promediar las muestras de cada píxel. Alfa = fracción de muestras pintadas; color premultiplicado.
    t->w = w;
    t->h = h;
    t->n = 4;
    t->px = xmalloc((size_t)w * (size_t)h * 4);
    m.salida = t->px;
    m.wpx = w;
    paralelo((size_t)h, &m, tarea_promediar);
    free(m.z);
    return 1;
}

// --------------------------------------------------------------------------------- tipos 2 y 3, como máscara

// Evalúa en t una función de una variable de tipo 2 (exponencial), 3 (por tramos) o 4. Devuelve cuántas
// salidas da (como mucho `max`), o 0 si no es de esas.
static int evaluar_1d(Doc *d, const Obj *f, double t, double *sal, int max, int prof) {
    double dom[2] = {0, 1};
    if (!es_dic(f) || prof > 8 || !lista_nums(d, dic_get(d, f, "Domain"), dom, 2)) return 0;
    t = fmin(fmax(t, dom[0]), dom[1]);
    int tipo = (int)num(dic_get(d, f, "FunctionType"), -1), n = 0;
    if (tipo == 2) {
        Obj *c0 = dic_get(d, f, "C0"), *c1 = dic_get(d, f, "C1");
        n = c0 ? (es_lista(c0) ? c0->lista.n : 0) : c1 && es_lista(c1) ? c1->lista.n : 1;
        double a[4] = {0, 0, 0, 0}, b[4] = {1, 1, 1, 1}, e = num(dic_get(d, f, "N"), 1);
        if (n < 1 || n > 4 || n > max || (c0 && !lista_nums(d, c0, a, n)) || (c1 && !lista_nums(d, c1, b, n))) return 0;
        double p = e == 1 ? t : pow(t, e);
        for (int i = 0; i < n; i++) sal[i] = a[i] + p * (b[i] - a[i]);
    } else if (tipo == 3) {
        Obj *fs = dic_get(d, f, "Functions"), *lim = dic_get(d, f, "Bounds"), *cod = dic_get(d, f, "Encode");
        int k = es_lista(fs) ? fs->lista.n : 0;
        double limites[33], codigo[64];
        if (k < 1 || k > 32 || !es_lista(lim) || lim->lista.n != k - 1 || !lista_nums(d, cod, codigo, 2 * k)) return 0;
        if (k > 1 && !lista_nums(d, lim, limites + 1, k - 1)) return 0;
        limites[0] = dom[0];
        limites[k] = dom[1];
        int i = 0;
        while (i < k - 1 && t >= limites[i + 1]) i++;
        double ancho = limites[i + 1] - limites[i], u = ancho > 0 ? (t - limites[i]) / ancho : 0;
        n = evaluar_1d(d, lista_get(d, fs, i), codigo[2 * i] + u * (codigo[2 * i + 1] - codigo[2 * i]), sal, max, prof + 1);
    } else if (tipo == 4) {
        const Funcion *g = funcion_de(d, f);
        if (!g || funcion_entradas(g) != 1 || funcion_salidas(g) > max) return 0;
        const double *ent[1] = {&t};
        double *out[4] = {sal, sal + 1, sal + 2, sal + 3};
        funcion_evaluar(g, ent, out, 1);
        return funcion_salidas(g);
    } else
        return 0;
    double rango[8];
    Obj *r = dic_get(d, f, "Range");
    if (r && n && lista_nums(d, r, rango, 2 * n))
        for (int i = 0; i < n; i++) sal[i] = fmin(fmax(sal[i], rango[2 * i]), rango[2 * i + 1]);
    return n;
}

enum { TABLA = 1024 };

typedef struct {
    int radial, w, h, con_caja;
    double c[6], ext[2], caja[4];
    Mat inv;               // píxeles -> espacio del sombreado
    float lum[TABLA + 2];  // luminosidad a lo largo del eje, de 0 a 255
    uint8_t *px;
    int filas;
} Eje;

// Parámetro s del punto (X, Y) a lo largo del eje, o un valor negativo enorme si el sombreado no lo pinta.
static double parametro(const Eje *e, double X, double Y) {
    double dx = e->c[3] - e->c[0], dy = e->c[4] - e->c[1], dr = e->c[5] - e->c[2];
    double px = X - e->c[0], py = Y - e->c[1], s;
    if (!e->radial) {
        double a = dx * dx + dy * dy;
        if (!(a > 0)) return -1e30;
        s = (px * dx + py * dy) / a;
    } else {
        // El círculo de parámetro s pasa por el punto: a s² - 2 b s + c = 0. Vale la raíz mayor con radio no
        // negativo que caiga en [0, 1] o en un lado que se prolongue.
        double a = dx * dx + dy * dy - dr * dr, b = px * dx + py * dy + e->c[2] * dr, c = px * px + py * py - e->c[2] * e->c[2];
        double r[2];
        int n = 0, ok = 0;
        if (fabs(a) < 1e-12 * (dx * dx + dy * dy + dr * dr + 1e-300)) {
            if (b != 0) r[n++] = c / (2 * b);
        } else {
            double disc = b * b - a * c;
            if (disc < 0) return -1e30;
            double raiz = sqrt(disc);
            r[0] = (b + raiz) / a;
            r[1] = (b - raiz) / a;
            if (r[0] < r[1]) {
                double t = r[0];
                r[0] = r[1];
                r[1] = t;
            }
            n = 2;
        }
        for (int k = 0; k < n && !ok; k++) {
            s = r[k];
            ok = e->c[2] + s * dr >= 0 && (s >= 0 || e->ext[0]) && (s <= 1 || e->ext[1]);
        }
        if (!ok) return -1e30;
    }
    if ((s < 0 && !e->ext[0]) || (s > 1 && !e->ext[1])) return -1e30;
    return s;
}

static void tarea_eje(void *datos, size_t parte) {
    const Eje *e = datos;
    int y0 = (int)parte * e->filas, y1 = MIN(e->h, y0 + e->filas);
    double dx = e->c[3] - e->c[0], dy = e->c[4] - e->c[1], dr = e->c[5] - e->c[2];
    // Círculos concéntricos: lo corriente, y sale con una raíz por píxel que el compilador vectoriza.
    int concentrico = e->radial && dx == 0 && dy == 0 && dr != 0 && !e->con_caja;
    float *s = xmalloc(sizeof(float) * (size_t)e->w);
    for (int y = y0; y < y1; y++) {
        uint8_t *q = e->px + (size_t)y * (size_t)e->w;
        if (concentrico) {
            float X0 = (float)(e->inv.a * 0.5 + e->inv.c * (y + 0.5) + e->inv.e - e->c[0]);
            float Y0 = (float)(e->inv.b * 0.5 + e->inv.d * (y + 0.5) + e->inv.f - e->c[1]);
            float ax = (float)e->inv.a, bx = (float)e->inv.b, r0 = (float)e->c[2], idr = (float)(1 / dr);
            float lo = e->ext[0] ? -1e30f : 0, hi = e->ext[1] ? 1e30f : 1;
            for (int x = 0; x < e->w; x++) {
                float X = X0 + (float)x * ax, Y = Y0 + (float)x * bx;
                float v = (sqrtf(X * X + Y * Y) - r0) * idr;
                s[x] = v < lo || v > hi ? -1e30f : v;
            }
        } else
            for (int x = 0; x < e->w; x++) {
                double X, Y;
                mat_pt(e->inv, x + 0.5, y + 0.5, &X, &Y);
                int fuera = e->con_caja && (X < e->caja[0] || X > e->caja[2] || Y < e->caja[1] || Y > e->caja[3]);
                s[x] = fuera ? -1e30f : (float)parametro(e, X, Y);
            }
        for (int x = 0; x < e->w; x++) {
            if (s[x] < -1e29f) {
                q[x] = 0;
                continue;
            }
            float t = fminf(fmaxf(s[x], 0), 1) * TABLA;
            int i = (int)t;
            float f = t - (float)i;
            q[x] = (uint8_t)(e->lum[i] + f * (e->lum[i + 1] - e->lum[i]) + 0.5f);
        }
    }
    free(s);
}

// Luminosidad (0 a 255) de un sombreado axial o radial sobre fondo negro en cada píxel de w x h: lo que vale
// como máscara suave. Devuelve 0 si el sombreado no es de los que se calculan aquí.
int sombra_luminosidad(Doc *d, const Obj *sh, Mat ctm, int w, int h, uint8_t *px) {
    int tipo = (int)num(dic_get(d, sh, "ShadingType"), 0), nc = componentes(d, sh);
    Eje e = {.radial = tipo == 3, .w = w, .h = h, .px = px};
    double dom[2] = {0, 1};
    Obj *o, *fn = dic_get(d, sh, "Function");
    if ((tipo != 2 && tipo != 3) || !nc || w <= 0 || h <= 0) return 0;
    if (!lista_nums(d, dic_get(d, sh, "Coords"), e.c, tipo == 3 ? 6 : 4)) return 0;
    if (tipo == 2) {  // misma disposición que el radial: (x0, y0, -, x1, y1, -)
        e.c[4] = e.c[3];
        e.c[3] = e.c[2];
        e.c[2] = e.c[5] = 0;
    } else if (e.c[2] < 0 || e.c[5] < 0)
        return 0;
    if ((o = dic_get(d, sh, "Domain")) && !lista_nums(d, o, dom, 2)) return 0;
    if ((o = dic_get(d, sh, "Extend"))) {
        if (!es_lista(o) || o->lista.n != 2) return 0;
        for (int i = 0; i < 2; i++) {
            Obj *b = lista_get(d, o, i);
            e.ext[i] = b && b->tipo == T_BOOL && b->b;
        }
    }
    if ((o = dic_get(d, sh, "BBox"))) {
        if (!lista_nums(d, o, e.caja, 4)) return 0;
        e.con_caja = 1;
    }
    if (!mat_inv(ctm, &e.inv)) return 0;
    // La tabla del último sombreado se guarda: en una cascada la misma máscara se pide en cada nivel.
    static struct {
        int num;
        float lum[TABLA + 2];
    } ultima;
    int guardada = sh->dic.num && doc_tabla == d && ultima.num == sh->dic.num;
    if (guardada) memcpy(e.lum, ultima.lum, sizeof e.lum);
    for (int i = 0; i <= TABLA && !guardada; i++) {
        double t = dom[0] + (dom[1] - dom[0]) * i / TABLA, c[4] = {0, 0, 0, 0};
        if (es_lista(fn)) {
            if (fn->lista.n != nc) return 0;
            for (int k = 0; k < nc; k++)
                if (evaluar_1d(d, lista_get(d, fn, k), t, c + k, 1, 0) != 1) return 0;
        } else if (evaluar_1d(d, fn, t, c, nc, 0) != nc)
            return 0;
        double l = nc == 1 ? c[0] : 0.3 * c[0] + 0.59 * c[1] + 0.11 * c[2];
        e.lum[i] = (float)(fmin(fmax(l, 0), 1) * 255);
    }
    e.lum[TABLA + 1] = e.lum[TABLA];
    if (sh->dic.num && !guardada) {
        doc_tabla = d;
        ultima.num = sh->dic.num;
        memcpy(ultima.lum, e.lum, sizeof e.lum);
    }
    int partes = (size_t)w * (size_t)h >= 16384 ? MIN(nucleos() * 2, h) : 1;
    e.filas = (h + partes - 1) / partes;
    paralelo((size_t)((h + e.filas - 1) / e.filas), &e, tarea_eje);
    return 1;
}

int sombra_dibujar(Doc *d, const Obj *sh, Mat ctm, int x0, int y0, int w, int h, Textura *t) {
    if (w <= 0 || h <= 0) return 0;
    return (int)num(dic_get(d, sh, "ShadingType"), 0) == 5 ? dibujar_malla(d, sh, ctm, x0, y0, w, h, t)
                                                             : dibujar_funcion(d, sh, ctm, x0, y0, w, h, t);
}
