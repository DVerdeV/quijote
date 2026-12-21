// Rasterizadores de la ruta vectorial. Ver raster.h.
#include "raster.h"

static inline void mezclar_px(float *p, const float *rgb, float a) {
    p[0] += a * (rgb[0] - p[0]);
    p[1] += a * (rgb[1] - p[1]);
    p[2] += a * (rgb[2] - p[2]);
}

static inline void mezclar_px_a(float *p, float *pa, const float *rgb, float a) {
    float resto = 1.0f - a;
    p[0] = p[0] * resto + rgb[0] * a;
    p[1] = p[1] * resto + rgb[1] * a;
    p[2] = p[2] * resto + rgb[2] * a;
    *pa = *pa * resto + a;
}

#if defined(__aarch64__) && !defined(SIN_NEON)
#include <arm_neon.h>
#endif

// n píxeles seguidos mezclados con el mismo color y la misma opacidad: p = p (1 - a) + color a.
static void mezclar_tramo(float *p, int n, const float *rgb, float a) {
    float r = rgb[0] * a, g = rgb[1] * a, b = rgb[2] * a, resto = 1 - a;
#if defined(__aarch64__) && !defined(SIN_NEON)
    // Cuatro píxeles son doce valores: tres vectores con el color girado.
    const float c0[4] = {r, g, b, r}, c1[4] = {g, b, r, g}, c2[4] = {b, r, g, b};
    float32x4_t v0 = vld1q_f32(c0), v1 = vld1q_f32(c1), v2 = vld1q_f32(c2), k = vdupq_n_f32(resto);
    for (; n >= 4; n -= 4, p += 12) {
        vst1q_f32(p, vfmaq_f32(v0, vld1q_f32(p), k));
        vst1q_f32(p + 4, vfmaq_f32(v1, vld1q_f32(p + 4), k));
        vst1q_f32(p + 8, vfmaq_f32(v2, vld1q_f32(p + 8), k));
    }
#endif
    for (; n > 0; n--, p += 3) {
        p[0] = p[0] * resto + r;
        p[1] = p[1] * resto + g;
        p[2] = p[2] * resto + b;
    }
}

void pintar_caja(Lienzo *l, int fila0, int fila1, double x0, double y0, double x1, double y1, const float *rgb, float alfa) {
    if (x0 < 0) x0 = 0;
    if (y0 < fila0) y0 = fila0;
    if (x1 > l->w) x1 = l->w;
    if (y1 > fila1) y1 = fila1;
    if (!(x0 < x1 && y0 < y1)) return;
    int ix0 = (int)x0, ix1 = (int)ceil(x1), iy0 = (int)y0, iy1 = (int)ceil(y1);
    // Cobertura horizontal de la primera y la última columna; las de en medio están enteras.
    float izq = (float)(fmin(ix0 + 1, x1) - x0), der = (float)(x1 - fmax(ix1 - 1, x0));
    for (int y = iy0; y < iy1; y++) {
        float cy = (float)(fmin(y + 1, y1) - fmax(y, y0)) * alfa;
        size_t off = (size_t)(y - l->base) * (size_t)l->w + (size_t)ix0;
        float *p = l->px + off * 3;
        if (l->alfa) {
            float *pa = l->alfa + off;
            mezclar_px_a(p, pa, rgb, cy * izq);
            for (int x = 1; x < ix1 - ix0 - 1; x++) mezclar_px_a(p + 3 * x, pa + x, rgb, cy);
            if (ix1 - ix0 > 1) mezclar_px_a(p + 3 * (ix1 - 1 - ix0), pa + (ix1 - 1 - ix0), rgb, cy * der);
        } else {
            mezclar_px(p, rgb, cy * izq);
            if (ix1 - ix0 > 1) {
                if (ix1 - ix0 > 2) mezclar_tramo(p + 3, ix1 - ix0 - 2, rgb, cy);
                mezclar_px(p + 3 * (ix1 - 1 - ix0), rgb, cy * der);
            }
        }
    }
}

// Espesor óptico de una cobertura a: -ln(1 - a). Casi siempre a es diminuta y basta la serie.
static inline float espesor(float a) {
    if (a < 0.05f) return a * (1 + a * (0.5f + a * (1.0f / 3)));
    return a >= 0.999999f ? 14.0f : -logf(1 - a);
}

// Un paso del recorrido: el tramo [t, ts] del segmento cae en la celda `i` del eje principal y, en el
// secundario, entre sa y sb, que como mucho están en dos celdas contiguas.
static inline void paso_fino(float *plano, size_t celda, size_t salto, int lo, int hi, double sa, double sb, float a) {
    if (sa > sb) {
        double q = sa;
        sa = sb;
        sb = q;
    }
    int ja = (int)floor(sa), jb = (int)floor(sb);
    float f = ja == jb ? 1 : (float)((jb - sa) / (sb - sa));
    if (ja < lo) ja = lo;
    if (ja > hi) ja = hi;
    if (jb < lo) jb = lo;
    if (jb > hi) jb = hi;
    plano[celda + (size_t)ja * salto] += espesor(a * f);
    if (f < 1) plano[celda + (size_t)jb * salto] += espesor(a * (1 - f));
}

// Un segmento, avanzando de fila en fila si es más vertical que horizontal y de columna en columna si no:
// en cada paso cruza como mucho dos píxeles, entre los que reparte el área según por dónde pasa.
static void acumular(float *plano, int w, int base, int fila0, int fila1, double x0, double y0, double x1, double y1, double w0,
                     double w1, double largo, float alfa, int *caja) {
    double dx = x1 - x0, dy = y1 - y0, ta = 0, tb = 1;
    if (dy != 0) {
        double u = (fila0 - y0) / dy, v = (fila1 - y0) / dy;
        ta = fmax(ta, fmin(u, v));
        tb = fmin(tb, fmax(u, v));
    } else if (y0 < fila0 || y0 >= fila1)
        return;
    if (dx != 0) {
        double u = (0 - x0) / dx, v = (w - x0) / dx;
        ta = fmax(ta, fmin(u, v));
        tb = fmin(tb, fmax(u, v));
    } else if (x0 < 0 || x0 >= w)
        return;
    if (!(ta < tb)) return;
    double dw = w1 - w0;
    // Zona tocada, para revelar después solo eso.
    double xa = x0 + dx * ta, xb = x0 + dx * tb, ya = y0 + dy * ta, yb = y0 + dy * tb;
    int cx0 = (int)fmax(0, floor(fmin(xa, xb))), cx1 = (int)fmin(w - 1, floor(fmax(xa, xb)));
    int cy0 = (int)fmax(fila0, floor(fmin(ya, yb))), cy1 = (int)fmin(fila1 - 1, floor(fmax(ya, yb)));
    if (cx0 < caja[0]) caja[0] = cx0;
    if (cx1 > caja[1]) caja[1] = cx1;
    if (cy0 < caja[2]) caja[2] = cy0;
    if (cy1 > caja[3]) caja[3] = cy1;
    // Eje principal (m), por el que se avanza de celda en celda, y secundario (s). El plano es
    // (fila - base) * w + columna: si el eje principal son las filas, cada celda suya es una fila entera.
    int vertical = fabs(dy) >= fabs(dx);
    double m0 = vertical ? y0 : x0, dm = vertical ? dy : dx, ds = vertical ? dx : dy;
    double s0 = vertical ? x0 : y0 - base;  // el secundario, ya como índice dentro del plano
    int lo_m = vertical ? fila0 : 0, hi_m = vertical ? fila1 - 1 : w - 1;
    int lo_s = vertical ? 0 : fila0 - base, hi_s = vertical ? w - 1 : fila1 - 1 - base;
    size_t salto_s = vertical ? 1 : (size_t)w;
    ptrdiff_t salto_m = vertical ? w : 1, origen = vertical ? -(ptrdiff_t)base * w : 0;
    double ma = m0 + dm * ta, mb = m0 + dm * tb;
    int paso = dm > 0 ? 1 : -1, i = (int)floor(ma), fin = (int)floor(mb);
    if (dm < 0 && ma == i) i--;
    if (dm > 0 && mb == fin) fin--;
    if (i < lo_m) i = lo_m;
    if (i > hi_m) i = hi_m;
    if (fin < lo_m) fin = lo_m;
    if (fin > hi_m) fin = hi_m;
    if ((fin - i) * paso < 0) fin = i;
    double inv = 1 / dm, dt = fabs(inv);
    // Primera celda (se entra a medias).
    double t = ta, ts = i == fin ? tb : fmin(tb, ((paso > 0 ? i + 1 : i) - m0) * inv);
    if (ts > t)
        paso_fino(plano, (size_t)(i * salto_m + origen), salto_s, lo_s, hi_s, s0 + ds * t, s0 + ds * ts,
                  (float)(largo * (ts - t) * (w0 + dw * 0.5 * (t + ts))) * alfa);
    if (i == fin) return;
    // Celdas enteras: todo avanza a paso fijo.
    int n = (fin - i) * paso - 1;
    t = ts;
    double s = s0 + ds * t, dss = ds * dt, span = fabs(dss), inv_span = span > 0 ? 1 / span : 0;
    float a = (float)(largo * dt * (w0 + dw * (t + 0.5 * dt))) * alfa, da = (float)(largo * dt * dw * dt) * alfa;
    ptrdiff_t celda = (i + paso) * salto_m + origen, avance = salto_m * paso;
    for (int k = 0; k < n; k++, celda += avance, s += dss, a += da) {
        double sa = dss > 0 ? s : s + dss, sb = sa + span;
        int ja = (int)sa, jb = (int)sb;
        if (ja < lo_s) ja = lo_s;
        if (jb > hi_s) jb = hi_s;
        if (ja >= jb)
            plano[celda + (ptrdiff_t)((size_t)jb * salto_s)] += espesor(a);
        else {
            float f = (float)((jb - sa) * inv_span);
            plano[celda + (ptrdiff_t)((size_t)ja * salto_s)] += espesor(a * f);
            plano[celda + (ptrdiff_t)((size_t)jb * salto_s)] += espesor(a * (1 - f));
        }
    }
    // Última celda (se sale a medias).
    t = ts + (double)((fin - i) * paso - 1) * dt;
    if (tb > t)
        paso_fino(plano, (size_t)(fin * salto_m + origen), salto_s, lo_s, hi_s, s0 + ds * t, s0 + ds * tb,
                  (float)(largo * (tb - t) * (w0 + dw * 0.5 * (t + tb))) * alfa);
}

void acumular_fino(float *plano, int w, int base, int fila0, int fila1, double x0, double y0, double x1, double y1, double w0,
                   double w1, double largo, float alfa, int *caja) {
    double dx = x1 - x0, dy = y1 - y0, ancho = fmax(w0, w1);
    if (!(largo > 0)) return;
    int hebras = ancho <= 1.0 / 16 ? 1 : (int)fmin(16, ceil(ancho * 16));
    if (hebras == 1) {
        acumular(plano, w, base, fila0, fila1, x0, y0, x1, y1, w0, w1, largo, alfa, caja);
        return;
    }
    double nx = -dy / largo, ny = dx / largo;
    for (int k = 0; k < hebras; k++) {
        double f = (k + 0.5) / hebras - 0.5;
        double ax = x0 + nx * w0 * f, ay = y0 + ny * w0 * f, bx = x1 + nx * w1 * f, by = y1 + ny * w1 * f;
        acumular(plano, w, base, fila0, fila1, ax, ay, bx, by, w0 / hebras, w1 / hebras, hypot(bx - ax, by - ay), alfa, caja);
    }
}

void revelar_fino(Lienzo *l, float *plano, int base, const int *caja, const float *rgb) {
    for (int y = caja[2]; y <= caja[3]; y++) {
        float *e = plano + (size_t)(y - base) * (size_t)l->w;
        float *p = l->px + ((size_t)(y - l->base) * (size_t)l->w + (size_t)caja[0]) * 3;
        for (int x = caja[0]; x <= caja[1]; x++, p += 3) {
            float v = e[x];
            if (v == 0) continue;
            e[x] = 0;
            float paso = v < 0.02f ? 1 - v + 0.5f * v * v : expf(-v);
            p[0] = rgb[0] + (p[0] - rgb[0]) * paso;
            p[1] = rgb[1] + (p[1] - rgb[1]) * paso;
            p[2] = rgb[2] + (p[2] - rgb[2]) * paso;
        }
    }
}

// Acumula en `a` (ancho + 2 valores por fila) el área con signo que aporta la arista a cada píxel:
// tras sumar cada fila de izquierda a derecha queda la cobertura.
static void arista(float *a, int ancho, int filas, double x0, double y0, double x1, double y1) {
    if (y0 == y1) return;
    float dir = 1;
    if (y0 > y1) {
        double t = x0; x0 = x1; x1 = t;
        t = y0; y0 = y1; y1 = t;
        dir = -1;
    }
    if (y1 <= 0 || y0 >= filas) return;
    double dxdy = (x1 - x0) / (y1 - y0), x = x0;
    if (y0 < 0) x -= y0 * dxdy;
    int ya = y0 < 0 ? 0 : (int)y0, yb = (int)fmin(filas, ceil(y1));
    for (int y = ya; y < yb; y++) {
        float *fila = a + (size_t)y * (size_t)(ancho + 2);
        double dy = fmin(y + 1, y1) - fmax(y, y0), xsig = x + dxdy * dy;
        float d = (float)dy * dir;
        // Lo que queda a la izquierda del recuadro cuenta como cobertura completa desde la primera columna;
        // lo que queda a la derecha no cuenta.
        double xa = fmin(fmax(fmin(x, xsig), 0), ancho), xb = fmin(fmax(fmax(x, xsig), 0), ancho);
        int ia = (int)xa, ib = (int)ceil(xb);
        if (ib <= ia + 1) {
            float xm = (float)(0.5 * (xa + xb) - ia);
            fila[ia] += d - d * xm;
            fila[ia + 1] += d * xm;
        } else {
            float s = (float)(1 / (xb - xa)), fa = (float)(xa - ia), a0 = 0.5f * s * (1 - fa) * (1 - fa);
            float fb = (float)(xb - ib + 1), am = 0.5f * s * fb * fb;
            fila[ia] += d * a0;
            if (ib == ia + 2)
                fila[ia + 1] += d * (1 - a0 - am);
            else {
                float a1 = s * (1.5f - fa);
                fila[ia + 1] += d * (a1 - a0);
                for (int i = ia + 2; i < ib - 1; i++) fila[i] += d * s;
                float a2 = a1 + (float)(ib - ia - 3) * s;
                fila[ib - 1] += d * (1 - a2 - am);
            }
            fila[ib] += d * am;
        }
        x = xsig;
    }
}

void pintar_poligonos(Lienzo *l, int fila0, int fila1, const float *pts, const int *ini, int ncont, int regla, const float *rgb,
                      float alfa) {
    int total = ini[ncont];
    if (total < 3) return;
    float minx = INFINITY, miny = INFINITY, maxx = -INFINITY, maxy = -INFINITY;
    for (int i = 0; i < total; i++) {
        minx = fminf(minx, pts[2 * i]);
        maxx = fmaxf(maxx, pts[2 * i]);
        miny = fminf(miny, pts[2 * i + 1]);
        maxy = fmaxf(maxy, pts[2 * i + 1]);
    }
    if (!(maxx > 0 && minx < l->w && maxy > fila0 && miny < fila1)) return;
    int bx0 = (int)fmaxf(0, floorf(minx)), bx1 = (int)fminf((float)l->w, ceilf(maxx));
    int by0 = (int)fmaxf((float)fila0, floorf(miny)), by1 = (int)fminf((float)fila1, ceilf(maxy));
    int ancho = bx1 - bx0, filas = by1 - by0;
    if (ancho <= 0 || filas <= 0) return;
    size_t celdas = (size_t)(ancho + 2) * (size_t)filas;
    float local[2048], *a = celdas <= 2048 ? local : xmalloc(celdas * sizeof(float));
    memset(a, 0, celdas * sizeof(float));
    for (int c = 0; c < ncont; c++) {
        int p = ini[c], q = ini[c + 1];
        for (int i = p, j = q - 1; i < q; j = i++)
            arista(a, ancho, filas, pts[2 * j] - bx0, pts[2 * j + 1] - by0, pts[2 * i] - bx0, pts[2 * i + 1] - by0);
    }
    for (int y = 0; y < filas; y++) {
        const float *fila = a + (size_t)y * (size_t)(ancho + 2);
        size_t off = (size_t)(by0 + y - l->base) * (size_t)l->w + (size_t)bx0;
        float *p = l->px + off * 3;
        float *pa = l->alfa ? l->alfa + off : NULL;
        float acc = 0;
        for (int x = 0; x < ancho; x++) {
            acc += fila[x];
            float c = fabsf(acc);
            if (regla) {
                // Par-impar: la cobertura se pliega cada dos vueltas.
                c -= 2 * floorf(c * 0.5f);
                if (c > 1) c = 2 - c;
            } else if (c > 1)
                c = 1;
            if (c > 1e-6f) {
                if (pa) mezclar_px_a(p + 3 * x, pa + x, rgb, c * alfa);
                else mezclar_px(p + 3 * x, rgb, c * alfa);
            }
        }
    }
    if (a != local) free(a);
}

void pintar_banda(Lienzo *l, int fila0, int fila1, const double *q, const float *rgb, float alfa) {
    double miny = INFINITY, maxy = -INFINITY;
    for (int i = 0; i < 4; i++) {
        miny = fmin(miny, q[2 * i + 1]);
        maxy = fmax(maxy, q[2 * i + 1]);
    }
    // Filas cuyo centro (y + 0,5) cae dentro.
    int ya = (int)fmax(fila0, ceil(miny - 0.5)), yb = (int)fmin(fila1 - 1, ceil(maxy - 0.5) - 1);
    // Los lados verticales no necesitan cuenta ninguna: es lo normal en líneas horizontales y verticales.
    int recto[4];
    for (int i = 0; i < 4; i++) recto[i] = q[2 * i] == q[2 * ((i + 1) & 3)];
    for (int y = ya; y <= yb; y++) {
        double cy = y + 0.5, xa = INFINITY, xb = -INFINITY;
        for (int i = 0; i < 4; i++) {
            const double *u = q + 2 * i, *v = q + 2 * ((i + 1) & 3);
            if ((u[1] <= cy) == (v[1] <= cy)) continue;
            double x = recto[i] ? u[0] : u[0] + (cy - u[1]) * (v[0] - u[0]) / (v[1] - u[1]);
            xa = fmin(xa, x);
            xb = fmax(xb, x);
        }
        if (!(xa < xb)) continue;
        // Píxeles con el centro en [xa, xb).
        int ia = (int)fmax(0, ceil(xa - 0.5)), ib = (int)fmin(l->w, ceil(xb - 0.5));
        if (ib > ia) mezclar_tramo(l->px + ((size_t)(y - l->base) * (size_t)l->w + (size_t)ia) * 3, ib - ia, rgb, alfa);
    }
}

void a_bytes(const float *p, uint8_t *q, size_t n) {
    size_t i = 0;
#if defined(__aarch64__) && !defined(SIN_NEON)
    const float32x4_t k = vdupq_n_f32(255.0f), medio = vdupq_n_f32(0.5f);
    for (; i + 16 <= n; i += 16) {
        uint32x4_t a = vcvtq_u32_f32(vfmaq_f32(medio, vld1q_f32(p + i), k)), b = vcvtq_u32_f32(vfmaq_f32(medio, vld1q_f32(p + i + 4), k));
        uint32x4_t c = vcvtq_u32_f32(vfmaq_f32(medio, vld1q_f32(p + i + 8), k)), d = vcvtq_u32_f32(vfmaq_f32(medio, vld1q_f32(p + i + 12), k));
        vst1q_u8(q + i, vcombine_u8(vqmovn_u16(vcombine_u16(vqmovn_u32(a), vqmovn_u32(b))), vqmovn_u16(vcombine_u16(vqmovn_u32(c), vqmovn_u32(d)))));
    }
#endif
    for (; i < n; i++) {
        float v = p[i] * 255.0f + 0.5f;
        q[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
}

void pintar_textura_en(Lienzo *l, int fila0, int fila1, const uint8_t *px, int tw, int th, int n, int x0, int y0, float alfa) {
    int ya = MAX(fila0, y0), yb = MIN(fila1, y0 + th);
    int xa = MAX(0, x0), xb = MIN(l->w, x0 + tw);
    if (ya >= yb || xa >= xb) return;
    const float k = alfa / 255.0f;
    for (int y = ya; y < yb; y++) {
        float *p = l->px + ((size_t)(y - l->base) * (size_t)l->w + (size_t)xa) * 3;
        const uint8_t *s = px + ((size_t)(y - y0) * (size_t)tw + (size_t)(xa - x0)) * (size_t)n;
        for (int x = xa; x < xb; x++, p += 3, s += n) {
            float resto = n == 4 ? 1 - s[3] * k : 1 - alfa;
            p[0] = p[0] * resto + s[0] * k;
            p[1] = p[1] * resto + s[1] * k;
            p[2] = p[2] * resto + s[2] * k;
        }
    }
}

void pintar_textura(Lienzo *l, int fila0, int fila1, const uint8_t *px, int n, float alfa) {
    pintar_textura_en(l, fila0, fila1, px, l->w, l->h, n, 0, 0, alfa);
}
