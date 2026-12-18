// Reducción de imágenes enormes sin cargarlas: los datos se decodifican en paralelo (inflar.c) y llegan en
// trozos pequeños, desde cualquier hilo y sin orden; cada trozo suma sus píxeles en las cajas de salida que le
// tocan, sea cual sea el byte por el que empieza. Solo están en memoria los tramos que se están decodificando y
// las sumas de las filas de salida a medio completar.
//
// Cada píxel de salida es la media de una caja de píxeles de origen con las fronteras redondeadas al píxel.
#include "quijote.h"
#include "inflar.h"
#include <pthread.h>
#include <stdatomic.h>
#if defined(__aarch64__) && !defined(SIN_NEON)
#include <arm_neon.h>
#endif

static int canales(Doc *d, const Obj *img) {
    Obj *cs = dic_get(d, img, "ColorSpace");
    return es_nombre(cs, "DeviceRGB") ? 3 : es_nombre(cs, "DeviceGray") ? 1 : 0;
}

int imagen_admitida(Doc *d, const Obj *img) {
    int64_t pos, len;
    int filtro = flujo_info(d, img, &pos, &len);
    double w = num(dic_get(d, img, "Width"), 0), h = num(dic_get(d, img, "Height"), 0);
    int nc = canales(d, img);
    if (filtro == FILTRO_OTRO || !nc || num(dic_get(d, img, "BitsPerComponent"), 0) != 8) return 0;
    if (w < 1 || h < 1 || w > 1e7 || h > 1e7 || w != floor(w) || h != floor(h)) return 0;
    static const char *const no[] = {"SMask", "Mask", "ImageMask", "OC", "Alternates", "SMaskInData"};
    for (size_t i = 0; i < sizeof no / sizeof *no; i++) {
        Obj *o = dic_get(d, img, no[i]);
        if (o && !(o->tipo == T_BOOL && !o->b) && o->tipo != T_NULO) return 0;
    }
    Obj *dec = dic_get(d, img, "Decode");
    if (dec && dec->tipo != T_NULO) {
        double v[6];
        if (!lista_nums(d, dec, v, 2 * nc)) return 0;
        for (int i = 0; i < 2 * nc; i++)
            if (v[i] != (i & 1)) return 0;
    }
    if (filtro == FILTRO_NINGUNO && (double)len < w * h * nc) return 0;
    // Hasta unos megapíxeles MuPDF se basta; esto es para lo que no cabe decodificado en memoria.
    return w * h >= 16e6;
}

enum { CERROJOS = 64 };

typedef struct {
    int W, H, nc, w, h;
    uint64_t fila_bytes, total;
    int32_t *xb, *yb;      // fronteras de las cajas en píxeles de origen: w + 1 y h + 1 valores
    uint16_t *xde;         // columna de salida de cada columna de origen
    // Por fila de salida: sus sumas (se reservan al tocarla y se liberan al completarla) y los bytes de origen
    // que le faltan por recibir. Las protege el cerrojo que le toca a la fila.
    uint64_t **acum;
    uint64_t *faltan;
    pthread_mutex_t cerrojo[CERROJOS];
    atomic_int hechas;     // filas de salida ya terminadas
    uint8_t *px;
    // Sumas privadas de cada hilo para la fila de salida en la que anda (los hilos de una tubería trabajan
    // casi siempre en la misma o en dos seguidas: volcar cada trozo por separado sería pelearse por el cerrojo).
    struct {
        uint64_t *suma;
        uint32_t *caja;   // sumas del segmento en curso
        int Y;            // -1: ninguna
        uint64_t bytes;   // bytes de origen acumulados
    } priv[FLUJO_RANURAS];
} Reduccion;

static inline int fila_salida(const Reduccion *r, int fila) {
    // Mayor Y con yb[Y] <= fila.
    int lo = 0, hi = r->h - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (r->yb[mid] <= fila)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
}

#if defined(__aarch64__) && !defined(SIN_NEON)
// Los primeros n (< 16) bytes a 255 y el resto a cero: mascara_cola + 16 - n.
static const uint8_t mascara_cola[32] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
#endif

// Suma los píxeles enteros [p0, p1) de una fila de origen en las cajas de una fila de salida. A partir de
// `seguro` no se puede leer un grupo entero de 16 píxeles.
static void sumar_pixeles(const Reduccion *r, uint32_t *acum, const uint8_t *q, int p0, int p1, const uint8_t *seguro) {
    int nc = r->nc;
    while (p0 < p1) {
        int X = r->xde[p0], fin = MIN(p1, r->xb[X + 1]), n = fin - p0;
        uint32_t s0 = 0, s1 = 0, s2 = 0;
        if (nc == 3) {
#if defined(__aarch64__) && !defined(SIN_NEON)
            // De 16 en 16 píxeles, con sumas parciales de 16 bits que se reducen al acabar la caja (o antes de
            // que puedan desbordar).
            while (n >= 16) {
                int grupos = MIN(n / 16, 128);
                uint16x8_t a0 = vdupq_n_u16(0), a1 = a0, a2 = a0;
                n -= 16 * grupos;
                for (; grupos > 0; grupos--, q += 48) {
                    uint8x16x3_t v = vld3q_u8(q);
                    a0 = vpadalq_u8(a0, v.val[0]);
                    a1 = vpadalq_u8(a1, v.val[1]);
                    a2 = vpadalq_u8(a2, v.val[2]);
                }
                s0 += vaddlvq_u16(a0);
                s1 += vaddlvq_u16(a1);
                s2 += vaddlvq_u16(a2);
            }
            if (n > 0 && q + 48 <= seguro) {
                // El resto de la caja, leyendo un grupo entero y quedándose con los píxeles que son suyos.
                uint8x16x3_t v = vld3q_u8(q);
                uint8x16_t m = vld1q_u8(mascara_cola + 16 - n);
                s0 += vaddlvq_u8(vandq_u8(v.val[0], m));
                s1 += vaddlvq_u8(vandq_u8(v.val[1], m));
                s2 += vaddlvq_u8(vandq_u8(v.val[2], m));
                q += 3 * n;
                n = 0;
            }
#else
            (void)seguro;
#endif
            for (; n > 0; n--, q += 3) {
                s0 += q[0];
                s1 += q[1];
                s2 += q[2];
            }
            uint32_t *a = acum + 3 * X;
            a[0] += s0;
            a[1] += s1;
            a[2] += s2;
        } else {
#if defined(__aarch64__) && !defined(SIN_NEON)
            for (; n >= 16; n -= 16, q += 16) s0 += vaddlvq_u8(vld1q_u8(q));
#endif
            for (; n > 0; n--) s0 += *q++;
            acum[X] += s0;
        }
        p0 = fin;
    }
}

// Media de cada caja de una fila de salida, con redondeo.
static void cerrar_fila(Reduccion *r, int Y) {
    const uint64_t *g = r->acum[Y];
    uint64_t alto = (uint64_t)(r->yb[Y + 1] - r->yb[Y]);
    uint8_t *dst = r->px + (size_t)Y * (size_t)r->w * 3;
    for (int X = 0; X < r->w; X++) {
        uint64_t area = (uint64_t)(r->xb[X + 1] - r->xb[X]) * alto;
        for (int c = 0; c < 3; c++) {
            uint64_t s = g[(size_t)X * (size_t)r->nc + (size_t)(r->nc == 3 ? c : 0)];
            *dst++ = (uint8_t)((s + area / 2) / area);
        }
    }
    free(r->acum[Y]);
    r->acum[Y] = NULL;
    atomic_fetch_add(&r->hechas, 1);
}

// Pasa a las sumas compartidas lo que un hilo lleva acumulado de su fila de salida.
static void volcar(Reduccion *r, int hilo) {
    int Y = r->priv[hilo].Y;
    if (Y < 0) return;
    size_t ancho = (size_t)r->w * (size_t)r->nc;
    pthread_mutex_t *cerrojo = r->cerrojo + Y % CERROJOS;
    pthread_mutex_lock(cerrojo);
    if (!r->acum[Y]) r->acum[Y] = xcalloc(ancho, sizeof(uint64_t));
    uint64_t *restrict g = r->acum[Y];
    const uint64_t *restrict v = r->priv[hilo].suma;
    for (size_t x = 0; x < ancho; x++) g[x] += v[x];
    r->faltan[Y] -= r->priv[hilo].bytes;
    if (!r->faltan[Y]) cerrar_fila(r, Y);
    pthread_mutex_unlock(cerrojo);
    r->priv[hilo].Y = -1;
}

// Un trozo del flujo decodificado: cada segmento de fila de origen se suma en las cajas de la fila de salida
// que el hilo tiene abierta.
static void trozo_imagen(void *ctx, const Parte *t) {
    Reduccion *r = ctx;
    uint64_t pos = t->pos;
    if (pos >= r->total) return;
    size_t n = (size_t)MIN((uint64_t)t->n, r->total - pos);
    const uint8_t *q = t->datos, *seguro = t->datos + t->n;
    int nc = r->nc, fila = (int)(pos / r->fila_bytes), hilo = t->hilo;
    uint64_t col = pos % r->fila_bytes;
    int Y = fila_salida(r, fila);
    size_t ancho = (size_t)r->w * (size_t)nc;
    if (!r->priv[hilo].suma) {
        r->priv[hilo].suma = xmalloc(sizeof(uint64_t) * ancho);
        r->priv[hilo].caja = xmalloc(sizeof(uint32_t) * ancho);
    }
    uint32_t *caja = r->priv[hilo].caja;
    uint64_t *suma = r->priv[hilo].suma;
    while (n) {
        size_t seg = (size_t)MIN((uint64_t)n, r->fila_bytes - col);
        while (fila >= r->yb[Y + 1]) Y++;
        if (r->priv[hilo].Y != Y) {
            volcar(r, hilo);
            memset(suma, 0, sizeof(uint64_t) * ancho);
            r->priv[hilo].Y = Y;
            r->priv[hilo].bytes = 0;
        }
        const uint8_t *p = q, *fin = q + seg;
        int px = (int)(col / (uint64_t)nc), c = (int)(col % (uint64_t)nc);
        // Cajas que toca el segmento.
        size_t x0 = (size_t)r->xde[px] * (size_t)nc, x1 = ((size_t)r->xde[(int)((col + seg - 1) / (uint64_t)nc)] + 1) * (size_t)nc;
        memset(caja + x0, 0, sizeof(uint32_t) * (x1 - x0));
        // Un trozo puede empezar o acabar a mitad de un píxel: esos bytes van uno a uno.
        if (c) {
            for (; c < nc && p < fin; c++) caja[(size_t)r->xde[px] * (size_t)nc + (size_t)c] += *p++;
            px++;
        }
        int enteros = (int)((size_t)(fin - p) / (size_t)nc);
        sumar_pixeles(r, caja, p, px, px + enteros, seguro);
        p += (size_t)enteros * (size_t)nc;
        px += enteros;
        for (c = 0; p < fin; c++) caja[(size_t)r->xde[px] * (size_t)nc + (size_t)c] += *p++;
        for (size_t x = x0; x < x1; x++) suma[x] += caja[x];
        r->priv[hilo].bytes += seg;
        q += seg;
        n -= seg;
        fila++;
        col = 0;
    }
}

int imagen_reducir(Doc *d, const Obj *img, int w, int h, Textura *t) {
    Reduccion r = {0};
    int64_t pos, len;
    int filtro = flujo_info(d, img, &pos, &len);
    r.W = (int)num(dic_get(d, img, "Width"), 0);
    r.H = (int)num(dic_get(d, img, "Height"), 0);
    r.nc = canales(d, img);
    if (filtro == FILTRO_OTRO || !r.nc || r.W < 1 || r.H < 1 || w < 1 || h < 1 || w > r.W || h > r.H || w > 65535) return 0;
    r.w = w;
    r.h = h;
    r.fila_bytes = (uint64_t)r.W * (uint64_t)r.nc;
    r.total = r.fila_bytes * (uint64_t)r.H;
    r.xb = xmalloc(sizeof(int32_t) * (size_t)(w + 1));
    r.yb = xmalloc(sizeof(int32_t) * (size_t)(h + 1));
    for (int i = 0; i <= w; i++) r.xb[i] = (int32_t)(((int64_t)i * r.W + w / 2) / w);
    for (int i = 0; i <= h; i++) r.yb[i] = (int32_t)(((int64_t)i * r.H + h / 2) / h);
    r.xde = xmalloc(sizeof(uint16_t) * (size_t)r.W);
    for (int X = 0; X < w; X++)
        for (int x = r.xb[X]; x < r.xb[X + 1]; x++) r.xde[x] = (uint16_t)X;
    r.acum = xcalloc((size_t)h, sizeof *r.acum);
    r.faltan = xmalloc(sizeof(uint64_t) * (size_t)h);
    for (int Y = 0; Y < h; Y++) r.faltan[Y] = (uint64_t)(r.yb[Y + 1] - r.yb[Y]) * r.fila_bytes;
    r.px = xmalloc((size_t)w * (size_t)h * 3);
    for (int i = 0; i < CERROJOS; i++) pthread_mutex_init(r.cerrojo + i, NULL);
    for (int i = 0; i < FLUJO_RANURAS; i++) r.priv[i].Y = -1;
    FlujoCfg cfg = {.fd = doc_fd(d), .pos = pos, .len = len, .flate = filtro == FILTRO_FLATE, .trozo = 256 * 1024,
                    .mapa = trozo_imagen, .a_trozos = 1, .ctx = &r};
    double t0 = reloj();
    int res = flujo_tuberia(&cfg);
    for (int i = 0; i < FLUJO_RANURAS; i++) volcar(&r, i);
    int ok = atomic_load(&r.hechas) == h && res == 0;
    traza("imagen de %d x %d reducida a %d x %d en %.1f ms (%d partes: %d tramos, %d descartados, %d seguidas; %.0f%% en 16 bits)",
          r.W, r.H, w, h, (reloj() - t0) * 1e3, flujo_estad.partes, flujo_estad.tramos_ok, flujo_estad.tramos_descartados,
          flujo_estad.seguidas, 100.0 * (double)flujo_estad.bytes16 / (double)(flujo_estad.bytes16 + flujo_estad.bytes8 + 1));
    traza("tubería: leer %.0f, decodificar %.0f, coser %.0f, mapa %.0f, orden %.0f, espera %.0f ms entre todos los hilos",
          flujo_estad.t_leer * 1e3, flujo_estad.t_decodificar * 1e3, flujo_estad.t_coser * 1e3, flujo_estad.t_mapa * 1e3,
          flujo_estad.t_orden * 1e3, flujo_estad.t_espera * 1e3);
    for (int i = 0; i < h; i++) free(r.acum[i]);
    for (int i = 0; i < FLUJO_RANURAS; i++) {
        free(r.priv[i].suma);
        free(r.priv[i].caja);
    }
    for (int i = 0; i < CERROJOS; i++) pthread_mutex_destroy(r.cerrojo + i);
    free(r.acum);
    free(r.faltan);
    free(r.xb);
    free(r.yb);
    free(r.xde);
    if (!ok) {
        free(r.px);
        return 0;
    }
    t->w = w;
    t->h = h;
    t->n = 3;
    t->px = r.px;
    return 1;
}
