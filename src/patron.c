// Patrones de mosaico (ISO 32000-1, 8.7.3), también anidados, dibujados por muestreo en doble precisión.
//
// El contenido de cada celda se interpreta una vez y queda como una lista de figuras (rectángulos y polígonos)
// pintadas con un color o con otro patrón. Para saber el color de un punto no se dibuja ninguna celda: el punto
// se lleva al espacio del patrón, se reduce a la celda y se busca la figura de más arriba que lo contiene; si
// está pintada con otro patrón, se repite en el espacio de ese. Así el coste no depende de cuántas celdas haya
// (10^84 en babel) sino de cuántos niveles se ven. Tres cosas lo hacen rápido y exacto:
//
//   - Cuando la celda de un patrón hijo ocupa menos que un píxel se usa su color medio, calculado de dentro
//     hacia fuera con las áreas exactas (como hace medir/referencia.py, con el mismo umbral de 0,6 celdas).
//   - Si toda la vista cae dentro de una misma figura pintada con un patrón, ese nivel se salta para todos
//     los puntos a la vez componiendo las matrices: una ampliación de 10^20 cuesta lo mismo que la portada.
//   - Las coordenadas no se reducen a la celda si ya están en ella: cerca del origen son diminutas y sumar
//     y restar el tamaño de la celda las destruiría.
//
// Cada píxel promedia 4 x 4 muestras.
#include "quijote.h"
#include "contenido.h"

enum { MUESTRAS = 4, REJILLA = 96, PISOS = 6, MAX_PATRONES = 512, SIN_FIGURA = 0xFFFE, MIXTA = 0xFFFF };

typedef struct Celda Celda;

typedef struct {
    double x0, y0, x1, y1;  // caja (y, si es un rectángulo, la figura misma)
    double *pts;            // polígonos: x, y de cada vértice
    int *ini;               // inicio de cada contorno en pts; ini[ncont] = total de vértices
    int ncont;
    uint8_t rect;           // rectángulo alineado con los ejes
    uint8_t regla;          // 0 no nulo, 1 par-impar, 2 unión de contornos (trazos)
    const Celda *hijo;      // pintada con este patrón, o NULL si es un color
    float rgb[3];
} Figura;

struct Celda {
    int num, estado;        // 0 sin compilar, 1 en curso, 2 lista, 3 no admitida
    double x0, y0, x1, y1;  // /BBox
    double paso_x, paso_y;
    Mat m, inv;             // espacio del patrón -> espacio del contenido que lo usa, y su inversa
    double escala_inv;      // cuánto crece un píxel al pasar al espacio del patrón
    Figura *fig;
    int nfig;
    int solo_rects;         // 1 si todas las figuras son rectángulos alineados
    float media[4];         // color medio de la celda, premultiplicado
    uint16_t *rejilla;      // por casilla: figura que la cubre entera, SIN_FIGURA o MIXTA
    uint16_t *piso[PISOS];  // lo mismo por bloques de 2^k x 2^k casillas (piso[0] es la rejilla)
    uint32_t *mixtas;       // por casilla mixta: dónde empiezan sus candidatas en `cand`
    uint16_t *cand;         // candidatas de arriba abajo, cada lista acabada en SIN_FIGURA
    double por_x, por_y;    // casillas por unidad
    double pix_listo;       // la rejilla de esta celda y las de sus hijas están hechas para píxeles así o mayores
};

static struct {
    Doc *d;
    Celda celdas[MAX_PATRONES];
    int n;
    Arena arena;
} cache;

// --------------------------------------------------------------------------------- compilar el contenido

typedef struct {
    Mat ctm;
    int rell_patron, traz_patron;  // el espacio de color actual es /Pattern
    const Celda *rell_hijo;
    float rell[3], traz[3];
    double ancho, inglete;
    int union_, remate;
} Estado;

typedef struct {
    VEC(double) pts;
    VEC(int) ini;
    VEC(uint8_t) cerrado;
    int abierto;       // hay un contorno en curso
    double x, y, x0, y0;
} Camino;

typedef struct {
    Doc *d;
    Celda *c;
    Obj *recursos;
    VEC(Figura) figs;
    int prof;
} Comp;

static Celda *celda_de(Doc *d, Obj *pat, int prof);

static void punto(Camino *k, Mat m, double x, double y) {
    double dx, dy;
    mat_pt(m, x, y, &dx, &dy);
    vec_push(k->pts, dx);
    vec_push(k->pts, dy);
}
static void mover(Camino *k, Mat m, double x, double y) {
    vec_push(k->ini, (int)(k->pts.n / 2));
    vec_push(k->cerrado, 0);
    punto(k, m, x, y);
    k->abierto = 1;
    k->x = k->x0 = x;
    k->y = k->y0 = y;
}
static void curva(Camino *k, Mat m, double x1, double y1, double x2, double y2, double x3, double y3) {
    for (int i = 1; i <= 16; i++) {
        double t = i / 16.0, u = 1 - t;
        punto(k, m, u * u * u * k->x + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t * x3,
              u * u * u * k->y + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t * y3);
    }
    k->x = x3;
    k->y = y3;
}

static void caja_de(Figura *f) {
    f->x0 = f->y0 = INFINITY;
    f->x1 = f->y1 = -INFINITY;
    for (int i = 0; i < f->ini[f->ncont]; i++) {
        f->x0 = fmin(f->x0, f->pts[2 * i]);
        f->x1 = fmax(f->x1, f->pts[2 * i]);
        f->y0 = fmin(f->y0, f->pts[2 * i + 1]);
        f->y1 = fmax(f->y1, f->pts[2 * i + 1]);
    }
}

static void figura_rect(Comp *k, double x0, double y0, double x1, double y1, const Celda *hijo, const float *rgb) {
    Figura f = {.x0 = fmin(x0, x1), .y0 = fmin(y0, y1), .x1 = fmax(x0, x1), .y1 = fmax(y0, y1), .rect = 1, .hijo = hijo};
    memcpy(f.rgb, rgb, sizeof f.rgb);
    vec_push(k->figs, f);
}

static void figura_poli(Comp *k, const double *pts, const int *ini, int ncont, int regla, const Celda *hijo, const float *rgb) {
    Figura f = {.ncont = ncont, .regla = (uint8_t)regla, .hijo = hijo};
    int total = ini[ncont];
    f.pts = arena_pedir(&cache.arena, sizeof(double) * 2 * (size_t)(total + 1));
    f.ini = arena_pedir(&cache.arena, sizeof(int) * (size_t)(ncont + 1));
    memcpy(f.pts, pts, sizeof(double) * 2 * (size_t)total);
    memcpy(f.ini, ini, sizeof(int) * (size_t)(ncont + 1));
    memcpy(f.rgb, rgb, sizeof f.rgb);
    caja_de(&f);
    vec_push(k->figs, f);
}

static int alineada(Mat m) { return (m.b == 0 && m.c == 0) || (m.a == 0 && m.d == 0); }

// Usar la geometría ya transformada tanto para «re» como para «m l l l h».
// Un relleno cierra implícitamente; en un trazo hace falta que se haya pedido el cierre.
static int rects_separables(const Camino *c, int par_impar, int trazo) {
    size_t n = c->ini.n;
    int giro = 0, mismo = 1;
    for (size_t i = 0; i < n; i++) {
        int ini = c->ini.v[i], fin = i + 1 < n ? c->ini.v[i + 1] : (int)(c->pts.n / 2);
        int signo = giro_rectangulo(c->pts.v + 2 * ini, fin - ini);
        if (!signo || (trazo && !c->cerrado.v[i])) return 0;
        if (giro && signo != giro) mismo = 0;
        giro = signo;
    }
    // Con giros opuestos o regla par-impar, separar rectángulos solapados taparía los huecos.
    if (trazo || (mismo && !par_impar)) return 1;
    if (n > 64) return 0;
    for (size_t i = 0; i < n; i++)
        for (size_t j = i + 1; j < n; j++) {
            const double *a = c->pts.v + 2 * c->ini.v[i], *b = c->pts.v + 2 * c->ini.v[j];
            double ax0 = fmin(a[0], a[4]), ax1 = fmax(a[0], a[4]), ay0 = fmin(a[1], a[5]), ay1 = fmax(a[1], a[5]);
            double bx0 = fmin(b[0], b[4]), bx1 = fmax(b[0], b[4]), by0 = fmin(b[1], b[5]), by1 = fmax(b[1], b[5]);
            if (ax0 < bx1 && bx0 < ax1 && ay0 < by1 && by0 < ay1) return 0;
        }
    return 1;
}

// Relleno del camino actual.
static void rellenar(Comp *k, Camino *c, const Estado *e, int par_impar) {
    if (!c->ini.n) return;
    if (rects_separables(c, par_impar, 0)) {
        for (size_t i = 0; i < c->ini.n; i++) {
            const double *p = c->pts.v + 2 * c->ini.v[i];
            figura_rect(k, p[0], p[1], p[4], p[5], e->rell_patron ? e->rell_hijo : NULL, e->rell);
        }
        return;
    }
    vec_push(c->ini, (int)(c->pts.n / 2));
    figura_poli(k, c->pts.v, c->ini.v, (int)c->ini.n - 1, par_impar, e->rell_patron ? e->rell_hijo : NULL, e->rell);
    c->ini.n--;
}

// Trazo del camino actual, convertido en figuras: un cuadrilátero por segmento y las uniones.
// Devuelve 0 si usa algo que aquí no se convierte (remates o uniones redondos, patrones).
static int trazar(Comp *k, Camino *c, const Estado *e) {
    if (!c->ini.n) return 1;
    if (e->traz_patron || e->union_ == 1 || !(e->ancho > 0)) return 0;
    double r = e->ancho / 2;
    if (alineada(e->ctm) && e->union_ == 0 && e->inglete >= 1.415 && rects_separables(c, 0, 1)) {
        // Marcos de rectángulos con uniones en inglete: cuatro barras exactas cada uno.
        double rx, ry, ox, oy;
        mat_pt(e->ctm, r, r, &rx, &ry);
        mat_pt(e->ctm, 0, 0, &ox, &oy);
        rx = fabs(rx - ox);
        ry = fabs(ry - oy);
        for (size_t i = 0; i < c->ini.n; i++) {
            const double *p = c->pts.v + 2 * c->ini.v[i];
            double x0 = fmin(p[0], p[4]), x1 = fmax(p[0], p[4]), y0 = fmin(p[1], p[5]), y1 = fmax(p[1], p[5]);
            if (x1 - x0 <= 2 * rx || y1 - y0 <= 2 * ry) {
                figura_rect(k, x0 - rx, y0 - ry, x1 + rx, y1 + ry, NULL, e->traz);
                continue;
            }
            figura_rect(k, x0 - rx, y0 - ry, x1 + rx, y0 + ry, NULL, e->traz);
            figura_rect(k, x0 - rx, y1 - ry, x1 + rx, y1 + ry, NULL, e->traz);
            figura_rect(k, x0 - rx, y0 + ry, x0 + rx, y1 - ry, NULL, e->traz);
            figura_rect(k, x1 - rx, y0 + ry, x1 + rx, y1 - ry, NULL, e->traz);
        }
        return 1;
    }
    if (e->remate == 1) return 0;
    // Caso general: el ancho se mide en el espacio del patrón con la escala media de la matriz.
    r *= mat_escala(e->ctm);
    VEC(double) pts = {0};
    VEC(int) ini = {0};
    vec_push(c->ini, (int)(c->pts.n / 2));
    for (size_t s = 0; s + 1 < c->ini.n; s++) {
        int a = c->ini.v[s], b = c->ini.v[s + 1], n = b - a;
        const double *p = c->pts.v + 2 * a;
        int cerrado = c->cerrado.v[s] || (n > 2 && p[0] == p[2 * (n - 1)] && p[1] == p[2 * (n - 1) + 1]);
        int segs = cerrado ? n : n - 1;
        for (int i = 0; i < segs; i++) {
            const double *u = p + 2 * i, *v = p + 2 * ((i + 1) % n);
            double dx = v[0] - u[0], dy = v[1] - u[1], l = hypot(dx, dy);
            if (l == 0) continue;
            double nx = -dy / l * r, ny = dx / l * r, ex = 0, ey = 0;
            if (e->remate == 2 && !cerrado) {
                // Remate cuadrado: el segmento se alarga medio ancho en los extremos libres.
                ex = dx / l * r;
                ey = dy / l * r;
            }
            double ax = u[0] - (i == 0 ? ex : 0), ay = u[1] - (i == 0 ? ey : 0);
            double bx = v[0] + (i == segs - 1 ? ex : 0), by = v[1] + (i == segs - 1 ? ey : 0);
            vec_push(ini, (int)(pts.n / 2));
            double q[8] = {ax + nx, ay + ny, bx + nx, by + ny, bx - nx, by - ny, ax - nx, ay - ny};
            for (int j = 0; j < 8; j++) vec_push(pts, q[j]);
            // Unión con el segmento siguiente: bisel, más la punta del inglete si no pasa del límite.
            if (i + 1 < segs || cerrado) {
                const double *w = p + 2 * ((i + 2) % n);
                double d2x = w[0] - v[0], d2y = w[1] - v[1], l2 = hypot(d2x, d2y);
                if (l2 == 0) continue;
                double mx = -d2y / l2 * r, my = d2x / l2 * r;
                double giro = dx * d2y - dy * d2x, sgn = giro > 0 ? -1 : 1;  // el lado exterior
                double p1x = v[0] + sgn * nx, p1y = v[1] + sgn * ny, p2x = v[0] + sgn * mx, p2y = v[1] + sgn * my;
                vec_push(ini, (int)(pts.n / 2));
                vec_push(pts, v[0]);
                vec_push(pts, v[1]);
                vec_push(pts, p1x);
                vec_push(pts, p1y);
                double cosm = (nx * mx + ny * my) / (r * r);  // coseno del ángulo entre las normales
                if (e->union_ == 0 && cosm > -0.999 && 2 / (1 + cosm) <= e->inglete * e->inglete) {
                    double f = 1 / (1 + cosm);
                    vec_push(pts, v[0] + sgn * (nx + mx) * f);
                    vec_push(pts, v[1] + sgn * (ny + my) * f);
                }
                vec_push(pts, p2x);
                vec_push(pts, p2y);
            }
        }
    }
    c->ini.n--;
    if (ini.n) {
        vec_push(ini, (int)(pts.n / 2));
        figura_poli(k, pts.v, ini.v, (int)ini.n - 1, 2, NULL, e->traz);
    }
    free(pts.v);
    free(ini.v);
    return 1;
}

static int color_de(const double *v, int n, float *rgb) {
    if (n == 1)
        rgb[0] = rgb[1] = rgb[2] = (float)v[0];
    else if (n == 3)
        for (int i = 0; i < 3; i++) rgb[i] = (float)v[i];
    else if (n == 4)
        for (int i = 0; i < 3; i++) rgb[i] = (float)(1 - fmin(1, v[i] + v[3]));
    else
        return 0;
    for (int i = 0; i < 3; i++) rgb[i] = fminf(1, fmaxf(0, rgb[i]));
    return 1;
}

// Interpreta el contenido de la celda. Devuelve 0 ante cualquier operador que no se convierta en figuras.
static int compilar_contenido(Comp *k, const uint8_t *datos, size_t n) {
    Estado pila[64], e = {.ctm = MAT_ID, .ancho = 1, .inglete = 10};
    int np = 0;
    Camino c = {0};
    double v[16];
    int nv = 0, ok = 1;
    Token t, nombre = {0};
    Cursor cur = {datos, datos + n};
    for (;;) {
        TokClase clase = token(&cur, &t);
        if (clase == TK_FIN) break;
        if (clase == TK_NUM) {
            if (nv < 16) v[nv++] = t.num;
            else ok = 0;
            continue;
        }
        if (clase == TK_NOMBRE) {
            nombre = t;
            continue;
        }
        if (clase != TK_OP) {
            ok = 0;
            break;
        }
#define OP(s) op_es(&t, s)
        if (OP("q")) {
            if (np == 64) ok = 0;
            else pila[np++] = e;
        } else if (OP("Q")) {
            if (np) e = pila[--np];
        } else if (OP("cm") && nv == 6) {
            e.ctm = mat_mul((Mat){v[0], v[1], v[2], v[3], v[4], v[5]}, e.ctm);
        } else if (OP("re") && nv == 4) {
            mover(&c, e.ctm, v[0], v[1]);
            punto(&c, e.ctm, v[0] + v[2], v[1]);
            punto(&c, e.ctm, v[0] + v[2], v[1] + v[3]);
            punto(&c, e.ctm, v[0], v[1] + v[3]);
            c.cerrado.v[c.ini.n - 1] = 1;
            c.abierto = 0;
        } else if (OP("m") && nv == 2) {
            mover(&c, e.ctm, v[0], v[1]);
        } else if (OP("l") && nv == 2 && c.abierto) {
            punto(&c, e.ctm, v[0], v[1]);
            c.x = v[0];
            c.y = v[1];
        } else if (OP("c") && nv == 6 && c.abierto) {
            curva(&c, e.ctm, v[0], v[1], v[2], v[3], v[4], v[5]);
        } else if (OP("v") && nv == 4 && c.abierto) {
            curva(&c, e.ctm, c.x, c.y, v[0], v[1], v[2], v[3]);
        } else if (OP("y") && nv == 4 && c.abierto) {
            curva(&c, e.ctm, v[0], v[1], v[2], v[3], v[2], v[3]);
        } else if (OP("h")) {
            if (c.ini.n) c.cerrado.v[c.ini.n - 1] = 1;
            c.abierto = 0;
            c.x = c.x0;
            c.y = c.y0;
        } else if (OP("f") || OP("F") || OP("f*") || OP("n") || OP("S") || OP("s") || OP("B") || OP("B*") || OP("b") ||
                   OP("b*")) {
            int llena = t.txt[0] == 'f' || t.txt[0] == 'F' || t.txt[0] == 'B' || t.txt[0] == 'b';
            int traza_ = t.txt[0] == 'S' || t.txt[0] == 's' || t.txt[0] == 'B' || t.txt[0] == 'b';
            if (llena) {
                if (e.rell_patron && !e.rell_hijo) ok = 0;
                rellenar(k, &c, &e, t.n == 2);
            }
            if (c.ini.n && (t.txt[0] == 's' || t.txt[0] == 'b')) c.cerrado.v[c.ini.n - 1] = 1;
            if (traza_ && !trazar(k, &c, &e)) ok = 0;
            c.pts.n = c.ini.n = c.cerrado.n = 0;
            c.abierto = 0;
        } else if (OP("w") && nv == 1) {
            e.ancho = v[0];
        } else if (OP("J") && nv == 1) {
            e.remate = (int)v[0];
        } else if (OP("j") && nv == 1) {
            e.union_ = (int)v[0];
        } else if (OP("M") && nv == 1) {
            e.inglete = v[0];
        } else if (OP("d")) {
            ok = 0;  // los trazos discontinuos no se convierten
        } else if (OP("i") || OP("ri")) {
        } else if (OP("g") || OP("rg") || OP("k")) {
            e.rell_patron = 0;
            ok &= color_de(v, nv, e.rell);
        } else if (OP("G") || OP("RG") || OP("K")) {
            e.traz_patron = 0;
            ok &= color_de(v, nv, e.traz);
        } else if (OP("cs") || OP("CS")) {
            int patron = nombre_es(&nombre, "Pattern");
            if (!patron && !nombre_es(&nombre, "DeviceRGB") && !nombre_es(&nombre, "DeviceGray") && !nombre_es(&nombre, "DeviceCMYK"))
                ok = 0;
            float negro[3] = {0, 0, 0};
            if (t.txt[0] == 'c') {
                e.rell_patron = patron;
                e.rell_hijo = NULL;
                memcpy(e.rell, negro, sizeof negro);
            } else {
                e.traz_patron = patron;
                memcpy(e.traz, negro, sizeof negro);
            }
        } else if (OP("sc") || OP("scn")) {
            if (e.rell_patron) {
                char nom[128];
                Obj *pats = dic_get(k->d, k->recursos, "Pattern");
                Obj *p = nombre.clase == TK_NOMBRE && nombre_copiar(&nombre, nom, sizeof nom) ? dic_get(k->d, pats, nom) : NULL;
                e.rell_hijo = p && nv == 0 ? celda_de(k->d, p, k->prof + 1) : NULL;
                if (!e.rell_hijo) ok = 0;
            } else
                ok &= color_de(v, nv, e.rell);
        } else if (OP("SC") || OP("SCN")) {
            if (e.traz_patron) ok = 0;
            else ok &= color_de(v, nv, e.traz);
        } else
            ok = 0;
#undef OP
        nv = 0;
        nombre.clase = TK_FIN;
        if (!ok) break;
    }
    free(c.pts.v);
    free(c.ini.v);
    free(c.cerrado.v);
    return ok;
}

// --------------------------------------------------------------------------------- consultas sobre una celda

static inline int dentro(const Figura *f, double x, double y) {
    if (x < f->x0 || x >= f->x1 || y < f->y0 || y >= f->y1) return 0;
    if (f->rect) return 1;
    int total = 0;
    for (int s = 0; s < f->ncont; s++) {
        int a = f->ini[s], b = f->ini[s + 1], giros = 0;
        for (int i = a, j = b - 1; i < b; j = i++) {
            double x0 = f->pts[2 * j], y0 = f->pts[2 * j + 1], x1 = f->pts[2 * i], y1 = f->pts[2 * i + 1];
            if ((y0 <= y) != (y1 <= y)) {
                double cruz = (x1 - x0) * (y - y0) - (x - x0) * (y1 - y0);
                if (y1 > y0 ? cruz > 0 : cruz < 0) giros += y1 > y0 ? 1 : -1;
            }
        }
        if (f->regla == 2 && giros) return 1;
        total += giros;
    }
    return f->regla == 1 ? total & 1 : f->regla == 0 ? total != 0 : 0;
}

// Figura de más arriba que contiene el punto (en coordenadas de la celda), o -1.
static inline int figura_en(const Celda *c, double x, double y) {
    if (c->solo_rects && c->nfig <= 16) {
        const Figura *f = c->fig;
        for (int i = c->nfig - 1; i >= 0; i--)
            if (x >= f[i].x0 && x < f[i].x1 && y >= f[i].y0 && y < f[i].y1) return i;
        return -1;
    }
    int gx = (int)((x - c->x0) * c->por_x), gy = (int)((y - c->y0) * c->por_y);
    if ((unsigned)gx < REJILLA && (unsigned)gy < REJILLA) {
        uint16_t r = c->rejilla[gy * REJILLA + gx];
        if (r == SIN_FIGURA) return -1;
        if (r != MIXTA) return r;
        for (const uint16_t *k = c->cand + c->mixtas[gy * REJILLA + gx]; *k != SIN_FIGURA; k++)
            if (dentro(c->fig + *k, x, y)) return *k;
        return -1;
    }
    for (int i = c->nfig - 1; i >= 0; i--)
        if (dentro(c->fig + i, x, y)) return i;
    return -1;
}

// Figura única que cubre toda la caja [ax, bx] x [ay, by], -1 si está vacía (hueco), -2 si pisa un borde.
static inline int figura_en_caja(const Celda *c, double ax, double ay, double bx, double by) {
    if (c->solo_rects && c->nfig <= 16) {
        const Figura *f = c->fig;
        for (int i = c->nfig - 1; i >= 0; i--) {
            if (f[i].x1 <= ax || f[i].x0 > bx || f[i].y1 <= ay || f[i].y0 > by) continue;
            return (f[i].x0 <= ax && f[i].x1 > bx && f[i].y0 <= ay && f[i].y1 > by) ? i : -2;
        }
        return -1;
    }
    int g0 = (int)((ax - c->x0) * c->por_x), g1 = (int)((bx - c->x0) * c->por_x);
    int h0 = (int)((ay - c->y0) * c->por_y), h1 = (int)((by - c->y0) * c->por_y);
    if (g0 >= 0 && h0 >= 0 && g1 < REJILLA && h1 < REJILLA) {
        // Definida abajo (`comun`), pero para evitar declaración adelantada solo llamamos desde el nivel de rejilla.
        return -3;
    }
    return -2;
}

static void hacer_rejilla(Celda *c) {
    c->rejilla = arena_pedir(&cache.arena, sizeof(uint16_t) * REJILLA * REJILLA);
    c->mixtas = arena_pedir(&cache.arena, sizeof(uint32_t) * REJILLA * REJILLA);
    c->por_x = REJILLA / (c->x1 - c->x0);
    c->por_y = REJILLA / (c->y1 - c->y0);
    VEC(uint16_t) cand = {0};
    double dx = (c->x1 - c->x0) / REJILLA, dy = (c->y1 - c->y0) / REJILLA;
    for (int gy = 0; gy < REJILLA; gy++)
        for (int gx = 0; gx < REJILLA; gx++) {
            // Con un margen, para que el redondeo al buscar la casilla no importe.
            double a = c->x0 + (gx - 0.01) * dx, b = c->x0 + (gx + 1.01) * dx, e = c->y0 + (gy - 0.01) * dy, f = c->y0 + (gy + 1.01) * dy;
            int res = SIN_FIGURA;
            for (int i = c->nfig - 1; i >= 0; i--) {
                const Figura *g = c->fig + i;
                if (g->x1 <= a || g->x0 >= b || g->y1 <= e || g->y0 >= f) continue;  // no la toca
                // La primera que la toca, desde arriba: o la cubre entera, o la casilla es mixta.
                res = g->rect && g->x0 <= a && g->x1 >= b && g->y0 <= e && g->y1 >= f && i < MIXTA - 1 ? i : MIXTA;
                break;
            }
            c->rejilla[gy * REJILLA + gx] = (uint16_t)res;
            c->mixtas[gy * REJILLA + gx] = (uint32_t)cand.n;
            if (res != MIXTA) continue;
            // Las que pueden contener un punto de la casilla, hasta la primera que la tapa entera.
            for (int i = c->nfig - 1; i >= 0; i--) {
                const Figura *g = c->fig + i;
                if (g->x1 <= a || g->x0 >= b || g->y1 <= e || g->y0 >= f) continue;
                vec_push(cand, (uint16_t)i);
                if (g->rect && g->x0 <= a && g->x1 >= b && g->y0 <= e && g->y1 >= f) break;
            }
            vec_push(cand, (uint16_t)SIN_FIGURA);
        }
    // Pirámide: un bloque vale lo que sus cuatro cuartos si coinciden.
    c->piso[0] = c->rejilla;
    for (int k = 1; k < PISOS; k++) {
        int lado = REJILLA >> k;
        const uint16_t *abajo = c->piso[k - 1];
        uint16_t *p = c->piso[k] = arena_pedir(&cache.arena, sizeof(uint16_t) * (size_t)lado * (size_t)lado);
        for (int y = 0; y < lado; y++)
            for (int x = 0; x < lado; x++) {
                const uint16_t *q = abajo + (size_t)(2 * y) * (size_t)(2 * lado) + 2 * x;
                p[y * lado + x] = q[0] == q[1] && q[0] == q[2 * lado] && q[0] == q[2 * lado + 1] ? q[0] : MIXTA;
            }
    }
    c->cand = arena_pedir(&cache.arena, sizeof(uint16_t) * (cand.n + 1));
    memcpy(c->cand, cand.v, sizeof(uint16_t) * cand.n);
    free(cand.v);
}

// Color medio de la celda (premultiplicado). Con solo rectángulos es exacto: se parte la celda por todas las
// aristas y cada trozo tiene una única figura encima. Con polígonos, por muestreo denso.
static void hacer_media(Celda *c) {
    double suma[4] = {0, 0, 0, 0}, total = (c->x1 - c->x0) * (c->y1 - c->y0);
    int rects = 1;
    for (int i = 0; i < c->nfig; i++) rects &= c->fig[i].rect;
    VEC(double) xs = {0}, ys = {0};
    if (rects && c->nfig <= 256) {
        vec_push(xs, c->x0);
        vec_push(xs, c->x1);
        vec_push(ys, c->y0);
        vec_push(ys, c->y1);
        for (int i = 0; i < c->nfig; i++) {
            const Figura *f = c->fig + i;
            double vx[2] = {f->x0, f->x1}, vy[2] = {f->y0, f->y1};
            for (int j = 0; j < 2; j++) {
                if (vx[j] > c->x0 && vx[j] < c->x1) vec_push(xs, vx[j]);
                if (vy[j] > c->y0 && vy[j] < c->y1) vec_push(ys, vy[j]);
            }
        }
        for (size_t i = 1; i < xs.n; i++)
            for (size_t j = i; j > 0 && xs.v[j] < xs.v[j - 1]; j--) { double t = xs.v[j]; xs.v[j] = xs.v[j - 1]; xs.v[j - 1] = t; }
        for (size_t i = 1; i < ys.n; i++)
            for (size_t j = i; j > 0 && ys.v[j] < ys.v[j - 1]; j--) { double t = ys.v[j]; ys.v[j] = ys.v[j - 1]; ys.v[j - 1] = t; }
    } else {
        for (int i = 0; i <= 256; i++) {
            vec_push(xs, c->x0 + (c->x1 - c->x0) * i / 256);
            vec_push(ys, c->y0 + (c->y1 - c->y0) * i / 256);
        }
    }
    for (size_t j = 0; j + 1 < ys.n; j++)
        for (size_t i = 0; i + 1 < xs.n; i++) {
            double area = (xs.v[i + 1] - xs.v[i]) * (ys.v[j + 1] - ys.v[j]);
            if (!(area > 0)) continue;
            double x = (xs.v[i] + xs.v[i + 1]) / 2, y = (ys.v[j] + ys.v[j + 1]) / 2;
            int k = -1;
            for (int f = c->nfig - 1; f >= 0 && k < 0; f--)
                if (dentro(c->fig + f, x, y)) k = f;
            if (k < 0) continue;
            const Figura *f = c->fig + k;
            if (f->hijo)
                for (int q = 0; q < 4; q++) suma[q] += area * f->hijo->media[q];
            else {
                for (int q = 0; q < 3; q++) suma[q] += area * f->rgb[q];
                suma[3] += area;
            }
        }
    for (int q = 0; q < 4; q++) c->media[q] = (float)fmin(1, fmax(0, suma[q] / total));
    free(xs.v);
    free(ys.v);
}

static Celda *celda_de(Doc *d, Obj *pat, int prof) {
    if (!es_flujo(pat) || !pat->dic.num || prof > 200) return NULL;
    if (cache.d != d) {
        arena_liberar(&cache.arena);
        memset(&cache, 0, sizeof cache);
        cache.d = d;
    }
    Celda *c = NULL;
    for (int i = 0; i < cache.n && !c; i++)
        if (cache.celdas[i].num == pat->dic.num) c = cache.celdas + i;
    if (c) return c->estado == 2 ? c : NULL;  // en curso (ciclo) o no admitida
    if (cache.n == MAX_PATRONES) return NULL;
    c = cache.celdas + cache.n++;
    c->num = pat->dic.num;
    c->estado = 1;
    double caja[4], m[6] = {1, 0, 0, 1, 0, 0};
    Obj *o;
    int ok = num(dic_get(d, pat, "PatternType"), 0) == 1 && num(dic_get(d, pat, "PaintType"), 0) == 1 &&
             lista_nums(d, dic_get(d, pat, "BBox"), caja, 4);
    if ((o = dic_get(d, pat, "Matrix"))) ok = ok && lista_nums(d, o, m, 6);
    c->paso_x = fabs(num(dic_get(d, pat, "XStep"), 0));
    c->paso_y = fabs(num(dic_get(d, pat, "YStep"), 0));
    c->x0 = fmin(caja[0], caja[2]);
    c->x1 = fmax(caja[0], caja[2]);
    c->y0 = fmin(caja[1], caja[3]);
    c->y1 = fmax(caja[1], caja[3]);
    c->m = (Mat){m[0], m[1], m[2], m[3], m[4], m[5]};
    // Si la caja es mayor que el paso, las celdas se pisan unas a otras: eso se deja a MuPDF.
    ok = ok && c->x1 > c->x0 && c->y1 > c->y0 && c->paso_x > 0 && c->paso_y > 0 &&
         c->x1 - c->x0 <= c->paso_x * (1 + 1e-9) && c->y1 - c->y0 <= c->paso_y * (1 + 1e-9) && mat_inv(c->m, &c->inv);
    size_t n = 0;
    uint8_t *datos = ok ? flujo_datos(d, pat, &n, (size_t)4 << 20) : NULL;
    if (datos) {
        Comp k = {.d = d, .c = c, .recursos = dic_get(d, pat, "Resources"), .prof = prof};
        ok = compilar_contenido(&k, datos, n) && k.figs.n > 0 && k.figs.n < MIXTA - 1;
        if (ok) {
            // Solo cuenta lo que cae dentro de la caja de la celda.
            c->nfig = (int)k.figs.n;
            c->fig = arena_pedir(&cache.arena, sizeof(Figura) * k.figs.n);
            memcpy(c->fig, k.figs.v, sizeof(Figura) * k.figs.n);
            int sr = 1;
            for (int i = 0; i < c->nfig; i++) sr &= c->fig[i].rect;
            c->solo_rects = sr;
            c->escala_inv = mat_escala(c->inv);
            hacer_media(c);
        }
        free(k.figs.v);
        free(datos);
    } else
        ok = 0;
    c->estado = ok ? 2 : 3;
    return ok ? c : NULL;
}

void patron_cerrar(void) {
    arena_liberar(&cache.arena);
    memset(&cache, 0, sizeof cache);
}

int patron_admitido(Doc *d, const Obj *pat) {
    Obj *o = doc_objeto(d, pat->dic.num);
    return o && celda_de(d, o, 0) != NULL;
}

// --------------------------------------------------------------------------------- muestreo

// Color en (x, y) del espacio de la celda `c`; `pix` es el tamaño de un píxel en ese espacio.
// Con `reducida`, las coordenadas ya están llevadas a la celda de `c`.
static inline void muestra(const Celda *c, double x, double y, double pix, int reducida, float *rgba) {
    for (;; reducida = 0) {
        // Reducir a la celda, sin tocar las coordenadas que ya están dentro.
        double u = x - c->x0, v = y - c->y0;
        if (!reducida) {
            if (u < 0 || u >= c->paso_x) x -= c->paso_x * floor(u / c->paso_x);
            if (v < 0 || v >= c->paso_y) y -= c->paso_y * floor(v / c->paso_y);
        }
        if (x >= c->x1 || y >= c->y1 || x < c->x0 || y < c->y0) break;  // hueco entre celdas
        int k = figura_en(c, x, y);
        if (k < 0) break;
        const Figura *f = c->fig + k;
        if (!f->hijo) {
            rgba[0] = f->rgb[0];
            rgba[1] = f->rgb[1];
            rgba[2] = f->rgb[2];
            rgba[3] = 1;
            return;
        }
        const Celda *h = f->hijo;
        pix *= h->escala_inv;
        if (pix > 0.6 * fmin(h->paso_x, h->paso_y)) {
            memcpy(rgba, h->media, sizeof(float) * 4);
            return;
        }
        double nx = h->inv.a * x + h->inv.c * y + h->inv.e, ny = h->inv.b * x + h->inv.d * y + h->inv.f;
        x = nx;
        y = ny;
        c = h;
    }
    rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0;
}

typedef struct {
    const Celda *c;
    Mat inv;       // muestra (en píxeles del dispositivo) -> espacio de la celda
    double pix;
    int x0, y0, w, h, tw, th;
    uint8_t *px;
} Vista;

enum { NM = MUESTRAS * MUESTRAS };

// Las rejillas se hacen solo para las celdas que se van a mirar con este tamaño de píxel, antes de repartir
// el trabajo entre los núcleos (de las demás basta el color medio). Las celdas pequeñas de solo rectángulos
// se consultan directamente en L1 sin construir rejilla.
static void preparar(Celda *c, double pix, int prof) {
    if (c->pix_listo > 0 && pix >= c->pix_listo) return;
    if (!c->rejilla && !(c->solo_rects && c->nfig <= 16)) hacer_rejilla(c);
    c->pix_listo = pix;
    if (prof > 400) return;
    for (int i = 0; i < c->nfig; i++) {
        Celda *h = (Celda *)c->fig[i].hijo;
        if (h && pix * h->escala_inv <= 0.6 * fmin(h->paso_x, h->paso_y)) preparar(h, pix * h->escala_inv, prof + 1);
    }
}

// Mínimo y máximo de n valores (n múltiplo de 4).
static inline void extremos(const double *v, int n, double *min, double *max) {
    double a0 = v[0], a1 = v[1], a2 = v[2], a3 = v[3], b0 = a0, b1 = a1, b2 = a2, b3 = a3;
    for (int i = 4; i < n; i += 4) {
        a0 = v[i] < a0 ? v[i] : a0;
        a1 = v[i + 1] < a1 ? v[i + 1] : a1;
        a2 = v[i + 2] < a2 ? v[i + 2] : a2;
        a3 = v[i + 3] < a3 ? v[i + 3] : a3;
        b0 = v[i] > b0 ? v[i] : b0;
        b1 = v[i + 1] > b1 ? v[i + 1] : b1;
        b2 = v[i + 2] > b2 ? v[i + 2] : b2;
        b3 = v[i + 3] > b3 ? v[i + 3] : b3;
    }
    a0 = a1 < a0 ? a1 : a0;
    a2 = a3 < a2 ? a3 : a2;
    b0 = b1 > b0 ? b1 : b0;
    b2 = b3 > b2 ? b3 : b2;
    *min = a2 < a0 ? a2 : a0;
    *max = b2 > b0 ? b2 : b0;
}

// Lo que hay en un rango de casillas si es lo mismo en todas, o MIXTA. Primero se mira en el piso de la
// pirámide en que el rango cabe en 2 x 2 bloques; si ahí no se ve, casilla a casilla.
static inline uint16_t comun(const Celda *c, int g0, int h0, int g1, int h1) {
    int tramo = MAX(g1 - g0, h1 - h0) + 1, k = 0;
    while ((1 << k) < tramo && k < PISOS - 1) k++;
    if ((1 << k) >= tramo) {
        int lado = REJILLA >> k;
        const uint16_t *p = c->piso[k];
        uint16_t a = p[(h0 >> k) * lado + (g0 >> k)];
        if (a != MIXTA && a == p[(h0 >> k) * lado + (g1 >> k)] && a == p[(h1 >> k) * lado + (g0 >> k)] && a == p[(h1 >> k) * lado + (g1 >> k)])
            return a;
    }
    uint16_t r = c->rejilla[h0 * REJILLA + g0];
    if (r == MIXTA || r != c->rejilla[h1 * REJILLA + g1] || r != c->rejilla[h0 * REJILLA + g1] || r != c->rejilla[h1 * REJILLA + g0]) return MIXTA;
    for (int h = h0; h <= h1; h++)
        for (int g = g0; g <= g1; g++)
            if (c->rejilla[h * REJILLA + g] != r) return MIXTA;
    return r;
}

// Un grupo de muestras de un píxel (las 16, o las 4 de un cuadrante) baja junto mientras todas caigan en la
// misma figura (lo dice la rejilla, sin mirar ninguna), y solo se separa en el nivel en que pisa un borde.
// Las operaciones sobre cada muestra son las mismas que haría bajando sola: el resultado es idéntico.
static void grupo(const Celda *c, double pix, double *restrict xs, double *restrict ys, int n, double *suma) {
    float rgba[4] = {0, 0, 0, 0};
    for (;;) {
        double ax, bx, ay, by;
        extremos(xs, n, &ax, &bx);
        extremos(ys, n, &ay, &by);
        // Todas en el mismo mosaico: la misma reducción para todas.
        int reducida = 0;
        double ua = ax - c->x0, ub = bx - c->x0, va = ay - c->y0, vb = by - c->y0;
        int fuera_x = ua < 0 || ub >= c->paso_x, fuera_y = va < 0 || vb >= c->paso_y;
        double nx = 0, ny = 0;
        int junta = 1;
        if (fuera_x) {
            // Si unas necesitan reducción y otras no, o no les toca la misma, no bajan juntas.
            nx = floor(ua / c->paso_x);
            junta = nx == floor(ub / c->paso_x) && (ua < 0 || ua >= c->paso_x) && (ub < 0 || ub >= c->paso_x);
        }
        if (fuera_y && junta) {
            ny = floor(va / c->paso_y);
            junta = ny == floor(vb / c->paso_y) && (va < 0 || va >= c->paso_y) && (vb < 0 || vb >= c->paso_y);
        }
        int k = -2;
        if (junta) {
            // La resta redondea, pero es monótona: los extremos reducidos son los reducidos de los extremos.
            if (fuera_x) {
                double q = c->paso_x * nx;
                for (int i = 0; i < n; i++) xs[i] -= q;
                ax -= q;
                bx -= q;
            }
            if (fuera_y) {
                double q = c->paso_y * ny;
                for (int i = 0; i < n; i++) ys[i] -= q;
                ay -= q;
                by -= q;
            }
            reducida = 1;
            if (ax >= c->x0 && ay >= c->y0 && bx < c->x1 && by < c->y1) {
                int fk = figura_en_caja(c, ax, ay, bx, by);
                if (fk != -3)
                    k = fk;
                else {
                    int g0 = (int)((ax - c->x0) * c->por_x), g1 = (int)((bx - c->x0) * c->por_x);
                    int h0 = (int)((ay - c->y0) * c->por_y), h1 = (int)((by - c->y0) * c->por_y);
                    uint16_t r = comun(c, g0, h0, g1, h1);
                    if (r == SIN_FIGURA) k = -1;
                    else if (r != MIXTA) k = r;
                }
            }
        }
        if (k == -1) break;  // hueco: transparente
        if (k >= 0) {
            const Figura *f = c->fig + k;
            const Celda *h = f->hijo;
            if (!h) {
                rgba[0] = f->rgb[0];
                rgba[1] = f->rgb[1];
                rgba[2] = f->rgb[2];
                rgba[3] = 1;
                break;
            }
            pix *= h->escala_inv;
            if (pix > 0.6 * fmin(h->paso_x, h->paso_y)) {
                memcpy(rgba, h->media, sizeof rgba);
                break;
            }
            const Mat m = h->inv;
            for (int i = 0; i < n; i++) {
                double x = xs[i], y = ys[i];
                xs[i] = m.a * x + m.c * y + m.e;
                ys[i] = m.b * x + m.d * y + m.f;
            }
            c = h;
            continue;
        }
        // Se separan: las 16, en cuadrantes; un cuadrante, en muestras.
        if (n == NM) {
            for (int q = 0; q < 4; q++) {
                double cx[4], cy[4];
                int o = (q & 1) * 2 + (q >> 1) * 2 * MUESTRAS;
                for (int i = 0; i < 4; i++) {
                    int j = o + (i & 1) + (i >> 1) * MUESTRAS;
                    cx[i] = xs[j];
                    cy[i] = ys[j];
                }
                // Ya reducidas o no, cada cuadrante vuelve a mirarlo: reducir dos veces no cambia nada, salvo
                // que la primera haya dejado la muestra justo en el borde, y por eso se le dice a `muestra`.
                if (reducida) {
                    int b = 0;
                    for (int i = 0; i < 4; i++) b |= cx[i] - c->x0 >= c->paso_x || cy[i] - c->y0 >= c->paso_y || cx[i] < c->x0 || cy[i] < c->y0;
                    if (b) {
                        for (int i = 0; i < 4; i++) {
                            muestra(c, cx[i], cy[i], pix, 1, rgba);
                            for (int e = 0; e < 4; e++) suma[e] += rgba[e];
                        }
                        continue;
                    }
                }
                grupo(c, pix, cx, cy, 4, suma);
            }
            return;
        }
        for (int i = 0; i < n; i++) {
            muestra(c, xs[i], ys[i], pix, reducida, rgba);
            for (int q = 0; q < 4; q++) suma[q] += rgba[q];
        }
        return;
    }
    for (int q = 0; q < 4; q++) suma[q] += n * (double)rgba[q];
}

static inline uint32_t empaquetar_rgba(const float *rgba) {
    uint32_t r = (uint32_t)(rgba[0] * 255.0f + 0.5f);
    uint32_t g = (uint32_t)(rgba[1] * 255.0f + 0.5f);
    uint32_t b = (uint32_t)(rgba[2] * 255.0f + 0.5f);
    uint32_t a = (uint32_t)(rgba[3] * 255.0f + 0.5f);
    return r | (g << 8) | (b << 16) | (a << 24);
}

static inline void rellenar_bloque(Vista *v, int x0, int y0, int bw, int bh, uint32_t px32) {
    for (int y = y0; y < y0 + bh; y++) {
        uint32_t *dst = (uint32_t *)(v->px + (size_t)y * (size_t)v->w * 4) + x0;
        for (int x = 0; x < bw; x++) dst[x] = px32;
    }
}

// Camino rápido separable cuando la matriz del patrón y sus hijos no tienen giro ni cizalla (b == c == 0):
// una rejilla de nx x ny muestras solo tiene nx valores de x y ny de y (8 doubles en vez de 32).
static void grupo_sep(const Celda *c, double pix, double *restrict xs, int nx, double *restrict ys, int ny, double *suma) {
    float rgba[4] = {0, 0, 0, 0};
    int n = nx * ny;
    for (;;) {
        double ax = xs[0] < xs[nx - 1] ? xs[0] : xs[nx - 1];
        double bx = xs[0] > xs[nx - 1] ? xs[0] : xs[nx - 1];
        double ay = ys[0] < ys[ny - 1] ? ys[0] : ys[ny - 1];
        double by = ys[0] > ys[ny - 1] ? ys[0] : ys[ny - 1];
        int reducida = 0;
        double ua = ax - c->x0, ub = bx - c->x0, va = ay - c->y0, vb = by - c->y0;
        int fuera_x = ua < 0 || ub >= c->paso_x, fuera_y = va < 0 || vb >= c->paso_y;
        double qx = 0, qy = 0;
        int junta = 1;
        if (fuera_x) {
            qx = floor(ua / c->paso_x);
            junta = qx == floor(ub / c->paso_x) && (ua < 0 || ua >= c->paso_x) && (ub < 0 || ub >= c->paso_x);
        }
        if (fuera_y && junta) {
            qy = floor(va / c->paso_y);
            junta = qy == floor(vb / c->paso_y) && (va < 0 || va >= c->paso_y) && (vb < 0 || vb >= c->paso_y);
        }
        int k = -2;
        if (junta) {
            if (fuera_x) {
                double q = c->paso_x * qx;
                for (int i = 0; i < nx; i++) xs[i] -= q;
                ax -= q; bx -= q;
            }
            if (fuera_y) {
                double q = c->paso_y * qy;
                for (int i = 0; i < ny; i++) ys[i] -= q;
                ay -= q; by -= q;
            }
            reducida = 1;
            if (ax >= c->x0 && ay >= c->y0 && bx < c->x1 && by < c->y1) {
                int fk = figura_en_caja(c, ax, ay, bx, by);
                if (fk != -3)
                    k = fk;
                else {
                    int g0 = (int)((ax - c->x0) * c->por_x), g1 = (int)((bx - c->x0) * c->por_x);
                    int h0 = (int)((ay - c->y0) * c->por_y), h1 = (int)((by - c->y0) * c->por_y);
                    uint16_t r = comun(c, g0, h0, g1, h1);
                    if (r == SIN_FIGURA) k = -1;
                    else if (r != MIXTA) k = r;
                }
            }
        }
        if (k == -1) return;
        if (k >= 0) {
            const Figura *f = c->fig + k;
            const Celda *h = f->hijo;
            if (!h) {
                rgba[0] = f->rgb[0]; rgba[1] = f->rgb[1]; rgba[2] = f->rgb[2]; rgba[3] = 1;
                break;
            }
            pix *= h->escala_inv;
            if (pix > 0.6 * fmin(h->paso_x, h->paso_y)) {
                memcpy(rgba, h->media, sizeof rgba);
                break;
            }
            if (h->inv.b == 0 && h->inv.c == 0) {
                for (int i = 0; i < nx; i++) xs[i] = h->inv.a * xs[i] + h->inv.e;
                for (int i = 0; i < ny; i++) ys[i] = h->inv.d * ys[i] + h->inv.f;
                c = h;
                continue;
            }
            // Hijo girado: expandir a muestras completas y seguir con `grupo`.
            double gx[NM], gy[NM];
            int idx = 0;
            for (int j = 0; j < ny; j++)
                for (int i = 0; i < nx; i++, idx++) {
                    gx[idx] = h->inv.a * xs[i] + h->inv.c * ys[j] + h->inv.e;
                    gy[idx] = h->inv.b * xs[i] + h->inv.d * ys[j] + h->inv.f;
                }
            grupo(h, pix, gx, gy, n, suma);
            return;
        }
        if (nx == MUESTRAS && ny == MUESTRAS) {
            for (int qy_i = 0; qy_i < 2; qy_i++)
                for (int qx_i = 0; qx_i < 2; qx_i++) {
                    double cx[2] = {xs[2 * qx_i], xs[2 * qx_i + 1]};
                    double cy[2] = {ys[2 * qy_i], ys[2 * qy_i + 1]};
                    if (reducida) {
                        int b = 0;
                        for (int i = 0; i < 2; i++)
                            b |= cx[i] - c->x0 >= c->paso_x || cx[i] < c->x0 || cy[i] - c->y0 >= c->paso_y || cy[i] < c->y0;
                        if (b) {
                            for (int j = 0; j < 2; j++)
                                for (int i = 0; i < 2; i++) {
                                    muestra(c, cx[i], cy[j], pix, 1, rgba);
                                    for (int e = 0; e < 4; e++) suma[e] += rgba[e];
                                }
                            continue;
                        }
                    }
                    grupo_sep(c, pix, cx, 2, cy, 2, suma);
                }
            return;
        }
        // 2x2 muestras: reducir x e y una sola vez por coordenada.
        double rx[2], ry[2];
        for (int i = 0; i < nx; i++) {
            double x = xs[i];
            if (!reducida) {
                double u = x - c->x0;
                if (u < 0 || u >= c->paso_x) x -= c->paso_x * floor(u / c->paso_x);
            }
            rx[i] = x;
        }
        for (int j = 0; j < ny; j++) {
            double y = ys[j];
            if (!reducida) {
                double v = y - c->y0;
                if (v < 0 || v >= c->paso_y) y -= c->paso_y * floor(v / c->paso_y);
            }
            ry[j] = y;
        }
        for (int j = 0; j < ny; j++)
            for (int i = 0; i < nx; i++) {
                muestra(c, rx[i], ry[j], pix, 1, rgba);
                for (int q = 0; q < 4; q++) suma[q] += rgba[q];
            }
        return;
    }
    for (int q = 0; q < 4; q++) suma[q] += n * (double)rgba[q];
}

static inline void pixel_uno(Vista *v, const Celda *c, Mat inv, double pix, int i, int fila) {
    const double paso = 1.0 / MUESTRAS;
    double suma[4] = {0, 0, 0, 0};
    if (inv.b == 0 && inv.c == 0) {
        double xs[MUESTRAS], ys[MUESTRAS];
        for (int a = 0; a < MUESTRAS; a++) {
            xs[a] = inv.a * (v->x0 + i + (a + 0.5) * paso) + inv.e;
            ys[a] = inv.d * (v->y0 + (double)fila + (a + 0.5) * paso) + inv.f;
        }
        grupo_sep(c, pix, xs, MUESTRAS, ys, MUESTRAS, suma);
    } else {
        double xs[NM], ys[NM];
        for (int b = 0; b < MUESTRAS; b++) {
            double py = v->y0 + (double)fila + (b + 0.5) * paso;
            for (int a = 0; a < MUESTRAS; a++) {
                double px = v->x0 + i + (a + 0.5) * paso;
                xs[b * MUESTRAS + a] = inv.a * px + inv.c * py + inv.e;
                ys[b * MUESTRAS + a] = inv.b * px + inv.d * py + inv.f;
            }
        }
        grupo(c, pix, xs, ys, NM, suma);
    }
    uint8_t *dst = v->px + ((size_t)fila * (size_t)v->w + (size_t)i) * 4;
    for (int q = 0; q < 4; q++) dst[q] = (uint8_t)(suma[q] * (255.0 / NM) + 0.5);
}

// Desciende un bloque de píxeles [x0..x0+bw) x [y0..y0+bh) en bloque mientras todas sus muestras caigan
// en la misma figura; solo subdivide al pisar un borde.
static void bloque(Vista *v, const Celda *c, Mat inv, double pix, int x0, int y0, int bw, int bh) {
    const double eps = 0.5 / MUESTRAS;
    double px0 = v->x0 + x0 + eps, px1 = v->x0 + x0 + bw - eps;
    double py0 = v->y0 + y0 + eps, py1 = v->y0 + y0 + bh - eps;
    for (;;) {
        double ax, bx, ay, by;
        if (inv.b == 0 && inv.c == 0) {
            double ux0 = inv.a * px0 + inv.e, ux1 = inv.a * px1 + inv.e;
            double uy0 = inv.d * py0 + inv.f, uy1 = inv.d * py1 + inv.f;
            ax = ux0 < ux1 ? ux0 : ux1; bx = ux0 > ux1 ? ux0 : ux1;
            ay = uy0 < uy1 ? uy0 : uy1; by = uy0 > uy1 ? uy0 : uy1;
        } else {
            ax = ay = INFINITY; bx = by = -INFINITY;
            for (int q = 0; q < 4; q++) {
                double x, y;
                mat_pt(inv, q & 1 ? px1 : px0, q & 2 ? py1 : py0, &x, &y);
                ax = fmin(ax, x); bx = fmax(bx, x);
                ay = fmin(ay, y); by = fmax(by, y);
            }
        }
        double ua = ax - c->x0, ub = bx - c->x0, va = ay - c->y0, vb = by - c->y0;
        int fuera_x = ua < 0 || ub >= c->paso_x, fuera_y = va < 0 || vb >= c->paso_y;
        double nx = 0, ny = 0;
        int junta = 1;
        if (fuera_x) {
            nx = floor(ua / c->paso_x);
            junta = nx == floor(ub / c->paso_x) && (ua < 0 || ua >= c->paso_x) && (ub < 0 || ub >= c->paso_x);
        }
        if (fuera_y && junta) {
            ny = floor(va / c->paso_y);
            junta = ny == floor(vb / c->paso_y) && (va < 0 || va >= c->paso_y) && (vb < 0 || vb >= c->paso_y);
        }
        int k = -2;
        if (junta) {
            if (fuera_x) {
                double q = c->paso_x * nx;
                inv.e -= q;
                ax -= q; bx -= q;
            }
            if (fuera_y) {
                double q = c->paso_y * ny;
                inv.f -= q;
                ay -= q; by -= q;
            }
            if (ax >= c->x0 && ay >= c->y0 && bx < c->x1 && by < c->y1) {
                int fk = figura_en_caja(c, ax, ay, bx, by);
                if (fk != -3)
                    k = fk;
                else {
                    int g0 = (int)((ax - c->x0) * c->por_x), g1 = (int)((bx - c->x0) * c->por_x);
                    int h0 = (int)((ay - c->y0) * c->por_y), h1 = (int)((by - c->y0) * c->por_y);
                    uint16_t r = comun(c, g0, h0, g1, h1);
                    if (r == SIN_FIGURA) k = -1;
                    else if (r != MIXTA) k = r;
                }
            }
        }
        if (k == -1) {
            rellenar_bloque(v, x0, y0, bw, bh, 0);
            return;
        }
        if (k >= 0) {
            const Figura *f = c->fig + k;
            const Celda *h = f->hijo;
            if (!h) {
                float rgba[4] = {f->rgb[0], f->rgb[1], f->rgb[2], 1.0f};
                rellenar_bloque(v, x0, y0, bw, bh, empaquetar_rgba(rgba));
                return;
            }
            pix *= h->escala_inv;
            if (pix > 0.6 * fmin(h->paso_x, h->paso_y)) {
                rellenar_bloque(v, x0, y0, bw, bh, empaquetar_rgba(h->media));
                return;
            }
            inv = mat_mul(inv, h->inv);
            c = h;
            continue;
        }
        if (bw == 1 && bh == 1) {
            pixel_uno(v, c, inv, pix, x0, y0);
            return;
        }
        int mx = bw > 1 ? bw / 2 : 0, my = bh > 1 ? bh / 2 : 0;
        if (mx && my) {
            bloque(v, c, inv, pix, x0, y0, mx, my);
            bloque(v, c, inv, pix, x0 + mx, y0, bw - mx, my);
            bloque(v, c, inv, pix, x0, y0 + my, mx, bh - my);
            bloque(v, c, inv, pix, x0 + mx, y0 + my, bw - mx, bh - my);
        } else if (mx) {
            bloque(v, c, inv, pix, x0, y0, mx, bh);
            bloque(v, c, inv, pix, x0 + mx, y0, bw - mx, bh);
        } else {
            bloque(v, c, inv, pix, x0, y0, bw, my);
            bloque(v, c, inv, pix, x0, y0 + my, bw, bh - my);
        }
        return;
    }
}

enum { TAM_BLOQUE = 16 };
static void tarea_franja_bloques(void *datos, size_t b) {
    Vista *v = datos;
    int paso_b = v->th >= 256 ? TAM_BLOQUE : 4;
    int y0 = (int)b * paso_b, bh = MIN(paso_b, v->th - y0);
    for (int x0 = 0; x0 < v->tw; x0 += paso_b) {
        int bw = MIN(paso_b, v->tw - x0);
        bloque(v, v->c, v->inv, v->pix, x0, y0, bw, bh);
    }
    for (int y = y0; y < y0 + bh; y++) {
        uint8_t *dst = v->px + (size_t)y * (size_t)v->w * 4;
        for (int i = v->tw; i < v->w; i += v->tw) {
            int n = MIN(v->tw, v->w - i);
            memcpy(dst + (size_t)i * 4, dst, (size_t)n * 4);
        }
    }
}

static int periodo_px(double ancho, int max) {
    return ancho >= 1 && ancho < max && fabs(ancho - round(ancho)) < 1e-8 ? (int)round(ancho) : max;
}

int patron_dibujar(Doc *d, const Obj *pat, Mat base, int x0, int y0, int w, int h, Textura *t) {
    double t0 = reloj();
    Obj *o = doc_objeto(d, pat->dic.num);
    const Celda *c = o ? celda_de(d, o, 0) : NULL;
    double t1 = reloj();
    Mat inv_base;
    if (!c || w <= 0 || h <= 0 || !mat_inv(base, &inv_base)) return 0;
    Vista v = {.c = c, .x0 = x0, .y0 = y0, .w = w, .h = h, .tw = w, .th = h};
    v.inv = mat_mul(inv_base, c->inv);
    v.pix = mat_escala(v.inv);
    // Si la vista entera cae en una figura pintada con un patrón, ese nivel es el mismo para todos los puntos:
    // se compone su matriz y se empieza en el hijo. Se repite mientras se pueda.
    for (int nivel = 0; nivel < 4096; nivel++) {
        double ax = INFINITY, ay = INFINITY, bx = -INFINITY, by = -INFINITY;
        for (int k = 0; k < 4; k++) {
            double x, y;
            mat_pt(v.inv, x0 + (k & 1 ? w : 0), y0 + (k & 2 ? h : 0), &x, &y);
            ax = fmin(ax, x);
            bx = fmax(bx, x);
            ay = fmin(ay, y);
            by = fmax(by, y);
        }
        // Toda en una misma celda, sin reducir (las coordenadas diminutas se quedan como están).
        if (!(ax >= c->x0 && bx < c->x1 && ay >= c->y0 && by < c->y1 && bx - c->x0 < c->paso_x && by - c->y0 < c->paso_y)) break;
        int k = -1;
        for (int i = c->nfig - 1; i >= 0 && k < 0; i--) {
            const Figura *f = c->fig + i;
            if (f->x1 <= ax || f->x0 >= bx || f->y1 <= ay || f->y0 >= by) continue;
            k = f->rect && f->x0 <= ax && f->x1 > bx && f->y0 <= ay && f->y1 > by ? i : -2;
        }
        if (k < 0 || !c->fig[k].hijo) break;
        const Celda *hijo = c->fig[k].hijo;
        double pix = v.pix * hijo->escala_inv;
        if (pix > 0.6 * fmin(hijo->paso_x, hijo->paso_y)) break;
        v.inv = mat_mul(v.inv, hijo->inv);
        v.pix = pix;
        c = v.c = hijo;
    }
    t->w = w;
    t->h = h;
    t->n = 4;
    t->px = v.px = xmalloc((size_t)w * (size_t)h * 4);
    if (v.pix > 0.6 * fmin(c->paso_x, c->paso_y)) {
        // Ni una celda por píxel: todo el lienzo es el color medio.
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++)
            for (int q = 0; q < 4; q++) v.px[4 * i + q] = (uint8_t)(c->media[q] * 255.0 + 0.5);
        return 1;
    }
    // Si el paso del mosaico coincide exactamente con un número entero de píxeles en pantalla, basta
    // muestrear un único periodo y replicarlo por memoria: resultado idéntico bit a bit.
    if (v.inv.b == 0 && v.inv.c == 0 && v.inv.a != 0 && v.inv.d != 0) {
        v.tw = periodo_px(fabs(c->paso_x / v.inv.a), w);
        v.th = periodo_px(fabs(c->paso_y / v.inv.d), h);
    }
    preparar((Celda *)c, v.pix, 0);
    int paso_b = v.th >= 256 ? TAM_BLOQUE : 4;
    paralelo((size_t)((v.th + paso_b - 1) / paso_b), &v, tarea_franja_bloques);
    size_t fila_bytes = (size_t)w * 4;
    for (int y = v.th; y < h; y++)
        memcpy(v.px + (size_t)y * fila_bytes, v.px + (size_t)(y % v.th) * fila_bytes, fila_bytes);
    traza("patrón: %d x %d muestreado en %.1f ms (celdas %.1f ms)", w, h, (reloj() - t1) * 1e3, (t1 - t0) * 1e3);
    return 1;
}
