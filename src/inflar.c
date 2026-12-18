// Deflate: tablas de Huffman, cabeceras de bloque, buscador de bloques y decodificación por lotes en paralelo.
#include "inflar.h"
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#include <zlib.h>

enum { TB_LIT = 11, TB_DIS = 8, TB_PRE = 7, MAX_LIT = 2400, MAX_DIS = 420 };
enum { MASCARA_LIT = (1 << TB_LIT) - 1, MASCARA_DIS = (1 << TB_DIS) - 1 };
enum { VENTANA = 32768 };
enum { R_ERROR = -1, R_FIN = 1, R_LLENO, R_BLOQUE, R_ENTRADA };
enum { F_CABECERA, F_HUFFMAN, F_ALMACENADO };

// Entrada de tabla: bits 0-7, bits que consume (código + extra); bits 8-11, longitud del código (o bits de la
// subtabla); bits 16-31, literal, base de longitud o de distancia, o inicio de la subtabla.
#define E_LIT 0x80000000u
#define E_EXC 0x00008000u
#define E_SUB 0x00004000u
#define E_FIN 0x00002000u
#define E_MAL 0x00001000u

// Tabla `par`, de 64 bits, con el mismo índice que la primaria de literales y longitudes. Cada entrada resuelve
// todo lo que cabe en esos TB_LIT bits; los bits 0-7 son siempre los que consume en total.
//   P_PAR  copia completa: bits 16-24, longitud; 25-29, bit donde empiezan los bits extra de la distancia
//          (lo que consumen la longitud y el código de distancia); 32-46, base de la distancia.
//   P_LIT  literales: bits 16-24, cuántos (1 o 2); 48-55 y 56-63, sus valores. Los campos de distancia
//          dan cero, de modo que el núcleo los trata como una copia cuyos primeros símbolos se sustituyen.
//   ninguna de las dos: lo que sea se decodifica con las tablas de dos niveles.
#define P_PAR 0x100u
#define P_LIT 0x200u

typedef struct {
    const uint8_t *buf, *fin;  // entrada cargada
    const uint8_t *lim_in;     // a partir de aquí no se empieza otro símbolo
    const uint8_t *in;
    int64_t pos0;              // posición de buf[0] dentro del flujo comprimido
    uint64_t bb;
    int bc;
    int fase, final, saltar, parcial, agotada;
    uint32_t resto;
    uint32_t lit[MAX_LIT], dis[MAX_DIS];
    uint64_t par[1 << TB_LIT];
} Inflador;


static inline uint64_t cargar64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;  // little-endian en todas las plataformas que nos importan
}

#define RECARGA() \
    do { \
        bb |= cargar64(in) << bc; \
        in += (63 - bc) >> 3; \
        bc |= 56; \
    } while (0)

static const uint16_t BASE_LARGO[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                        31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t EXTRA_LARGO[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t BASE_DIST[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                       193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t EXTRA_DIST[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static inline uint32_t entrada_lit(int s) {
    if (s < 256) return E_LIT | ((uint32_t)s << 16);
    if (s == 256) return E_EXC | E_FIN;
    if (s < 286) return (uint32_t)BASE_LARGO[s - 257] << 16;
    return E_EXC | E_MAL;
}

// Los bits de un byte en orden inverso (los códigos de Huffman se leen empezando por el bit más significativo).
static uint8_t inverso8[256];
__attribute__((constructor)) static void preparar_inverso(void) {
    for (int i = 0; i < 256; i++) {
        int r = 0;
        for (int k = 0; k < 8; k++) r |= ((i >> k) & 1) << (7 - k);
        inverso8[i] = (uint8_t)r;
    }
}
static inline unsigned invertir(unsigned c, int l) { return ((unsigned)inverso8[c & 0xFF] << 8 | inverso8[c >> 8]) >> (16 - l); }

// Construye una tabla de decodificación con códigos canónicos leídos del bit menos significativo.
// tipo: 0 literales/longitudes, 1 distancias, 2 precódigo. Devuelve 0 si las longitudes no forman un código
// (sobran códigos) o no cabe; *completo indica si el código es completo.
//
// Los símbolos se ordenan por longitud de código: así el código canónico de cada uno es el anterior más uno y
// todos los de una misma longitud rellenan el mismo número de entradas.
static int construir(uint32_t *tab, int tb, int cap, const uint8_t *lens, int n, int tipo, int *completo) {
    int cuenta[16] = {0};
    for (int i = 0; i < n; i++) cuenta[lens[i]]++;
    cuenta[0] = 0;
    int libres = 1, usados = 0, pos[17];
    for (int l = 1; l <= 15; l++) {
        libres = libres * 2 - cuenta[l];
        if (libres < 0) return 0;
        pos[l] = usados;
        usados += cuenta[l];
    }
    *completo = libres == 0;
    int primaria = 1 << tb;
    // Con un código completo todas las entradas primarias quedan escritas más abajo.
    if (libres)
        for (int i = 0; i < primaria; i++) tab[i] = E_EXC | E_MAL;
    if (!usados) return 1;
    uint16_t orden[288];
    for (int s = 0; s < n; s++)
        if (lens[s]) orden[pos[lens[s]]++] = (uint16_t)s;
    unsigned codigo = 0;
    int k = 0, l = 1;
    // Códigos que caben en la tabla primaria.
    for (; l <= 15 && l <= tb; l++) {
        codigo <<= 1;
        int paso = 1 << l;
        for (int j = cuenta[l]; j > 0; j--, codigo++) {
            int s = orden[k++];
            uint32_t e;
            int extra = 0;
            if (tipo == 0) {
                e = entrada_lit(s) & 0xFFFFF000u;
                if (s > 256 && s < 286) extra = EXTRA_LARGO[s - 257];
            } else if (tipo == 1) {
                if (s < 30) {
                    e = (uint32_t)BASE_DIST[s] << 16;
                    extra = EXTRA_DIST[s];
                } else
                    e = E_EXC | E_MAL;
            } else
                e = (uint32_t)s << 16;
            e |= ((uint32_t)l << 8) | (uint32_t)(l + extra);
            for (int i = (int)invertir(codigo, l); i < primaria; i += paso) tab[i] = e;
        }
    }
    if (k == usados) return 1;
    // Códigos largos: una subtabla por prefijo, del tamaño de su código más largo. En orden canónico los de un
    // mismo prefijo van seguidos y el último es el más largo.
    int libre = primaria, k0 = k, l0 = l;
    unsigned codigo0 = codigo;
    for (int pasada = 0; pasada < 2; pasada++) {
        // Primera pasada: reservar cada subtabla (se sabe su tamaño al acabar el prefijo). Segunda: rellenar.
        k = k0;
        codigo = codigo0;
        int previo = -1, ultimo = 0;
        for (l = l0; l <= 15; l++) {
            codigo <<= 1;
            for (int j = cuenta[l]; j > 0; j--, codigo++) {
                int s = orden[k++], rev = (int)invertir(codigo, l), p = rev & (primaria - 1);
                if (!pasada) {
                    if (p != previo && previo >= 0) {
                        int sb = ultimo - tb;
                        if (libre + (1 << sb) > cap) return 0;
                        tab[previo] = E_EXC | E_SUB | ((uint32_t)libre << 16) | ((uint32_t)sb << 8) | (uint32_t)tb;
                        for (int i = 0; i < (1 << sb); i++) tab[libre + i] = E_EXC | E_MAL;
                        libre += 1 << sb;
                    }
                    previo = p;
                    ultimo = l;
                    continue;
                }
                uint32_t e;
                int extra = 0;
                if (tipo == 0) {
                    e = entrada_lit(s) & 0xFFFFF000u;
                    if (s > 256 && s < 286) extra = EXTRA_LARGO[s - 257];
                } else if (tipo == 1) {
                    if (s < 30) {
                        e = (uint32_t)BASE_DIST[s] << 16;
                        extra = EXTRA_DIST[s];
                    } else
                        e = E_EXC | E_MAL;
                } else
                    e = (uint32_t)s << 16;
                int sb = (int)((tab[p] >> 8) & 15), ls = l - tb;
                uint32_t ini = tab[p] >> 16;
                e |= ((uint32_t)ls << 8) | (uint32_t)(ls + extra);
                for (int i = rev >> tb; i < (1 << sb); i += 1 << ls) tab[ini + (uint32_t)i] = e;
            }
        }
        if (!pasada && previo >= 0) {
            int sb = ultimo - tb;
            if (libre + (1 << sb) > cap) return 0;
            tab[previo] = E_EXC | E_SUB | ((uint32_t)libre << 16) | ((uint32_t)sb << 8) | (uint32_t)tb;
            for (int i = 0; i < (1 << sb); i++) tab[libre + i] = E_EXC | E_MAL;
            libre += 1 << sb;
        }
    }
    return 1;
}

static inline unsigned tomar(Inflador *z, int n) {
    unsigned v = (unsigned)z->bb & ((1u << n) - 1);
    z->bb >>= n;
    z->bc -= n;
    return v;
}
// Recarga para las cabeceras, que leen cientos de bits seguidos sin que nadie vigile la entrada: pasado el
// final (más un margen que cabe en INFLAR_RELLENO) da ceros, y la cabecera resultará inválida o se rechazará
// al terminar por haberse salido.
static inline void recargar(Inflador *z) {
    if (RARO(z->in > z->fin + (INFLAR_RELLENO - 16))) {
        z->bc |= 56;
        z->agotada = 1;
        return;
    }
    z->bb |= cargar64(z->in) << z->bc;
    z->in += (63 - z->bc) >> 3;
    z->bc |= 56;
}

// Rellena `par` a partir de las dos tablas ya construidas. Recorre los índices uno a uno, sin saltos (el tipo
// de entrada cambia de un índice al siguiente sin orden ninguno): se calculan las variantes y se elige.
static void construir_par(Inflador *z) {
    const uint32_t *restrict lit = z->lit, *restrict dis = z->dis;
    uint64_t *restrict par = z->par;
    for (unsigned i = 0; i < (1u << TB_LIT); i++) {
        uint32_t e = lit[i];
        unsigned n1 = e & 0xFF;
        // Lo que sigue al primer símbolo, como literal y como distancia. (En las entradas de subtabla n1 es
        // TB_LIT y en las inválidas 0: el índice sigue dentro de la tabla, y el resultado no se usa.)
        uint32_t e2 = lit[i >> n1], d = dis[(i >> n1) & MASCARA_DIS];
        unsigned n2 = e2 & 0xFF, ld = (d >> 8) & 15;
        uint64_t uno = P_LIT | n1 | 1u << 16 | (uint64_t)n1 << 25 | (uint64_t)((e >> 16) & 0xFF) << 48;
        uint64_t dos = P_LIT | (n1 + n2) | 2u << 16 | (uint64_t)(n1 + n2) << 25 | (uint64_t)((e >> 16) & 0xFF) << 48 |
                       (uint64_t)((e2 >> 16) & 0xFF) << 56;
        // Longitud con sus bits extra dentro del índice (se suma ya) y el código de la distancia.
        unsigned largo = ((e >> 16) & 0x1FF) + ((i & ((1u << n1) - 1)) >> ((e >> 8) & 15));
        uint64_t copia = P_PAR | (n1 + (d & 0xFF)) | (uint64_t)largo << 16 | (uint64_t)(n1 + ld) << 25 | (uint64_t)(d >> 16) << 32;
        int cabe2 = (e2 & E_LIT) && n1 + n2 <= TB_LIT, cabe_d = !(d & E_EXC) && n1 + ld <= TB_LIT;
        uint64_t p = e & E_LIT ? (cabe2 ? dos : uno) : (cabe_d ? copia : 0);
        par[i] = e & E_EXC ? 0 : p;
    }
}

// Lee la cabecera del bloque siguiente y deja listas las tablas. 0 si es inválida.
static int leer_cabecera(Inflador *z) {
    recargar(z);
    z->final = (int)tomar(z, 1);
    unsigned tipo = tomar(z, 2);
    if (tipo == 0) {
        // Alinear a byte y devolver a la entrada los bytes enteros que quedaban cargados.
        tomar(z, z->bc & 7);
        z->in -= z->bc >> 3;
        z->bb = 0;
        z->bc = 0;
        if (z->fin - z->in < 4) return 0;
        unsigned largo = z->in[0] | (z->in[1] << 8), neg = z->in[2] | (z->in[3] << 8);
        if ((largo ^ neg) != 0xFFFF) return 0;
        z->in += 4;
        z->resto = largo;
        z->fase = largo ? F_ALMACENADO : F_CABECERA;
        return 1;
    }
    uint8_t lens[288 + 32];
    int completo;
    if (tipo == 1) {
        for (int i = 0; i < 288; i++) lens[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        for (int i = 0; i < 32; i++) lens[288 + i] = 5;
        if (!construir(z->lit, TB_LIT, MAX_LIT, lens, 288, 0, &completo) ||
            !construir(z->dis, TB_DIS, MAX_DIS, lens + 288, 32, 1, &completo))
            return 0;
        construir_par(z);
        z->fase = F_HUFFMAN;
        return 1;
    }
    if (tipo != 2) return 0;
    static const uint8_t orden[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    int nlit = (int)tomar(z, 5) + 257, ndis = (int)tomar(z, 5) + 1, npre = (int)tomar(z, 4) + 4;
    if (nlit > 286 || ndis > 30) return 0;
    uint8_t pl[19] = {0};
    for (int i = 0; i < npre; i++) {
        if (z->bc < 3) recargar(z);
        pl[orden[i]] = (uint8_t)tomar(z, 3);
    }
    uint32_t pre[1 << TB_PRE];
    if (!construir(pre, TB_PRE, 1 << TB_PRE, pl, 19, 2, &completo)) return 0;
    int total = nlit + ndis, i = 0;
    while (i < total) {
        if (z->bc < 14) recargar(z);
        uint32_t e = pre[z->bb & ((1 << TB_PRE) - 1)];
        if (e & E_EXC) return 0;
        tomar(z, (int)((e >> 8) & 15));
        unsigned s = e >> 16;
        if (s < 16) {
            lens[i++] = (uint8_t)s;
            continue;
        }
        int rep;
        uint8_t v = 0;
        if (s == 16) {
            if (!i) return 0;
            v = lens[i - 1];
            rep = 3 + (int)tomar(z, 2);
        } else if (s == 17)
            rep = 3 + (int)tomar(z, 3);
        else
            rep = 11 + (int)tomar(z, 7);
        if (i + rep > total) return 0;
        while (rep--) lens[i++] = v;
    }
    if (!lens[256]) return 0;
    if (!construir(z->lit, TB_LIT, MAX_LIT, lens, nlit, 0, &completo) ||
        !construir(z->dis, TB_DIS, MAX_DIS, lens + nlit, ndis, 1, &completo))
        return 0;
    if (z->agotada || z->in > z->fin + 8) return 0;
    construir_par(z);
    z->fase = F_HUFFMAN;
    return 1;
}

// Copia con solapamiento a menos de 16 bytes de distancia: el patrón se repite. Con NEON se extiende a 16 bytes
// con una permutación y se va escribiendo a saltos que son múltiplos de la distancia.
#if defined(__aarch64__) && !defined(SIN_NEON)
#include <arm_neon.h>
static uint8_t permuta[16][16], salto_copia[16];
static void preparar_copia(void) {
    if (salto_copia[1]) return;
    for (int d = 15; d >= 1; d--) {
        for (int i = 0; i < 16; i++) permuta[d][i] = (uint8_t)(i % d);
        salto_copia[d] = (uint8_t)(16 - 16 % d);
    }
}
#define COPIA_CORTA(dst, src, dbytes, fin) \
    do { \
        uint8x16_t pat = vqtbl1q_u8(vld1q_u8((const uint8_t *)(src)), vld1q_u8(permuta[dbytes])); \
        uint8_t *q = (uint8_t *)(dst); \
        unsigned paso = salto_copia[dbytes]; \
        do { \
            vst1q_u8(q, pat); \
            q += paso; \
        } while (q < (uint8_t *)(fin)); \
    } while (0)
#else
static void preparar_copia(void) {}
#define COPIA_CORTA(dst, src, dbytes, fin) \
    do { \
        do *dst++ = *src++; \
        while (dst < fin); \
    } while (0)
#endif

// ANCHO símbolos de una vez, leyendo todo antes de escribir nada.
#define COPIA_ANCHA(dst, src) \
    do { \
        uint8_t tmp_[ANCHO * sizeof(SIM)]; \
        memcpy(tmp_, src, sizeof tmp_); \
        memcpy(dst, tmp_, sizeof tmp_); \
    } while (0)

// Los dos literales de una entrada de `par` (uno por byte), como primeros símbolos de una palabra de 64 bits.
#define SIM uint8_t
#define NUCLEO nucleo8
#define LITERALES(x) (x)
#include "inflar_nucleo.h"
#undef SIM
#undef NUCLEO
#undef LITERALES
#define SIM uint16_t
#define NUCLEO nucleo16
#define LITERALES(x) (((x) & 0xFF) | ((x) & 0xFF00) << 8)
#include "inflar_nucleo.h"
#undef SIM
#undef NUCLEO
#undef LITERALES

// Coloca el lector en una posición de bit del flujo, dentro de la entrada cargada.
static void situar(Inflador *z, const uint8_t *buf, size_t n, int64_t pos0, uint64_t bits, int parcial) {
    z->buf = buf;
    z->fin = buf + n;
    z->pos0 = pos0;
    z->parcial = parcial;
    z->lim_in = parcial ? buf + (n > 1024 ? n - 1024 : 0) : buf + n + 8;
    z->in = buf + ((int64_t)(bits >> 3) - pos0);
    z->bb = 0;
    z->bc = 0;
    if (z->fase == F_ALMACENADO) return;  // dentro de un bloque almacenado la posición ya es de byte
    recargar(z);
    tomar(z, (int)(bits & 7));
}
static inline uint64_t posicion(const Inflador *z) {
    return (uint64_t)(z->pos0 + (z->in - z->buf)) * 8 - (uint64_t)z->bc;
}

// --------------------------------------------------------------------------------- una pasada

static int cabecera_zlib(const uint8_t *src, size_t n) {
    return n >= 2 && (src[0] & 15) == 8 && ((src[0] << 8) | src[1]) % 31 == 0 && !(src[1] & 32);
}

ptrdiff_t inflar_bloque(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int zlib) {
    if (cap < INFLAR_COLA) return -2;
    preparar_copia();
    Inflador *z = xmalloc(sizeof *z);
    memset(z, 0, offsetof(Inflador, lit));
    size_t salto = 0;
    if (zlib) {
        if (!cabecera_zlib(src, n)) {
            free(z);
            return -1;
        }
        salto = 2;
    }
    z->saltar = 1;
    situar(z, src, n, 0, salto * 8, 0);
    uint8_t *out = dst;
    int r = nucleo8(z, &out, dst + cap - INFLAR_COLA, dst, UINT64_MAX);
    free(z);
    if (r == R_FIN) return out - dst;
    return r == R_LLENO ? -2 : -1;
}

uint8_t *inflar_rellena(const uint8_t *src, size_t n, int zlib, size_t max, size_t pista, size_t *len) {
    preparar_copia();
    if (zlib && !cabecera_zlib(src, n)) return NULL;
    size_t cap = MIN(pista ? pista + 1 : MAX(n * 4, 4096), max) + INFLAR_COLA;
    uint8_t *dst = xmalloc(cap);
    Inflador *z = xmalloc(sizeof *z);
    memset(z, 0, offsetof(Inflador, lit));
    z->saltar = 1;
    situar(z, src, n, 0, zlib ? 16 : 0, 0);
    uint8_t *out = dst;
    int ok = 1;
    for (;;) {
        int r = nucleo8(z, &out, dst + cap - INFLAR_COLA, dst, UINT64_MAX);
        if (r == R_FIN) break;
        if (r != R_LLENO || cap - INFLAR_COLA >= max) {
            ok = 0;
            break;
        }
        size_t usado = (size_t)(out - dst);
        cap = MIN(cap * 2, max + INFLAR_COLA);
        dst = xrealloc(dst, cap);
        out = dst + usado;
    }
    free(z);
    if (!ok) {
        free(dst);
        return NULL;
    }
    *len = (size_t)(out - dst);
    return dst;
}

uint8_t *inflar_malloc(const uint8_t *src, size_t n, int zlib, size_t max, size_t *len) {
    // Copia con relleno: la entrada viene de un búfer exacto.
    uint8_t *ent = xmalloc(n + INFLAR_RELLENO);
    memcpy(ent, src, n);
    memset(ent + n, 0, INFLAR_RELLENO);
    uint8_t *dst = inflar_rellena(ent, n, zlib, max, 0, len);
    free(ent);
    return dst;
}

// --------------------------------------------------------------------------------- buscador de bloques

// Suma de Kraft (en 128-avos) de cuatro longitudes de precódigo de 3 bits empaquetadas en 12 bits.
static uint16_t kraft4[4096];
static void preparar_kraft(void) {
    static const uint8_t peso[8] = {0, 64, 32, 16, 8, 4, 2, 1};
    if (kraft4[1]) return;
    for (int i = 4095; i >= 0; i--)
        kraft4[i] = (uint16_t)(peso[i & 7] + peso[(i >> 3) & 7] + peso[(i >> 6) & 7] + peso[(i >> 9) & 7]);
}

// Comprobación barata de una cabecera de bloque dinámico que empieza en el bit k de p: decodifica las longitudes
// con el precódigo y abandona en cuanto el código de literales queda sobreasignado, que con datos al azar
// ocurre tras unos pocos símbolos. Solo acepta códigos completos (o, en distancias, uno solo o ninguno),
// que es lo que emiten los compresores.
static int plausible(const uint8_t *p, int k) {
    static const uint8_t orden[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    const uint8_t *in = p;
    uint64_t bb = 0;
    int bc = 0;
    RECARGA();
    bb >>= k + 3;
    bc -= k + 3;
    int nlit = (int)(bb & 31) + 257, ndis = (int)((bb >> 5) & 31) + 1, npre = (int)((bb >> 10) & 15) + 4;
    bb >>= 14;
    bc -= 14;
    uint8_t pl[19] = {0};
    int cuenta[8] = {0};
    for (int i = 0; i < npre; i++) {
        if (bc < 3) RECARGA();
        pl[orden[i]] = (uint8_t)(bb & 7);
        cuenta[bb & 7]++;
        bb >>= 3;
        bc -= 3;
    }
    // Tabla del precódigo: símbolo en los 5 bits bajos y longitud en los 3 altos.
    uint8_t tab[128];
    int sig[8], codigo = 0;
    cuenta[0] = 0;
    for (int l = 1; l < 8; l++) {
        codigo = (codigo + cuenta[l - 1]) << 1;
        sig[l] = codigo;
    }
    for (int s = 0; s < 19; s++) {
        int l = pl[s];
        if (!l) continue;
        int c = sig[l]++, rev = 0;
        for (int j = 0; j < l; j++) rev |= ((c >> j) & 1) << (l - 1 - j);
        for (int i = rev; i < 128; i += 1 << l) tab[i] = (uint8_t)(s | (l << 5));
    }
    // Sumas de Kraft en unidades de 2^-15.
    uint32_t kraft[2] = {0, 0};
    int total = nlit + ndis, i = 0, previo = 0, fin_bloque = 0, ndist = 0, unico = 0;
    while (i < total) {
        if (bc < 14) RECARGA();
        unsigned e = tab[bb & 127], l = e >> 5, s = e & 31;
        bb >>= l;
        bc -= (int)l;
        int rep = 1, v;
        if (s < 16)
            v = (int)s;
        else if (s == 16) {
            if (!i) return 0;
            v = previo;
            rep = 3 + (int)(bb & 3);
            bb >>= 2;
            bc -= 2;
        } else if (s == 17) {
            v = 0;
            rep = 3 + (int)(bb & 7);
            bb >>= 3;
            bc -= 3;
        } else {
            v = 0;
            rep = 11 + (int)(bb & 127);
            bb >>= 7;
            bc -= 7;
        }
        if (i + rep > total) return 0;
        previo = v;
        if (v)
            for (int j = 0; j < rep; j++, i++) {
                int d = i >= nlit;
                kraft[d] += 32768u >> v;
                if (i == 256) fin_bloque = 1;
                if (d) {
                    ndist++;
                    unico = v == 1;
                }
            }
        else
            i += rep;
        if (kraft[0] > 32768 || kraft[1] > 32768) return 0;
    }
    return fin_bloque && kraft[0] == 32768 && (kraft[1] == 32768 || ndist == 0 || (ndist == 1 && unico));
}

// Primera posición de bit en [desde, hasta) donde empieza una cabecera de bloque dinámico plausible, o -1.
// `buf` debe tener al menos 1024 bytes legibles después de la última posición probada.
//
// Una cabecera dinámica es BFINAL (1 bit), BTYPE = 2 (2 bits), HLIT, HDIST (5 + 5), HCLEN (4) y HCLEN + 4
// longitudes de 3 bits que deben formar un código completo. Se examinan 64 posiciones de bit de una vez:
// una máscara descarta las que no tienen BFINAL = 0 y BTYPE = 2, y el resto se comprueba sin saltos, con la suma de Kraft
// sacada de una tabla. Solo lo que pasa todo eso (una de cada ~250) se decodifica con `plausible`.
static int64_t buscar_bloque(const uint8_t *buf, int64_t pos0, int64_t desde, int64_t hasta) {
    for (int64_t byte = desde >> 3; byte * 8 < hasta; byte += 8) {
        const uint8_t *p = buf + (byte - pos0);
        uint64_t x = cargar64(p), y = p[8];
        // BFINAL = 0 y BTYPE = 2: bits 0, 1, 0 (el último bloque del flujo no hace falta encontrarlo).
        uint64_t cand = ~x & ~((x >> 1) | (y << 63)) & ((x >> 2) | (y << 62));
        while (cand) {
            int b = __builtin_ctzll(cand);
            cand &= cand - 1;
            const uint8_t *q = p + (b >> 3);
            int k = b & 7;
            uint64_t w = cargar64(q) >> k;
            unsigned hlit = (unsigned)(w >> 3) & 31, hdist = (unsigned)(w >> 8) & 31;
            int npre = (int)((w >> 13) & 15) + 4;
            uint64_t v = cargar64(q + 2) >> (k + 1);  // desde el bit 17 del bloque: caben 18 longitudes
            v &= ((uint64_t)1 << (3 * (npre < 18 ? npre : 18))) - 1;
            int suma = kraft4[v & 4095] + kraft4[(v >> 12) & 4095] + kraft4[(v >> 24) & 4095] +
                       kraft4[(v >> 36) & 4095] + kraft4[v >> 48];
            int ultima = kraft4[(cargar64(q + 8) >> (k + 7)) & 7];  // bit 71 = 17 + 54
            suma += npre == 19 ? ultima : 0;
            if (RARO((suma == 128) & (hlit <= 29) & (hdist <= 29))) {
                int64_t bit = byte * 8 + b;
                if (bit >= desde && bit < hasta && plausible(q, k)) return bit;
            }
        }
    }
    return -1;
}

// --------------------------------------------------------------------------------- suma de comprobación

// Adler-32 de n bytes más, a partir del valor acumulado (1 al empezar). La de zlib, que en esta plataforma va
// vectorizada; las de cada parte se juntan después, en orden, con adler32_combine.
static uint32_t adler32_sigue(uint32_t adler, const uint8_t *p, size_t n) {
    while (n) {
        uInt k = n > ((size_t)1 << 30) ? (uInt)1 << 30 : (uInt)n;
        adler = (uint32_t)adler32(adler, p, k);
        p += k;
        n -= k;
    }
    return adler;
}

// --------------------------------------------------------------------------------- marcadores

static int sin_marcadores(const uint16_t *p, size_t n) {
    uint16_t o = 0;
    for (size_t i = 0; i < n; i++) o |= p[i];
    return o < 256;
}

// Pasa a bytes n símbolos de 16 bits. `tabla` tiene 65536 entradas: las 256 primeras son la identidad (un
// literal es su propio valor) y las 32768 últimas, la ventana real anterior a la salida del tramo, que es a
// donde apuntan los marcadores. Así un símbolo se resuelve con una lectura, sin mirar de qué clase es.
static void resolver(const uint16_t *restrict s, const uint8_t *restrict tabla, uint8_t *restrict d, size_t n) {
    size_t k = 0;
#if defined(__aarch64__) && !defined(SIN_NEON)
    // Un grupo sin marcadores solo hay que estrecharlo (en texto es lo normal; en una imagen, lo raro).
    for (; k + 32 <= n; k += 32) {
        uint16x8_t a = vld1q_u16(s + k), b = vld1q_u16(s + k + 8), c = vld1q_u16(s + k + 16), e = vld1q_u16(s + k + 24);
        if (vmaxvq_u16(vorrq_u16(vorrq_u16(a, b), vorrq_u16(c, e))) < 256) {
            vst1q_u8(d + k, vcombine_u8(vmovn_u16(a), vmovn_u16(b)));
            vst1q_u8(d + k + 16, vcombine_u8(vmovn_u16(c), vmovn_u16(e)));
            continue;
        }
        for (size_t j = k; j < k + 32; j += 8) {
            uint64_t x, y;
            memcpy(&x, s + j, 8);
            memcpy(&y, s + j + 4, 8);
            uint64_t v = (uint64_t)tabla[x & 0xFFFF] | (uint64_t)tabla[(x >> 16) & 0xFFFF] << 8 |
                         (uint64_t)tabla[(x >> 32) & 0xFFFF] << 16 | (uint64_t)tabla[x >> 48] << 24 |
                         (uint64_t)tabla[y & 0xFFFF] << 32 | (uint64_t)tabla[(y >> 16) & 0xFFFF] << 40 |
                         (uint64_t)tabla[(y >> 32) & 0xFFFF] << 48 | (uint64_t)tabla[y >> 48] << 56;
            memcpy(d + j, &v, 8);
        }
    }
#endif
    for (; k < n; k++) d[k] = tabla[s[k]];
}

// --------------------------------------------------------------------------------- tubería

enum { E_LIBRE, E_DECODIFICANDO, E_DECODIFICADA, E_COSIDA, E_MAPEANDO, E_HECHA };
enum { C_ESPECULADA, C_SEGUIDA, C_CRUDA };
enum { RESERVA = 2, PIEZA = 8192, MARGEN = 160 * 1024, PRIMERA = 40 * 1024 };
#define INI_PEND INT64_MIN
#define INI_NADA ((int64_t)-1)

typedef struct {
    int estado, clase;
    unsigned k;                 // número de tramo en el plan
    int64_t nominal, fin_zona;  // zona de entrada: bytes del flujo comprimido
    _Atomic int64_t ini;        // bit donde empieza a decodificar: INI_PEND (aún no se sabe), INI_NADA o la posición
    uint8_t *ent;               // entrada cargada
    size_t ent_n;
    int64_t ent_pos;
    Inflador *z;
    uint16_t *base16;           // VENTANA marcadores + salida de 16 bits
    uint8_t *base8;             // VENTANA bytes de historial + salida
    uint8_t *tabla;             // para resolver los marcadores (ver `resolver`)
    size_t n16, n8;             // símbolos decodificados en cada modo
    int cambio;                 // pasó a modo de 8 bits
    int r;                      // resultado del núcleo
    uint64_t fin;               // bit donde se detuvo
    uint64_t pos;               // posición de su salida en el flujo decodificado (al coserla)
    uint32_t adler;
    double t_leer;
} Ranura;

typedef struct {
    const FlujoCfg *cfg;
    int hilos, especular, nran;
    size_t trozo, trozo_base, cap, cap_ent;
    pthread_mutex_t m;
    pthread_cond_t c;
    Ranura ran[FLUJO_RANURAS];
    int libres[FLUJO_RANURAS], nlibres;
    // Tramos planificados y aún sin coser, por número de tramo: [plan_ini, plan_fin).
    int plan[FLUJO_RANURAS];
    unsigned plan_ini, plan_fin;
    int64_t plan_pos;  // primer byte de la entrada sin repartir
    // Partes cosidas, por número de secuencia: [seq_orden, seq_fin); `mapa` va por seq_mapa.
    int cosidas[FLUJO_RANURAS];
    unsigned seq_orden, seq_mapa, seq_fin;
    // Cosedor: el decodificador en serie, con la ventana real y su posición exacta.
    int cosiendo, coser_pend, en_orden;
    Inflador *zs;
    uint8_t *vent, *vent2;
    size_t hist;
    uint64_t bits, salida;
    int frontera;  // `bits` es el comienzo de un bloque
    int fin_flujo, es_zlib;
    uint32_t adler;
    int activos, error, corte, fin;
    // Tareas que reparte `paralelo` mientras la tubería está en marcha.
    struct {
        void (*tarea)(void *, size_t);
        void *datos;
        size_t n, sig, pend;
        int activo;
    } sub;
} Tuberia;

FlujoEstad flujo_estad;
static Tuberia *_Atomic tuberia_activa;

static int leer_fichero(const Tuberia *t, uint8_t *buf, int64_t pos, size_t n) {
    for (size_t hecho = 0; hecho < n;) {
        ssize_t k = pread(t->cfg->fd, buf + hecho, n - hecho, t->cfg->pos + pos + (int64_t)hecho);
        if (k <= 0) return 0;
        hecho += (size_t)k;
    }
    return 1;
}

// Carga en la ranura los bytes [desde, hasta) del flujo comprimido. Si lo que queda detrás es poco, también.
static int cargar(const Tuberia *t, Ranura *r, int64_t desde, int64_t hasta) {
    int64_t len = t->cfg->len;
    if (hasta > len || len - hasta < 4096) hasta = len;
    if (hasta < desde) hasta = desde;
    if (!r->ent) r->ent = xmalloc(t->cap_ent + INFLAR_RELLENO);
    r->ent_pos = desde;
    r->ent_n = (size_t)(hasta - desde);
    int ok = leer_fichero(t, r->ent, desde, r->ent_n);
    memset(r->ent + r->ent_n, 0, INFLAR_RELLENO);
    return ok;
}

// Lee más entrada detrás de la cargada, si queda sitio y flujo. Devuelve 0 si no hay más que leer.
static int ampliar(const Tuberia *t, Ranura *r, Inflador *z) {
    int64_t len = t->cfg->len, fin = r->ent_pos + (int64_t)r->ent_n;
    size_t sitio = t->cap_ent - r->ent_n;
    if (fin >= len || sitio < 8192) return 0;
    int64_t hasta = MIN(fin + (int64_t)MIN(sitio - 4096, (size_t)PRIMERA), len);
    if (len - hasta < 4096) hasta = len;
    size_t mas = (size_t)(hasta - fin);
    if (!leer_fichero(t, r->ent + r->ent_n, fin, mas)) return 0;
    r->ent_n += mas;
    memset(r->ent + r->ent_n, 0, INFLAR_RELLENO);
    z->fin = r->ent + r->ent_n;
    z->parcial = hasta < len;
    z->lim_in = z->parcial ? z->fin - 1024 : z->fin + 8;
    return 1;
}

static void pedir_memoria(const Tuberia *t, Ranura *r, int especulada) {
    if (!r->base8) r->base8 = xmalloc(VENTANA + t->cap + INFLAR_COLA + 64);
    if (!especulada) return;
    if (!r->z) r->z = xmalloc(sizeof(Inflador));
    if (!r->base16) {
        r->base16 = xmalloc((VENTANA + t->cap + INFLAR_COLA) * sizeof(uint16_t));
        for (int k = 0; k < VENTANA; k++) r->base16[k] = (uint16_t)(0x8000 + k);
    }
    if (!r->tabla) {
        r->tabla = xcalloc(65536, 1);
        for (int k = 0; k < 256; k++) r->tabla[k] = (uint8_t)k;
    }
}

// Tramo siguiente al número k en el plan, o NULL si aún no está repartido. Mientras el tramo k no se cosa, los
// posteriores siguen en el plan con su ranura.
static Ranura *tramo_del_plan(Tuberia *t, unsigned k) {
    pthread_mutex_lock(&t->m);
    Ranura *r = k != t->plan_fin ? t->ran + t->plan[k % FLUJO_RANURAS] : NULL;
    pthread_mutex_unlock(&t->m);
    return r;
}

// Etapa en paralelo: decodifica una zona a ciegas, desde su primer bloque hasta donde empieza la siguiente.
static void decodificar(Tuberia *t, Ranura *r) {
    r->n16 = r->n8 = 0;
    r->cambio = 0;
    r->r = R_ERROR;
    r->t_leer = 0;
    if (r->clase == C_CRUDA) {
        pedir_memoria(t, r, 0);
        r->n8 = (size_t)(r->fin_zona - r->nominal);
        r->r = leer_fichero(t, r->base8 + VENTANA, r->nominal, r->n8) ? R_BLOQUE : R_ERROR;
        return;
    }
    pedir_memoria(t, r, 1);
    double t0 = reloj();
    if (!cargar(t, r, r->nominal, r->fin_zona + PRIMERA)) {
        atomic_store(&r->ini, INI_NADA);
        return;
    }
    // Primera cabecera plausible dentro de la zona (el buscador mira hasta 1100 bytes más allá de cada una).
    int64_t hasta = MIN(r->fin_zona, r->ent_pos + (int64_t)r->ent_n - 1100);
    int64_t ini = hasta > r->nominal ? buscar_bloque(r->ent, r->ent_pos, r->nominal * 8, hasta * 8) : -1;
    atomic_store(&r->ini, ini < 0 ? INI_NADA : ini);
    r->t_leer = reloj() - t0;
    if (ini < 0) return;
    Inflador *z = r->z;
    memset(z, 0, offsetof(Inflador, lit));
    z->saltar = 1;
    situar(z, r->ent, r->ent_n, r->ent_pos, (uint64_t)ini, r->ent_pos + (int64_t)r->ent_n < t->cfg->len);
    uint16_t *ini16 = r->base16 + VENTANA, *o16 = ini16;
    uint8_t *ini8 = NULL, *o8 = NULL;
    uint64_t meta = (uint64_t)r->fin_zona * 8;
    unsigned sig = r->k + 1;
    for (;;) {
        // En 16 bits se para en cada bloque, para ver si la ventana propia ya no tiene marcadores.
        int res = r->cambio ? nucleo8(z, &o8, r->base8 + VENTANA + t->cap, ini8 - VENTANA, meta)
                            : nucleo16(z, &o16, ini16 + t->cap, r->base16, 0);
        if (r->cambio)
            r->n8 = (size_t)(o8 - ini8);
        else
            r->n16 = (size_t)(o16 - ini16);
        r->r = res;
        if (res == R_ENTRADA && ampliar(t, r, z)) continue;
        if (res != R_BLOQUE) break;
        uint64_t pos = posicion(z);
        if (pos >= meta) {
            // Frontera de bloque al final de la zona: ¿es donde empieza el tramo siguiente? Si este no encontró
            // bloque, o el suyo está más allá, se sigue hasta ahí; si aún no se sabe, lo arreglará el cosedor.
            int mas = 0;
            for (;;) {
                Ranura *s = tramo_del_plan(t, sig);
                int64_t suyo = s ? atomic_load(&s->ini) : INI_PEND;
                if (suyo == INI_PEND) break;
                if (suyo >= 0) {
                    if ((uint64_t)suyo > pos) {
                        meta = (uint64_t)suyo;
                        mas = 1;
                    }
                    break;
                }
                sig++;
                if (pos < (uint64_t)s->fin_zona * 8) {
                    meta = (uint64_t)s->fin_zona * 8;
                    mas = 1;
                    break;
                }
            }
            if (!mas) break;
        }
        if (!r->cambio && r->n16 >= VENTANA && sin_marcadores(o16 - VENTANA, VENTANA)) {
            // La ventana propia ya no tiene marcadores: seguir en bytes, a continuación de donde irá la parte
            // de 16 bits una vez resuelta.
            r->cambio = 1;
            ini8 = o8 = r->base8 + VENTANA + r->n16;
            for (size_t k = 0; k < VENTANA; k++) ini8[(ptrdiff_t)k - VENTANA] = (uint8_t)o16[(ptrdiff_t)k - VENTANA];
        }
    }
    r->fin = posicion(z);
}

// Últimos VENTANA bytes del flujo tras añadir n bytes a los que había en `vent`.
static void avanzar_ventana(Tuberia *t, const uint8_t *nuevos, size_t n) {
    if (n >= VENTANA)
        memcpy(t->vent, nuevos + n - VENTANA, VENTANA);
    else {
        memmove(t->vent, t->vent + n, VENTANA - n);
        memcpy(t->vent + VENTANA - n, nuevos, n);
    }
    t->hist = MIN((size_t)VENTANA, t->hist + n);
}

// El cosedor da por bueno un tramo especulado que empieza justo donde él está: le entrega la ventana real y se
// queda con la que resulta tras su salida y con su estado, para seguir desde donde acabó.
static void aceptar(Tuberia *t, Ranura *r) {
    memcpy(r->tabla + 32768, t->vent, VENTANA);
    const uint8_t *bytes = r->base8 + VENTANA + r->n16;  // lo decodificado ya en bytes
    if (r->n8 >= VENTANA)
        avanzar_ventana(t, bytes, r->n8);
    else {
        // Hacen falta los últimos símbolos de la parte de 16 bits, ya resueltos.
        size_t m = MIN((size_t)VENTANA - r->n8, r->n16);
        resolver(r->base16 + VENTANA + r->n16 - m, r->tabla, t->vent2, m);
        avanzar_ventana(t, t->vent2, m);
        avanzar_ventana(t, bytes, r->n8);
    }
    t->hist = VENTANA;
    memcpy(t->zs, r->z, sizeof *t->zs);
    t->bits = r->fin;
    t->frontera = t->zs->fase == F_CABECERA;
    if (r->r == R_FIN) t->fin_flujo = 1;
}

// El cosedor decodifica él mismo, con la ventana real, desde donde está hasta la primera frontera de bloque
// en `meta` o después (o hasta llenar la ranura). Devuelve 0 si los datos no valen.
static int seguir(Tuberia *t, Ranura *s, uint64_t meta) {
    pedir_memoria(t, s, 0);
    int64_t desde = (int64_t)(t->bits >> 3);
    s->n16 = s->n8 = 0;
    s->cambio = 0;
    if (!cargar(t, s, desde, desde + (int64_t)(t->cap_ent - 8192))) return 0;
    int parcial = s->ent_pos + (int64_t)s->ent_n < t->cfg->len;
    memcpy(s->base8, t->vent, VENTANA);
    situar(t->zs, s->ent, s->ent_n, s->ent_pos, t->bits, parcial);
    uint8_t *ini8 = s->base8 + VENTANA, *out = ini8;
    int res = nucleo8(t->zs, &out, ini8 + t->cap, ini8 - t->hist, meta);
    s->n8 = (size_t)(out - ini8);
    s->r = res;
    uint64_t antes = t->bits;
    t->bits = posicion(t->zs);
    avanzar_ventana(t, ini8, s->n8);
    t->frontera = t->zs->fase == F_CABECERA;
    if (res == R_FIN) t->fin_flujo = 1;
    if (res == R_ERROR) return 0;
    // Sin avance: el flujo está cortado.
    return s->n8 || t->bits != antes || res == R_FIN;
}

static void soltar(Tuberia *t, Ranura *r) {
    r->estado = E_LIBRE;
    t->libres[t->nlibres++] = (int)(r - t->ran);
    t->coser_pend = 1;
}

static void entregar(Tuberia *t, Ranura *r) {
    size_t n = r->n16 + r->n8;
    if (!n) {
        soltar(t, r);
        return;
    }
    r->pos = t->salida;
    t->salida += n;
    r->estado = E_COSIDA;
    t->cosidas[t->seq_fin++ % FLUJO_RANURAS] = (int)(r - t->ran);
    flujo_estad.partes++;
    flujo_estad.bytes16 += r->n16;
    flujo_estad.bytes8 += r->n8;
}

// Etapa en serie: avanza por el flujo todo lo que se pueda. Se entra y se sale con el cerrojo echado.
static void coser(Tuberia *t) {
    while (!t->fin_flujo && !t->error && !t->corte) {
        Ranura *c = t->plan_ini != t->plan_fin ? t->ran + t->plan[t->plan_ini % FLUJO_RANURAS] : NULL;
        uint64_t meta = UINT64_MAX;
        if (!t->cfg->flate) {
            // Sin filtro no hay nada que coser: las zonas pasan tal cual, en orden.
            if (!c) {
                if (t->plan_pos >= t->cfg->len) t->fin_flujo = 1;
                return;
            }
            if (c->estado != E_DECODIFICADA) return;
            t->plan_ini++;
            if (c->r == R_ERROR) {
                t->error = 1;
                return;
            }
            entregar(t, c);
            continue;
        }
        if (c) {
            int64_t ini = atomic_load(&c->ini);
            if (c->estado == E_DECODIFICADA) {
                if (ini < 0 || (uint64_t)ini < t->bits || c->r == R_ERROR) {
                    // No encontró bloque, o lo que encontró no era un comienzo de verdad.
                    t->plan_ini++;
                    if (ini >= 0) flujo_estad.tramos_descartados++;
                    soltar(t, c);
                    continue;
                }
                if ((uint64_t)ini == t->bits && t->frontera) {
                    t->plan_ini++;
                    pthread_mutex_unlock(&t->m);
                    aceptar(t, c);
                    pthread_mutex_lock(&t->m);
                    // El tamaño de las zonas se ajusta a lo que comprime el flujo, para que la salida de
                    // cada una quepa en su ranura.
                    size_t n = c->n16 + c->n8;
                    double ent = (double)(c->fin / 8) - (double)(ini / 8);
                    if (c->r == R_LLENO)
                        t->trozo = MAX(t->trozo / 2, (size_t)16384);
                    else if (ent > 4096)
                        t->trozo = (size_t)fmin((double)t->trozo_base, fmax(16384, (double)t->cap / (1.5 * fmax(1, (double)n / ent))));
                    flujo_estad.tramos_ok++;
                    entregar(t, c);
                    continue;
                }
                meta = (uint64_t)ini;
            } else {
                // Aún decodificando. Lo que falte hasta su comienzo se puede ir haciendo.
                if (ini == INI_NADA) return;
                meta = ini == INI_PEND ? (uint64_t)c->nominal * 8 : (uint64_t)ini;
                if (t->bits >= meta && t->frontera) return;
            }
        } else if (t->especular && t->plan_pos + 2048 < t->cfg->len)
            return;  // enseguida habrá un tramo repartido
        if (!t->nlibres) return;
        Ranura *s = t->ran + t->libres[--t->nlibres];
        s->estado = E_DECODIFICANDO;
        s->clase = C_SEGUIDA;
        pthread_mutex_unlock(&t->m);
        int ok = seguir(t, s, meta);
        pthread_mutex_lock(&t->m);
        flujo_estad.seguidas++;
        entregar(t, s);
        if (!ok) t->error = 1;
    }
}

// Etapa en paralelo: resuelve los marcadores de una parte ya cosida, calcula su suma y se la pasa a `mapa`.
static void mapear(Tuberia *t, Ranura *r, int hilo, uint8_t **mesa) {
    const FlujoCfg *cfg = t->cfg;
    Parte p = {.ranura = (int)(r - t->ran), .hilo = hilo};
    uint8_t *bytes = r->base8 + VENTANA;
    uint32_t ad = 1;
    if (cfg->a_trozos) {
        if (r->n16 && !*mesa) *mesa = xmalloc(PIEZA + 64);
        for (size_t k = 0; k < r->n16; k += PIEZA) {
            size_t m = MIN((size_t)PIEZA, r->n16 - k);
            resolver(r->base16 + VENTANA + k, r->tabla, *mesa, m);
            if (t->es_zlib) ad = adler32_sigue(ad, *mesa, m);
            p.datos = *mesa;
            p.n = m;
            p.pos = r->pos + k;
            if (cfg->mapa) cfg->mapa(cfg->ctx, &p);
        }
        if (r->n8) {
            if (t->es_zlib) ad = adler32_sigue(ad, bytes + r->n16, r->n8);
            p.datos = bytes + r->n16;
            p.n = r->n8;
            p.pos = r->pos + r->n16;
            if (cfg->mapa) cfg->mapa(cfg->ctx, &p);
        }
    } else {
        // Los últimos VENTANA símbolos antes del cambio a bytes ya se copiaron sin marcadores.
        if (r->n16) resolver(r->base16 + VENTANA, r->tabla, bytes, r->cambio ? r->n16 - VENTANA : r->n16);
        if (t->es_zlib) ad = adler32_sigue(ad, bytes, r->n16 + r->n8);
        p.datos = bytes;
        p.n = r->n16 + r->n8;
        p.pos = r->pos;
        if (cfg->mapa) cfg->mapa(cfg->ctx, &p);
    }
    r->adler = ad;
}

// `paralelo` llamado mientras la tubería está en marcha: las tareas se las reparten sus hilos (quien llama
// hace las que pueda y espera al resto). Devuelve 0 si no puede (ya hay un reparto en curso).
static int repartir(size_t n, void *datos, void (*tarea)(void *, size_t)) {
    Tuberia *t = atomic_load(&tuberia_activa);
    if (!t || t->hilos < 2) return 0;
    pthread_mutex_lock(&t->m);
    if (t->sub.activo) {
        pthread_mutex_unlock(&t->m);
        return 0;
    }
    t->sub.tarea = tarea;
    t->sub.datos = datos;
    t->sub.n = t->sub.pend = n;
    t->sub.sig = 0;
    t->sub.activo = 1;
    pthread_cond_broadcast(&t->c);
    while (t->sub.sig < n) {
        size_t i = t->sub.sig++;
        pthread_mutex_unlock(&t->m);
        tarea(datos, i);
        pthread_mutex_lock(&t->m);
        t->sub.pend--;
    }
    while (t->sub.pend) pthread_cond_wait(&t->c, &t->m);
    t->sub.activo = 0;
    pthread_cond_broadcast(&t->c);
    pthread_mutex_unlock(&t->m);
    return 1;
}

static void trabajar(void *datos, size_t hilo) {
    Tuberia *t = datos;
    const FlujoCfg *cfg = t->cfg;
    uint8_t *mesa = NULL;
    pthread_mutex_lock(&t->m);
    for (;;) {
        // Lo primero, las tareas que alguien ha repartido con `paralelo` y está esperando.
        if (t->sub.activo && t->sub.sig < t->sub.n) {
            size_t i = t->sub.sig++;
            pthread_mutex_unlock(&t->m);
            t->sub.tarea(t->sub.datos, i);
            pthread_mutex_lock(&t->m);
            if (!--t->sub.pend) pthread_cond_broadcast(&t->c);
            continue;
        }
        if (t->fin) break;
        if (!t->error && !t->corte) {
            // En orden: la parte más antigua, si ya pasó por `mapa`.
            Ranura *r = t->seq_orden != t->seq_fin ? t->ran + t->cosidas[t->seq_orden % FLUJO_RANURAS] : NULL;
            if (r && !t->en_orden && r->estado == E_HECHA) {
                t->en_orden = 1;
                t->activos++;
                pthread_mutex_unlock(&t->m);
                double t0 = reloj();
                size_t n = r->n16 + r->n8;
                if (t->es_zlib) t->adler = (uint32_t)adler32_combine(t->adler, r->adler, (z_off_t)n);
                Parte p = {cfg->a_trozos ? NULL : r->base8 + VENTANA, n, r->pos, (int)(r - t->ran), (int)hilo};
                int corte = cfg->orden ? cfg->orden(cfg->ctx, &p) : 0;
                pthread_mutex_lock(&t->m);
                flujo_estad.t_orden += reloj() - t0;
                t->activos--;
                t->en_orden = 0;
                t->seq_orden++;
                soltar(t, r);
                if (corte) t->corte = corte;
                pthread_cond_broadcast(&t->c);
                continue;
            }
            if (!t->cosiendo && t->coser_pend && !t->fin_flujo) {
                t->coser_pend = 0;
                t->cosiendo = 1;
                t->activos++;
                double t0 = reloj();
                coser(t);
                flujo_estad.t_coser += reloj() - t0;
                t->activos--;
                t->cosiendo = 0;
                pthread_cond_broadcast(&t->c);
                continue;
            }
            if (t->seq_mapa != t->seq_fin) {
                r = t->ran + t->cosidas[t->seq_mapa++ % FLUJO_RANURAS];
                r->estado = E_MAPEANDO;
                t->activos++;
                pthread_mutex_unlock(&t->m);
                double t0 = reloj();
                mapear(t, r, (int)hilo, &mesa);
                pthread_mutex_lock(&t->m);
                flujo_estad.t_mapa += reloj() - t0;
                t->activos--;
                r->estado = E_HECHA;
                pthread_cond_broadcast(&t->c);
                continue;
            }
            // Repartir otra zona, dejando ranuras libres para el cosedor.
            int64_t len = cfg->len;
            if ((t->especular || !cfg->flate) && !t->fin_flujo && t->plan_pos < len && (!cfg->flate || t->plan_pos + 2048 < len) &&
                t->nlibres > RESERVA && t->plan_fin - t->plan_ini < (unsigned)(t->nran - RESERVA)) {
                r = t->ran + t->libres[--t->nlibres];
                r->estado = E_DECODIFICANDO;
                r->clase = cfg->flate ? C_ESPECULADA : C_CRUDA;
                r->k = t->plan_fin;
                r->nominal = t->plan_pos;
                r->fin_zona = MIN(t->plan_pos + (int64_t)t->trozo, len);
                if (cfg->flate && len - r->fin_zona < 4096) r->fin_zona = len;
                t->plan_pos = r->fin_zona;
                atomic_store(&r->ini, INI_PEND);
                t->plan[t->plan_fin++ % FLUJO_RANURAS] = (int)(r - t->ran);
                t->coser_pend = 1;
                t->activos++;
                pthread_cond_broadcast(&t->c);
                pthread_mutex_unlock(&t->m);
                double t0 = reloj();
                decodificar(t, r);
                pthread_mutex_lock(&t->m);
                flujo_estad.t_leer += r->t_leer;
                flujo_estad.t_decodificar += reloj() - t0 - r->t_leer;
                t->activos--;
                r->estado = E_DECODIFICADA;
                t->coser_pend = 1;
                pthread_cond_broadcast(&t->c);
                continue;
            }
        }
        if (!t->activos && !t->sub.activo && (t->error || t->corte || (t->fin_flujo && t->seq_orden == t->seq_fin))) {
            t->fin = 1;
            pthread_cond_broadcast(&t->c);
            break;
        }
        double t0 = reloj();
        pthread_cond_wait(&t->c, &t->m);
        flujo_estad.t_espera += reloj() - t0;
    }
    pthread_mutex_unlock(&t->m);
    free(mesa);
}

int flujo_tuberia(const FlujoCfg *cfg) {
    memset(&flujo_estad, 0, sizeof flujo_estad);
    preparar_kraft();
    preparar_copia();
    Tuberia *t = xcalloc(1, sizeof *t);
    t->cfg = cfg;
    t->hilos = MIN(cfg->hilos > 0 ? cfg->hilos : nucleos(), (FLUJO_RANURAS - 2 * RESERVA) / 2);
#ifndef __APPLE__
    t->hilos = 1;
#endif
    // Otra tubería en marcha (o un reparto de `paralelo`) ya ocupa los núcleos: esta va en serie.
    if (atomic_load(&tuberia_activa)) t->hilos = 1;
    t->trozo = t->trozo_base = cfg->flate ? (cfg->trozo ? cfg->trozo : 192 * 1024) : (cfg->trozo ? cfg->trozo * 4 : 1024 * 1024);
    t->especular = cfg->flate && t->hilos > 1 && (int64_t)t->trozo * 2 <= cfg->len;
    // Salida por ranura: hasta 6 veces la entrada de una zona. Si el flujo comprime más, las zonas se acortan;
    // la que aun así no quepa se queda a medias y el cosedor continúa desde ahí.
    t->cap = cfg->flate ? MAX(t->trozo * 6, (size_t)1 << 19) : t->trozo;
    t->cap_ent = t->trozo + MARGEN;
    t->nran = MIN((int)FLUJO_RANURAS, t->hilos > 1 ? 2 * t->hilos + 2 * RESERVA : 1 + RESERVA);
    for (int i = t->nran - 1; i >= 0; i--) t->libres[t->nlibres++] = i;
    pthread_mutex_init(&t->m, NULL);
    pthread_cond_init(&t->c, NULL);
    t->adler = 1;
    t->frontera = 1;
    t->coser_pend = 1;
    int resultado = 0;
    if (cfg->flate) {
        t->zs = xcalloc(1, sizeof(Inflador));
        t->zs->saltar = 1;
        t->vent = xcalloc(2, VENTANA);
        t->vent2 = t->vent + VENTANA;
        uint8_t cab[2];
        if (cfg->len < 2 || pread(cfg->fd, cab, 2, cfg->pos) != 2) resultado = -1;
        t->es_zlib = !resultado && cabecera_zlib(cab, 2);
        if (t->es_zlib) t->bits = 16;  // si no, Deflate crudo
        t->plan_pos = (int64_t)(t->bits >> 3) + (int64_t)t->trozo;
    }
    if (!resultado) {
        int propia = 0;
        if (t->hilos > 1) {
            Tuberia *nadie = NULL;
            propia = atomic_compare_exchange_strong(&tuberia_activa, &nadie, t);
            if (!propia) t->hilos = 1, t->especular = 0;
        }
        if (propia) paralelo_gancho = repartir;
        if (t->hilos > 1) {
#ifdef __APPLE__
            dispatch_apply_f((size_t)t->hilos, DISPATCH_APPLY_AUTO, t, trabajar);
#else
            trabajar(t, 0);
#endif
        } else
            trabajar(t, 0);
        if (propia) {
            paralelo_gancho = NULL;
            atomic_store(&tuberia_activa, NULL);
        }
        resultado = t->error ? -1 : t->corte;
        if (!resultado && t->es_zlib) {
            // La suma de comprobación del flujo entero va detrás del último bloque.
            int64_t pos_adler = (int64_t)((t->bits + 7) >> 3);
            uint8_t sum[4];
            if (pos_adler + 4 > cfg->len || pread(cfg->fd, sum, 4, cfg->pos + pos_adler) != 4 ||
                t->adler != (((uint32_t)sum[0] << 24) | ((uint32_t)sum[1] << 16) | ((uint32_t)sum[2] << 8) | sum[3]))
                resultado = -1;
        }
    }
    for (int i = 0; i < t->nran; i++) {
        Ranura *r = t->ran + i;
        free(r->ent);
        free(r->z);
        free(r->base16);
        free(r->base8);
        free(r->tabla);
    }
    free(t->zs);
    free(t->vent);
    pthread_mutex_destroy(&t->m);
    pthread_cond_destroy(&t->c);
    free(t);
    return resultado;
}
