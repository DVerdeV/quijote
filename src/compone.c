// Composición de texturas con el modelo de transparencia de PDF (ISO 32000-1, 11.3 y 11.4).
//
// Un formulario cuyo contenido no es más que colocar otros formularios (q, Q, cm, gs, Do) no necesita
// intérprete: basta componer las texturas de sus hijos sobre un lienzo transparente, cada una con su matriz,
// su modo de mezcla, su opacidad y su máscara suave. Eso hace `componer`, por filas y con todos los núcleos.
//
// Todo va con el color premultiplicado, como los fz_pixmap con alfa. Con Pb y Ps los colores premultiplicados
// del fondo y de la capa, y ab y as sus alfas, la fórmula general de 11.3.6 queda
//
//     Pr = (1 - as) Pb + (1 - ab) Ps + as ab B(Cb, Cs)        ar = ab + as - ab as
//
// y en los modos más comunes el último término se escribe sin dividir: Pb Ps en Multiply, por ejemplo.
#include "quijote.h"
#if defined(__ARM_NEON) && !defined(SIN_NEON)
#include <arm_neon.h>
#define NEON_COMPONE 1
#endif

static const char *const NOMBRES[] = {"Normal",    "Multiply",   "Screen",    "Overlay",    "Darken", "Lighten",
                                      "ColorDodge", "ColorBurn",  "HardLight", "SoftLight",  "Difference", "Exclusion",
                                      "Hue",        "Saturation", "Color",     "Luminosity", "Compatible"};

int modo_mezcla(const char *nombre) {
    for (int i = 0; i < (int)(sizeof NOMBRES / sizeof *NOMBRES); i++)
        if (!strcmp(nombre, NOMBRES[i])) return i == 16 ? MEZCLA_NORMAL : i;
    return -1;
}

// --------------------------------------------------------------------------------- funciones de mezcla

static inline float lum(const float *c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }

static void fijar_lum(const float *c, float l, float *r) {
    float d = l - lum(c);
    r[0] = c[0] + d;
    r[1] = c[1] + d;
    r[2] = c[2] + d;
    float ll = lum(r), n = fminf(r[0], fminf(r[1], r[2])), x = fmaxf(r[0], fmaxf(r[1], r[2]));
    if (n < 0)
        for (int i = 0; i < 3; i++) r[i] = ll + (r[i] - ll) * ll / (ll - n);
    if (x > 1)
        for (int i = 0; i < 3; i++) r[i] = ll + (r[i] - ll) * (1 - ll) / (x - ll);
}

static inline float sat(const float *c) { return fmaxf(c[0], fmaxf(c[1], c[2])) - fminf(c[0], fminf(c[1], c[2])); }

static void fijar_sat(const float *c, float s, float *r) {
    int mx = 0, mn = 0;
    for (int i = 1; i < 3; i++) {
        if (c[i] > c[mx]) mx = i;
        if (c[i] < c[mn]) mn = i;
    }
    if (mx == mn) {
        r[0] = r[1] = r[2] = 0;
        return;
    }
    int md = 3 - mx - mn;
    float rango = c[mx] - c[mn];
    r[md] = (c[md] - c[mn]) * s / rango;
    r[mx] = s;
    r[mn] = 0;
}

static inline float separable(int modo, float b, float s) {
    switch (modo) {
    case MEZCLA_OVERLAY: return b <= 0.5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    case MEZCLA_HARDLIGHT: return s <= 0.5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    case MEZCLA_COLORDODGE: return b <= 0 ? 0 : b >= 1 - s ? 1 : b / (1 - s);
    case MEZCLA_COLORBURN: return b >= 1 ? 1 : 1 - b >= s ? 0 : 1 - (1 - b) / s;
    case MEZCLA_SOFTLIGHT: {
        if (s <= 0.5f) return b - (1 - 2 * s) * b * (1 - b);
        float d = b <= 0.25f ? ((16 * b - 12) * b + 4) * b : sqrtf(b);
        return b + (2 * s - 1) * (d - b);
    }
    default: return s;
    }
}

// B(Cb, Cs) para los modos que necesitan los colores sin premultiplicar.
static void mezcla_general(int modo, const float *cb, const float *cs, float *r) {
    float t[3];
    switch (modo) {
    case MEZCLA_HUE:
        fijar_sat(cs, sat(cb), t);
        fijar_lum(t, lum(cb), r);
        break;
    case MEZCLA_SATURATION:
        fijar_sat(cb, sat(cs), t);
        fijar_lum(t, lum(cb), r);
        break;
    case MEZCLA_COLOR: fijar_lum(cs, lum(cb), r); break;
    case MEZCLA_LUMINOSITY: fijar_lum(cb, lum(cs), r); break;
    default:
        for (int i = 0; i < 3; i++) r[i] = separable(modo, cb[i], cs[i]);
    }
}

// --------------------------------------------------------------------------------- muestreo

static const uint8_t CERO[8];

// Suma en `s` (RGBA, en unidades de 1/65536 de nivel) la muestra bilineal de la textura en (u, v), que son
// coordenadas de texel con 8 bits de fracción y el centro del texel (i, j) en (i + 0.5, j + 0.5). Fuera de
// la textura no hay nada: los bordes salen suavizados.
static inline void muestra(const Capa *c, int32_t u, int32_t v, uint32_t s[4]) {
    u -= 128;
    v -= 128;
    int x = u >> 8, y = v >> 8;
    uint32_t fx = (uint32_t)u & 255, fy = (uint32_t)v & 255;
    const uint8_t *f0, *f1;
    uint8_t borde[16];
    if (x >= 0 && y >= 0 && x < c->w - 1 && y < c->h - 1) {
        f0 = c->px + (ptrdiff_t)y * c->paso + (ptrdiff_t)x * 4;
        f1 = f0 + c->paso;
    } else {
        if (x < -1 || y < -1 || x >= c->w || y >= c->h) return;
        for (int j = 0; j < 2; j++)
            for (int i = 0; i < 2; i++) {
                int xx = x + i, yy = y + j;
                const uint8_t *p = xx >= 0 && yy >= 0 && xx < c->w && yy < c->h ? c->px + (ptrdiff_t)yy * c->paso + (ptrdiff_t)xx * 4 : CERO;
                memcpy(borde + j * 8 + i * 4, p, 4);
            }
        f0 = borde;
        f1 = borde + 8;
    }
#ifdef NEON_COMPONE
    uint16x8_t a = vmovl_u8(vld1_u8(f0)), b = vmovl_u8(vld1_u8(f1));
    // Vertical con 8 bits de fracción (cabe en 16 bits) y horizontal ya en 32.
    uint16x8_t vert = vmlaq_n_u16(vmulq_n_u16(a, (uint16_t)(256 - fy)), b, (uint16_t)fy);
    uint32x4_t r = vmlal_n_u16(vmull_n_u16(vget_low_u16(vert), (uint16_t)(256 - fx)), vget_high_u16(vert), (uint16_t)fx);
    vst1q_u32(s, vaddq_u32(vld1q_u32(s), r));
#else
    for (int k = 0; k < 4; k++) {
        uint32_t izq = f0[k] * (256 - fy) + f1[k] * fy, der = f0[4 + k] * (256 - fy) + f1[4 + k] * fy;
        s[k] += izq * (256 - fx) + der * fx;
    }
#endif
}

// --------------------------------------------------------------------------------- las capas sobre el lienzo

enum { FRAC = 20 };  // bits de fracción de las coordenadas de textura al recorrer una fila

typedef struct {
    int vale, tomas;           // tomas por lado en cada píxel (más de una si la textura se ve reducida)
    int64_t du, dv;            // avance de la textura por píxel de destino
    int64_t ou[16], ov[16];    // desplazamiento de cada toma respecto al centro del píxel
    float norma;
} Paso;

typedef struct {
    uint8_t *dst;
    int w, h, n;
    ptrdiff_t paso;
    const Capa *capas;
    const Paso *pasos;
    int filas;  // filas por banda
} Trabajo;

// Tramo de x en [x0, x1) donde a*x + b cae dentro de [lo, hi].
static void acotar(double a, double b, double lo, double hi, int *x0, int *x1) {
    if (fabs(a) < 1e-12) {
        if (b < lo || b > hi) *x1 = *x0;
        return;
    }
    double p = (lo - b) / a, q = (hi - b) / a;
    if (p > q) {
        double t = p;
        p = q;
        q = t;
    }
    if (p > *x0) *x0 = p > 2e9 ? INT32_MAX : (int)floor(p);
    if (q < *x1) *x1 = q < -2e9 ? INT32_MIN : (int)ceil(q) + 1;
}

// Una fila del lienzo con una capa.
static void fila(const Trabajo *t, const Capa *c, const Paso *p, int y) {
    // Texel del centro del píxel (x, y): u = m0 (x + 0,5) + m2 (y + 0,5) + m4, y lo mismo v.
    double ub = c->m[2] * (y + 0.5) + c->m[4] + c->m[0] * 0.5, vb = c->m[3] * (y + 0.5) + c->m[5] + c->m[1] * 0.5;
    int x0 = 0, x1 = t->w, k2 = p->tomas * p->tomas;
    double margen = 1.5 + 0.5 * (fabs(c->m[0]) + fabs(c->m[2]) + fabs(c->m[1]) + fabs(c->m[3]));
    acotar(c->m[0], ub, -margen, c->w + margen, &x0, &x1);
    acotar(c->m[1], vb, -margen, c->h + margen, &x0, &x1);
    x0 = MAX(x0, 0);
    x1 = MIN(x1, t->w);
    if (x0 >= x1) return;
    uint8_t *d = t->dst + (ptrdiff_t)y * t->paso + (ptrdiff_t)x0 * 4;
    const uint8_t *mk = c->mascara ? c->mascara + (size_t)y * (size_t)t->w + (size_t)x0 : NULL;
    int64_t u = llrint((c->m[0] * x0 + ub) * (1 << FRAC)), v = llrint((c->m[1] * x0 + vb) * (1 << FRAC));
    int modo = c->modo;
    for (int x = x0; x < x1; x++, d += 4, u += p->du, v += p->dv) {
        float alfa = c->alfa;
        if (mk) {
            uint8_t m = *mk++;
            if (!m) continue;
            alfa *= (float)m * (1.0f / 255.0f);
        }
        uint32_t s[4] = {0, 0, 0, 0};
        for (int i = 0; i < k2; i++) muestra(c, (int32_t)((u + p->ou[i]) >> (FRAC - 8)), (int32_t)((v + p->ov[i]) >> (FRAC - 8)), s);
        if (!s[3]) continue;
        float f = p->norma * alfa;
        float ps[4] = {(float)s[0] * f, (float)s[1] * f, (float)s[2] * f, (float)s[3] * f};
        float pb[4] = {(float)d[0] * (1.0f / 255), (float)d[1] * (1.0f / 255), (float)d[2] * (1.0f / 255), (float)d[3] * (1.0f / 255)};
        float as = ps[3], ab = pb[3], r[4];
        if (ab <= 0 || modo == MEZCLA_NORMAL) {
            for (int i = 0; i < 3; i++) r[i] = (1 - as) * pb[i] + ps[i];
        } else {
            float tm[3];
            switch (modo) {
            case MEZCLA_MULTIPLY:
                for (int i = 0; i < 3; i++) tm[i] = pb[i] * ps[i];
                break;
            case MEZCLA_SCREEN:
                for (int i = 0; i < 3; i++) tm[i] = as * pb[i] + ab * ps[i] - pb[i] * ps[i];
                break;
            case MEZCLA_DARKEN:
                for (int i = 0; i < 3; i++) tm[i] = fminf(as * pb[i], ab * ps[i]);
                break;
            case MEZCLA_LIGHTEN:
                for (int i = 0; i < 3; i++) tm[i] = fmaxf(as * pb[i], ab * ps[i]);
                break;
            case MEZCLA_DIFFERENCE:
                for (int i = 0; i < 3; i++) tm[i] = fabsf(as * pb[i] - ab * ps[i]);
                break;
            case MEZCLA_EXCLUSION:
                for (int i = 0; i < 3; i++) tm[i] = as * pb[i] + ab * ps[i] - 2 * pb[i] * ps[i];
                break;
            default: {
                float cb[3], cs[3], ib = 1 / ab, is = 1 / as;
                for (int i = 0; i < 3; i++) {
                    cb[i] = fminf(pb[i] * ib, 1);
                    cs[i] = fminf(ps[i] * is, 1);
                }
                mezcla_general(modo, cb, cs, tm);
                for (int i = 0; i < 3; i++) tm[i] *= as * ab;
            }
            }
            for (int i = 0; i < 3; i++) r[i] = (1 - as) * pb[i] + (1 - ab) * ps[i] + tm[i];
        }
        r[3] = ab + as - ab * as;
        int a8 = (int)(r[3] * 255 + 0.5f);
        a8 = MIN(a8, 255);
        for (int i = 0; i < 3; i++) {
            int q = (int)(r[i] * 255 + 0.5f);
            d[i] = (uint8_t)MAX(0, MIN(q, a8));  // premultiplicado: ningún canal pasa del alfa
        }
        d[3] = (uint8_t)a8;
    }
}

// Cada banda de filas recibe todas las capas, en orden.
static void banda(void *datos, size_t parte) {
    const Trabajo *t = datos;
    int y0 = (int)parte * t->filas, y1 = MIN(t->h, y0 + t->filas);
    for (int i = 0; i < t->n; i++)
        if (t->pasos[i].vale)
            for (int y = y0; y < y1; y++) fila(t, t->capas + i, t->pasos + i, y);
}

void componer(uint8_t *dst, int w, int h, ptrdiff_t paso, const Capa *capas, int n) {
    if (w <= 0 || h <= 0 || n <= 0) return;
    Paso *pasos = xcalloc((size_t)n, sizeof *pasos);
    for (int i = 0; i < n; i++) {
        const Capa *c = capas + i;
        Paso *p = pasos + i;
        p->vale = c->w > 0 && c->h > 0 && c->alfa > 0;
        for (int k = 0; k < 6; k++) p->vale &= isfinite(c->m[k]) && fabs(c->m[k]) < 1e6;
        if (!p->vale) continue;
        // Texels por píxel de destino: si la textura se ve reducida, varias tomas por píxel para no perder detalle.
        double escala = fmax(hypot(c->m[0], c->m[1]), hypot(c->m[2], c->m[3]));
        int k = p->tomas = escala <= 1.25 ? 1 : (int)MIN(4, ceil(escala - 0.25));
        p->du = llrint(c->m[0] * (1 << FRAC));
        p->dv = llrint(c->m[1] * (1 << FRAC));
        for (int j = 0; j < k; j++)
            for (int q = 0; q < k; q++) {
                double fx = (q + 0.5) / k - 0.5, fy = (j + 0.5) / k - 0.5;
                p->ou[j * k + q] = llrint((c->m[0] * fx + c->m[2] * fy) * (1 << FRAC));
                p->ov[j * k + q] = llrint((c->m[1] * fx + c->m[3] * fy) * (1 << FRAC));
            }
        p->norma = 1.0f / (65536.0f * 255.0f * (float)(k * k));
    }
    Trabajo t = {.dst = dst, .w = w, .h = h, .n = n, .paso = paso, .capas = capas, .pasos = pasos};
    int bandas = (size_t)w * (size_t)h >= 32768 ? MIN(nucleos() * 3, h / 8) : 1;
    bandas = MAX(1, bandas);
    t.filas = (h + bandas - 1) / bandas;
    bandas = (h + t.filas - 1) / t.filas;
    if (bandas > 1)
        paralelo((size_t)bandas, &t, banda);
    else
        banda(&t, 0);
    free(pasos);
}

// Reduce una máscara de sw x sh a dw x dh promediando áreas.
void reducir_mascara(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh) {
    float *fila = xmalloc(sizeof(float) * (size_t)dw);
    double ex = (double)sw / dw, ey = (double)sh / dh;
    for (int y = 0; y < dh; y++) {
        double v0 = y * ey, v1 = (y + 1) * ey;
        int j0 = (int)floor(v0), j1 = MIN(sh, (int)ceil(v1));
        for (int x = 0; x < dw; x++) {
            double u0 = x * ex, u1 = (x + 1) * ex;
            int i0 = (int)floor(u0), i1 = MIN(sw, (int)ceil(u1));
            double suma = 0;
            for (int j = j0; j < j1; j++) {
                double py = fmin(v1, j + 1) - fmax(v0, j);
                const uint8_t *f = src + (size_t)j * (size_t)sw;
                double s = 0;
                for (int i = i0; i < i1; i++) s += f[i] * (fmin(u1, i + 1) - fmax(u0, i));
                suma += s * py;
            }
            fila[x] = (float)(suma / (ex * ey));
        }
        for (int x = 0; x < dw; x++) dst[(size_t)y * (size_t)dw + (size_t)x] = (uint8_t)lrintf(fminf(fila[x], 255));
    }
    free(fila);
}
