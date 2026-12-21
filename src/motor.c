// Ruta vectorial: intérprete de contenido propio para páginas con una cantidad desmesurada de geometría
// o con detalle por debajo del píxel, que es donde los rasterizadores generales se hunden o engordan la tinta.
//
// El contenido pasa por cuatro etapas, por lotes y sin tener nunca el stream entero en memoria:
//
//   1. inflar.c lo descomprime en tramos, en paralelo.
//   2. Cada tramo se traduce, también en paralelo, a un código compacto: operadores de un byte y operandos en
//      doble precisión. Un tramo empieza donde acaba un operador (se busca un punto así en el siguiente y se
//      comprueba que el anterior termina limpio ahí; si no, se repite todo de uno en uno).
//   3. Un único intérprete recorre el código en orden con el estado gráfico real (matriz, colores, grosor,
//      guiones, fuente...) y convierte cada operación de pintura en primitivas ya en píxeles.
//   4. Las primitivas se reparten en franjas horizontales del lienzo y cada franja se rasteriza en un hilo,
//      respetando el orden de pintura.
//
// Qué se hace con lo que no cabe en un píxel:
//   - Un trazo más fino que medio píxel deposita su área (ancho x longitud) en los píxeles que cruza.
//   - Un contorno relleno de tres o cuatro vértices mucho más fino que un píxel (una aguja) deposita su área a
//     lo largo de su eje. Varios contornos así en un mismo camino se combinan como coberturas independientes
//     (1 - producto de transparencias), que es lo que se espera de muchas figuras finísimas que se cruzan.
//   - Un trazo discontinuo cuyo periodo no llega a 1/16 de píxel se pinta continuo con la opacidad media de
//     su patrón. Si es ancho, sin suavizar los bordes, para que dos franjas contiguas no dejen costura.
//   - El texto de menos de un píxel de cuerpo deposita la tinta de cada glifo (el área de su contorno real)
//     en la caja que ocupa. El más grande se rellena con los contornos de la fuente.
//
// Solo admite pintura opaca o con alfa constante en modo normal. Cualquier otra cosa (modos de mezcla,
// máscaras, recortes no triviales, fuentes compuestas, imágenes en línea...) hace que la página entera se
// devuelva a MuPDF: el resultado de aquí nunca es una aproximación de algo que no se entiende.
#include "quijote.h"
#include "contenido.h"
#include "inflar.h"
#include "raster.h"
#include <pthread.h>

// --------------------------------------------------------------------------------- código intermedio

enum {
    C_GUARDAR, C_RESTAURAR, C_MATRIZ, C_ANCHO, C_REMATE, C_UNION, C_INGLETE, C_GUIONES, C_RELLENO, C_TRAZO, C_MOVER,
    C_LINEA, C_CURVA, C_CURVA_V, C_CURVA_Y, C_CERRAR, C_RECT, C_PINTAR, C_RECORTE, C_TEXTO_INI, C_TEXTO_FIN, C_FUENTE,
    C_TD, C_TD_INTERLINEA, C_TM, C_T_SALTO, C_TC, C_TW, C_TZ, C_TL, C_TS, C_TR, C_CADENA, C_AJUSTE, C_ESTADO_EXT,
    C_SOMBRA, C_OBJETO, C_PATRON, C_PUNTO
};
// Operandos numéricos de cada instrucción (C_GUIONES lleva además su lista).
static const uint8_t NARGS[] = {0, 0, 6, 1, 1, 1, 1, 2, 3, 3, 2, 2, 6, 4, 4, 0, 4, 1, 1, 0, 0, 2, 2, 2, 6, 0, 1, 1, 1, 1, 1, 1, 2, 1, 1, 1, 1, 1, 2};
// C_PINTAR: bit 0 rellena, bit 1 traza, bit 2 par-impar, bit 3 cierra antes.
enum { P_RELLENA = 1, P_TRAZA = 2, P_PAR_IMPAR = 4, P_CIERRA = 8 };

typedef struct {
    VEC(uint8_t) ops;
    VEC(double) args;
    const uint8_t *texto;  // las cadenas se guardan como posición y longitud dentro del texto del tramo
    size_t n;
    size_t consumido;      // bytes hasta el final del último operador completo
    const char *motivo;    // no NULL: hay algo que esta ruta no admite
    int limpio;            // terminó sin operandos sueltos ni nada a medias
} Codigo;

// Recursos con nombre que usa el contenido, compartidos por los traductores de todos los tramos.
enum { R_FUENTE, R_ESTADO, R_SOMBRA, R_OBJETO, R_PATRON };
static const char *const DIC_RECURSO[] = {"Font", "ExtGState", "Shading", "XObject", "Pattern"};
typedef struct {
    int clase;
    char nombre[64];
    Obj *obj;
} Recurso;

typedef struct Motor Motor;
static int recurso(Motor *m, int clase, const Token *nombre);

static inline void emitir(Codigo *c, int op, const double *v) {
    vec_push(c->ops, (uint8_t)op);
    int n = NARGS[op];
    vec_hueco(c->args, (size_t)n);
    for (int i = 0; i < n; i++) c->args.v[c->args.n++] = v[i];
}

// Traduce un tramo de contenido a código. Se detiene, sin error, al final del último operador completo. Si el
// texto no está `entero` (puede seguir en el lote siguiente), un operador pegado al final no cuenta como
// completo: de `Tj` puede haber llegado solo la `T`, y de `f*` solo la `f`.
static void traducir(Motor *m, Codigo *c, const uint8_t *texto, size_t n, int entero) {
    c->ops.n = c->args.n = 0;
    c->texto = texto;
    c->n = n;
    c->consumido = 0;
    c->motivo = NULL;
    c->limpio = 1;
    Cursor cur = {texto, texto + n};
    double v[8];
    int nv = 0, en_lista = 0, nl = 0, modo_rell = 0;  // modo_rell: el espacio de color de relleno es /Pattern
    double lista[64];
    Token t, nombre = {0}, cadena = {0};
    VEC(Token) piezas = {0};  // elementos de una lista para TJ
#define NO(msg) \
    do { \
        c->motivo = msg; \
        goto fin; \
    } while (0)
    for (;;) {
        TokClase k = token(&cur, &t);
        if (k == TK_NUM) {
            if (en_lista) {
                if (nl < 64) lista[nl++] = t.num;
                vec_push(piezas, t);
            } else if (nv < 8)
                v[nv++] = t.num;
            else
                NO("demasiados operandos");
            continue;
        }
        if (k == TK_OP) {
            if (!entero && cur.p == cur.fin) {
                c->limpio = 0;
                break;
            }
            if (en_lista) NO("operador dentro de una lista");
            const uint8_t *o = t.txt;
            int op = -1, l = (int)t.n;
#define ES(s) (l == (int)sizeof(s) - 1 && !memcmp(o, s, sizeof(s) - 1))
#define PIDE(k) \
    if (nv != (k)) NO("número de operandos")
            // Primero los que aparecen por millones.
            if (ES("re")) {
                PIDE(4);
                op = C_RECT;
            } else if (ES("l")) {
                PIDE(2);
                op = C_LINEA;
            } else if (ES("m")) {
                PIDE(2);
                op = C_MOVER;
            } else if (ES("h")) {
                op = C_CERRAR;
            } else if (ES("rg") || ES("RG")) {
                PIDE(3);
                op = o[0] == 'r' ? C_RELLENO : C_TRAZO;
                if (o[0] == 'r') modo_rell = 0;
            } else if (ES("f") || ES("F") || ES("f*") || ES("S") || ES("s") || ES("B") || ES("B*") || ES("b") || ES("b*") || ES("n")) {
                int modo = 0;
                if (o[0] == 'f' || o[0] == 'F' || o[0] == 'B' || o[0] == 'b') modo |= P_RELLENA;
                if (o[0] == 'S' || o[0] == 's' || o[0] == 'B' || o[0] == 'b') modo |= P_TRAZA;
                if (l == 2) modo |= P_PAR_IMPAR;
                if (o[0] == 's' || o[0] == 'b') modo |= P_CIERRA;
                // Fundir «x y m x y l S» (trazo de longitud cero) en una sola instrucción C_PUNTO(x, y).
                if (modo == P_TRAZA && c->ops.n >= 2 && c->ops.v[c->ops.n - 2] == C_MOVER &&
                    c->ops.v[c->ops.n - 1] == C_LINEA && c->args.n >= 4 &&
                    c->args.v[c->args.n - 4] == c->args.v[c->args.n - 2] &&
                    c->args.v[c->args.n - 3] == c->args.v[c->args.n - 1]) {
                    c->ops.n--;
                    c->ops.v[c->ops.n - 1] = C_PUNTO;
                    c->args.n -= 2;
                } else {
                    v[0] = modo;
                    op = C_PINTAR;
                }
            } else if (ES("BT")) {
                op = C_TEXTO_INI;
            } else if (ES("ET")) {
                op = C_TEXTO_FIN;
            } else if (ES("Tf")) {
                PIDE(1);
                v[1] = v[0];
                v[0] = recurso(m, R_FUENTE, &nombre);
                if (v[0] < 0) NO("fuente desconocida");
                op = C_FUENTE;
            } else if (ES("Td") || ES("TD")) {
                PIDE(2);
                op = o[1] == 'd' ? C_TD : C_TD_INTERLINEA;
            } else if (ES("Tj") || ES("'")) {
                if (cadena.clase != TK_CADENA && cadena.clase != TK_HEX) NO("falta la cadena");
                if (o[0] == '\'') emitir(c, C_T_SALTO, v);
                v[0] = (double)(cadena.txt - texto);
                v[1] = cadena.n + (cadena.clase == TK_HEX ? 1e9 : 0);
                op = C_CADENA;
            } else if (ES("TJ")) {
                for (size_t i = 0; i < piezas.n; i++) {
                    Token *p = piezas.v + i;
                    if (p->clase == TK_NUM)
                        emitir(c, C_AJUSTE, &p->num);
                    else {
                        v[0] = (double)(p->txt - texto);
                        v[1] = p->n + (p->clase == TK_HEX ? 1e9 : 0);
                        emitir(c, C_CADENA, v);
                    }
                }
            } else if (ES("w")) {
                PIDE(1);
                op = C_ANCHO;
            } else if (ES("q")) {
                op = C_GUARDAR;
            } else if (ES("Q")) {
                op = C_RESTAURAR;
            } else if (ES("cm")) {
                PIDE(6);
                op = C_MATRIZ;
            } else if (ES("c")) {
                PIDE(6);
                op = C_CURVA;
            } else if (ES("v") || ES("y")) {
                PIDE(4);
                op = o[0] == 'v' ? C_CURVA_V : C_CURVA_Y;
            } else if (ES("d")) {
                if (nv != 1 || nl > 16) NO("patrón de guiones");
                vec_push(c->ops, (uint8_t)C_GUIONES);
                vec_push(c->args, (double)nl);
                vec_push(c->args, v[0]);
                for (int i = 0; i < nl; i++) vec_push(c->args, lista[i]);
            } else if (ES("J") || ES("j") || ES("M")) {
                PIDE(1);
                op = o[0] == 'J' ? C_REMATE : o[0] == 'j' ? C_UNION : C_INGLETE;
            } else if (ES("g") || ES("G")) {
                PIDE(1);
                v[1] = v[2] = v[0];
                op = o[0] == 'g' ? C_RELLENO : C_TRAZO;
                if (o[0] == 'g') modo_rell = 0;
            } else if (ES("cs") || ES("CS")) {
                int patron = nombre_es(&nombre, "Pattern");
                if (!patron && !nombre_es(&nombre, "DeviceRGB") && !nombre_es(&nombre, "DeviceGray")) NO("espacio de color");
                v[0] = v[1] = v[2] = 0;
                if (o[0] == 'c') {
                    modo_rell = patron;
                    if (!patron) emitir(c, C_RELLENO, v);
                } else {
                    if (patron) NO("trazo con patrón");
                    emitir(c, C_TRAZO, v);
                }
            } else if (ES("sc") || ES("scn") || ES("SC") || ES("SCN")) {
                int relleno = o[0] == 's';
                if (relleno && modo_rell) {
                    if (nv || nombre.clase != TK_NOMBRE) NO("patrón sin color propio");
                    v[0] = recurso(m, R_PATRON, &nombre);
                    if (v[0] < 0) NO("patrón desconocido");
                    op = C_PATRON;
                } else {
                    if (nv == 1) v[1] = v[2] = v[0];
                    else if (nv != 3) NO("color");
                    op = relleno ? C_RELLENO : C_TRAZO;
                }
            } else if (ES("gs")) {
                v[0] = recurso(m, R_ESTADO, &nombre);
                if (v[0] < 0) NO("ExtGState desconocido");
                op = C_ESTADO_EXT;
            } else if (ES("sh")) {
                v[0] = recurso(m, R_SOMBRA, &nombre);
                if (v[0] < 0) NO("sombreado desconocido");
                op = C_SOMBRA;
            } else if (ES("Do")) {
                v[0] = recurso(m, R_OBJETO, &nombre);
                if (v[0] < 0) NO("XObject desconocido");
                op = C_OBJETO;
            } else if (ES("W") || ES("W*")) {
                v[0] = l == 2;
                op = C_RECORTE;
            } else if (ES("Tm")) {
                PIDE(6);
                op = C_TM;
            } else if (ES("T*")) {
                op = C_T_SALTO;
            } else if (ES("Tc") || ES("Tw") || ES("Tz") || ES("TL") || ES("Ts") || ES("Tr")) {
                PIDE(1);
                op = o[1] == 'c' ? C_TC : o[1] == 'w' ? C_TW : o[1] == 'z' ? C_TZ : o[1] == 'L' ? C_TL : o[1] == 's' ? C_TS : C_TR;
            } else if (ES("BMC") || ES("BDC") || ES("EMC") || ES("MP") || ES("DP") || ES("BX") || ES("EX") || ES("i") || ES("ri")) {
                // Contenido marcado y sugerencias de dibujo: no cambian lo que se pinta.
            } else
                NO("operador no admitido");
#undef ES
#undef PIDE
            if (op >= 0) emitir(c, op, v);
            nv = nl = 0;
            piezas.n = 0;
            nombre.clase = cadena.clase = TK_FIN;
            c->consumido = (size_t)(cur.p - texto);
            continue;
        }
        if (k == TK_NOMBRE) {
            nombre = t;
        } else if (k == TK_CADENA || k == TK_HEX) {
            if (en_lista) vec_push(piezas, t);
            else cadena = t;
        } else if (k == TK_ABRE) {
            if (en_lista) NO("lista anidada");
            en_lista = 1;
            nl = 0;
            piezas.n = 0;
        } else if (k == TK_CIERRA) {
            en_lista = 0;
        } else if (k == TK_DIC) {
            // Propiedades de contenido marcado.
        } else {
            // Fin de los datos (TK_FIN) o algo cortado a medias (TK_ERROR): lo pendiente queda para después.
            c->limpio = k == TK_FIN && !nv && !en_lista && nombre.clase != TK_NOMBRE && cadena.clase == TK_FIN;
            break;
        }
    }
fin:
    free(piezas.v);
#undef NO
}

// --------------------------------------------------------------------------------- primitivas

enum { PR_CAJA, PR_FINO, PR_POLI, PR_BANDA, PR_TEXTURA };

typedef struct {
    uint32_t orden;
    uint16_t tipo, regla;
    int32_t fila0, fila1;  // filas del lienzo que puede tocar
    float rgb[3], alfa;
    uint32_t tam;          // bytes de datos que siguen
    uint32_t relleno;      // los datos son `double`: la cabecera mide un múltiplo de 8
} Cab;
_Static_assert(sizeof(Cab) % 8 == 0, "los datos de una primitiva deben quedar alineados a 8 bytes");

enum { ALTO_FRANJA = 8 };

// Primitivas de un lote: las que caben en una franja, en la lista de esa franja; las demás, en `largas`.
typedef struct {
    VEC(uint8_t) *franja;
    VEC(uint8_t) largas;
    int nfranjas;
    uint32_t orden;
    size_t bytes;  // lo acumulado desde el último rasterizado
} Primitivas;

// Con más primitivas pendientes que esto se rasteriza sin esperar al final del lote.
enum { PRIM_MAX = 12 << 20 };

// --------------------------------------------------------------------------------- estado gráfico

typedef struct {
    Mat ctm;
    double escala;  // mat_escala(ctm), cacheada al cambiar ctm
    float rell[3], traz[3], alfa_rell, alfa_traz;
    int patron;  // recurso del patrón de relleno, o -1
    double ancho, inglete, guiones[16], fase;
    int remate, union_, nguiones;
    int clip_rect_on;
    double clip_rect[4];  // [x0, y0, x1, y1] en píxeles si hay recorte rectangular activo
    // Texto (también lo guarda q, como en MuPDF).
    int fuente;
    const Fuente *fuente_ptr;
    double cuerpo, tc, tw, tz, tl, ts;
    int tr;
} Estado;

typedef struct {
    int ini;       // primer vértice
    uint8_t rect;  // viene de `re`; 2 si además está alineado con los píxeles y solo se guardan dos esquinas
    uint8_t cerrado;
} Sub;

typedef struct {
    Textura t;
    int x0, y0;
    int prestada;
} TexRef;

typedef struct {
    float x, y;
} Punto;

struct Motor {
    Doc *d;
    Puente *puente;
    const Pagina *pagina;
    const Geo *geo;
    Lienzo lienzo;
    int contar;  // pasada de tanteo: no se pinta, solo se mide lo pesada que es la página
    int en_forma;  // > 0: renderizando un Form XObject sobre fondo transparente
    Obj *recursos_forma;  // /Resources propios del Form XObject (si en_forma)
    // Recursos.
    Recurso *rec;
    int nrec, crec;
    // Intérprete.
    Estado e, pila[64];
    int npila;
    // Camino en curso, en píxeles. Se guarda en precisión simple y con los rectángulos alineados reducidos a
    // dos esquinas: un camino puede tener millones de contornos y hay que conservarlo hasta saber con qué
    // operador se pinta.
    VEC(float) pts;
    VEC(double) exactos;  // los mismos puntos en doble precisión, mientras el camino sea pequeño
    int con_exactos;
    VEC(Sub) subs;
    VEC(double) tmp;  // contorno que se está pintando, ya en doble precisión
    double px, py, ix, iy;  // punto actual e inicio del contorno, en espacio de usuario
    int abierto;
    Mat tm, tlm;
    int en_texto;
    Primitivas prim;
    int grupo;  // franjas por tarea en el rasterizado en curso
    // Páginas que caben en una sola pasada: no hay lienzo completo; cada grupo de franjas pinta en una tira
    // propia y la convierte directamente a la imagen final.
    int tiras;
    uint8_t *salida;
    const char *motivo;
    // Lo que hace pesada una página.
    double segmentos, finos, guiones_est, texturas;
    int recortes;
    // Recorte no rectangular en curso (máscara 4x4 por píxel + congelación de anillos).
    struct {
        int activo, vacio, npila_ini;
        int bx0, by0, bx1, by1;
        uint16_t *mask;
        float *acc;
        uint8_t *cov;
        int *rx0, *rx1;  // rango vivo [rx0[y], rx1[y]) por fila, en L1
        int pend;
        float pend_rgb[3];
    } rec_msk;
    // Curvas Bézier diferidas cuando el camino actual es solo `m` seguido de <= 16 `c` (permite detectar
    // círculos exactos en recortes sin aplanar 200 vértices por círculo).
    double curvas_pend[16][6];
    int ncurvas;
    // Lote de trazos de longitud cero con remate redondo (discos del mismo color/radio en máscara 4x4).
    struct {
        int activo;
        float rgb[3], r;
        double cr[4];
        VEC(Punto) v;
        uint16_t *mask;
        int bx0, by0, bx1, by1;
    } puntos;
    // Texturas a pantalla completa pedidas durante el lote (se liberan al acabarlo).
    VEC(TexRef) tex;
    // Última banda discontinua pendiente (para reconciliar fronteras contiguas redondeadas).
    struct {
        int activa;
        double ux, uy, vx, vy, unx, uny, r, r_pos, r_neg;
        float rgb[3], alfa;
    } banda;
    // Lectura en cadena: el código de cada parte del contenido (por ranura de la tubería) y, en la última
    // posición, el de la costura entre dos partes.
    Codigo *cod;
    int ncod;
    size_t sinc[FLUJO_RANURAS];  // punto limpio de cada parte: lo anterior es de la costura
    double t_parte[FLUJO_RANURAS];
    uint8_t *resto;  // contenido aún sin traducir de la parte anterior
    size_t nresto, cresto;
    uint8_t *cabeza;
    size_t ccabeza;
    int sin_partir;  // partes que hubo que traducir de corrido porque la apuesta de su frontera falló
    double t_traducir, t_interpretar, t_pintar;
};

static int recurso(Motor *m, int clase, const Token *nombre) {
    // Los traductores corren en paralelo; los recursos son pocos y se consultan con el mismo nombre millones de
    // veces, así que primero se mira sin cerrojo en lo ya registrado (la lista solo crece).
    if (nombre->clase != TK_NOMBRE) return -1;
    char nom[64];
    if (!nombre_copiar(nombre, nom, sizeof nom)) return -1;
    int n = __atomic_load_n(&m->nrec, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++)
        if (m->rec[i].clase == clase && !strcmp(m->rec[i].nombre, nom)) return i;
    static pthread_mutex_t cerrojo = PTHREAD_MUTEX_INITIALIZER;
    int res = -1;
    pthread_mutex_lock(&cerrojo);
    for (int i = 0; i < m->nrec; i++)
        if (m->rec[i].clase == clase && !strcmp(m->rec[i].nombre, nom)) res = i;
    if (res < 0 && m->nrec < m->crec) {
        Obj *o = dic_get(m->d, dic_get(m->d, m->en_forma ? m->recursos_forma : m->pagina->recursos, DIC_RECURSO[clase]), nom);
        if (o) {
            Recurso *r = m->rec + m->nrec;
            r->clase = clase;
            snprintf(r->nombre, sizeof r->nombre, "%s", nom);
            r->obj = o;
            res = m->nrec;
            __atomic_store_n(&m->nrec, m->nrec + 1, __ATOMIC_RELEASE);
        }
    }
    pthread_mutex_unlock(&cerrojo);
    return res;
}

static inline int alineada(Mat m) { return (m.b == 0 && m.c == 0) || (m.a == 0 && m.d == 0); }

// --------------------------------------------------------------------------------- emisión de primitivas

static void vaciar_banda(Motor *m);

static inline void *primitiva(Motor *m, int tipo, int regla, double y0, double y1, const float *rgb, float alfa, size_t tam) {
    if (tipo != PR_BANDA && m->banda.activa) vaciar_banda(m);
    Primitivas *p = &m->prim;
    int h = m->lienzo.h;
    int f0 = (int)floor(y0), f1 = (int)ceil(y1);
    if (f1 <= f0) f1 = f0 + 1;
    if (f0 < 0) f0 = 0;
    if (f1 > h) f1 = h;
    if (f0 >= f1) return NULL;
    int b0 = f0 / ALTO_FRANJA, b1 = (f1 - 1) / ALTO_FRANJA;
    VEC(uint8_t) *l = b0 == b1 ? (void *)(p->franja + b0) : (void *)&p->largas;
    size_t total = sizeof(Cab) + ((tam + 7) & ~(size_t)7);
    vec_hueco(*l, total);
    Cab *c = (Cab *)(l->v + l->n);
    l->n += total;
    p->bytes += total;
    c->orden = p->orden++;
    c->tipo = (uint16_t)tipo;
    c->regla = (uint16_t)regla;
    c->fila0 = f0;
    c->fila1 = f1;
    memcpy(c->rgb, rgb, sizeof c->rgb);
    c->alfa = alfa;
    c->tam = (uint32_t)(total - sizeof(Cab));
    return c + 1;
}

static inline void emitir_caja(Motor *m, double x0, double y0, double x1, double y1, const float *rgb, float alfa) {
    if (x0 > x1) { double t = x0; x0 = x1; x1 = t; }
    if (y0 > y1) { double t = y0; y0 = y1; y1 = t; }
    if (m->e.clip_rect_on) {
        x0 = fmax(x0, m->e.clip_rect[0]); y0 = fmax(y0, m->e.clip_rect[1]);
        x1 = fmin(x1, m->e.clip_rect[2]); y1 = fmin(y1, m->e.clip_rect[3]);
    }
    if (x1 <= x0 || y1 <= y0 || x1 <= 0 || x0 >= m->lienzo.w || !(alfa > 0)) return;
    double *d = primitiva(m, PR_CAJA, 0, y0, y1, rgb, alfa, 4 * sizeof(double));
    if (!d) return;
    d[0] = x0;
    d[1] = y0;
    d[2] = x1;
    d[3] = y1;
}

static inline void emitir_fino(Motor *m, double x0, double y0, double x1, double y1, double w0, double w1, double largo,
                               const float *rgb, float alfa) {
    if (!(alfa > 0)) return;
    double r = fmax(w0, w1);
    double *d = primitiva(m, PR_FINO, 0, fmin(y0, y1) - r, fmax(y0, y1) + r, rgb, alfa, 7 * sizeof(double));
    if (!d) return;
    d[0] = x0;
    d[1] = y0;
    d[2] = x1;
    d[3] = y1;
    d[4] = w0;
    d[5] = w1;
    d[6] = largo;
}

static void emitir_poli(Motor *m, const double *pts, const int *ini, int ncont, int regla, const float *rgb, float alfa) {
    int total = ini[ncont] - ini[0];
    if (total < 3 || !(alfa > 0)) return;
    double y0 = INFINITY, y1 = -INFINITY, x0 = INFINITY, x1 = -INFINITY;
    const double *p = pts + 2 * ini[0];
    for (int i = 0; i < total; i++) {
        x0 = fmin(x0, p[2 * i]);
        x1 = fmax(x1, p[2 * i]);
        y0 = fmin(y0, p[2 * i + 1]);
        y1 = fmax(y1, p[2 * i + 1]);
    }
    if (!(x1 > 0 && x0 < m->lienzo.w) || !isfinite(x0 + x1 + y0 + y1)) return;
    size_t tam = sizeof(int) * (size_t)(ncont + 2) + sizeof(float) * 2 * (size_t)total;
    int *d = primitiva(m, PR_POLI, regla, y0, y1, rgb, alfa, tam);
    if (!d) return;
    d[0] = ncont;
    for (int c = 0; c <= ncont; c++) d[1 + c] = ini[c] - ini[0];
    float *f = (float *)(d + ncont + 2);
    for (int i = 0; i < 2 * total; i++) f[i] = (float)p[i];
}

static void emitir_banda(Motor *m, const double *q, const float *rgb, float alfa) {
    double y0 = fmin(fmin(q[1], q[3]), fmin(q[5], q[7])), y1 = fmax(fmax(q[1], q[3]), fmax(q[5], q[7]));
    double *d = primitiva(m, PR_BANDA, 0, y0, y1, rgb, alfa, 8 * sizeof(double));
    if (d) memcpy(d, q, 8 * sizeof(double));
}

static void vaciar_banda(Motor *m) {
    if (!m->banda.activa) return;
    m->banda.activa = 0;
    double px = m->banda.unx * m->banda.r_pos, py = m->banda.uny * m->banda.r_pos;
    double nx = m->banda.unx * m->banda.r_neg, ny = m->banda.uny * m->banda.r_neg;
    double q[8] = {m->banda.ux + px, m->banda.uy + py, m->banda.vx + px, m->banda.vy + py,
                   m->banda.vx - nx, m->banda.vy - ny, m->banda.ux - nx, m->banda.uy - ny};
    emitir_banda(m, q, m->banda.rgb, m->banda.alfa);
}

static void encolar_banda(Motor *m, double ux, double uy, double vx, double vy, double unx, double uny, double r,
                          const float *rgb, float alfa) {
    double r_pos = r, r_neg = r;
    if (m->banda.activa) {
        double dot = m->banda.unx * unx + m->banda.uny * uny;
        if (fabs(dot - 1.0) < 1e-10 || fabs(dot + 1.0) < 1e-10) {
            if (dot < 0) {
                double t = ux; ux = vx; vx = t;
                t = uy; uy = vy; vy = t;
                unx = -unx; uny = -uny;
            }
            double c_prev = m->banda.unx * m->banda.ux + m->banda.uny * m->banda.uy;
            double c_curr = unx * ux + uny * uy;
            double tol = 0.0005 * (m->banda.r + r);
            if (c_curr > c_prev) {
                double err = (c_curr - r_neg) - (c_prev + m->banda.r_pos);
                if (fabs(err) < tol) {
                    m->banda.r_pos += 0.5 * err;
                    r_neg -= 0.5 * err;
                }
            } else if (c_curr < c_prev) {
                double err = (c_prev - m->banda.r_neg) - (c_curr + r_pos);
                if (fabs(err) < tol) {
                    m->banda.r_neg -= 0.5 * err;
                    r_pos += 0.5 * err;
                }
            }
        }
        vaciar_banda(m);
    }
    m->banda.activa = 1;
    m->banda.ux = ux; m->banda.uy = uy;
    m->banda.vx = vx; m->banda.vy = vy;
    m->banda.unx = unx; m->banda.uny = uny;
    m->banda.r = r; m->banda.r_pos = r_pos; m->banda.r_neg = r_neg;
    memcpy(m->banda.rgb, rgb, sizeof m->banda.rgb);
    m->banda.alfa = alfa;
}

// --------------------------------------------------------------------------------- rasterización por franjas

static inline void pintar(Motor *m, Lienzo *l, int f0, int f1, const Cab *c) {
    const void *datos = c + 1;
    if (c->fila0 > f0) f0 = c->fila0;
    if (c->fila1 < f1) f1 = c->fila1;
    if (f0 >= f1) return;
    switch (c->tipo) {
    case PR_CAJA: {
        const double *d = datos;
        pintar_caja(l, f0, f1, d[0], d[1], d[2], d[3], c->rgb, c->alfa);
        break;
    }
    case PR_POLI: {
        const int *d = datos;
        pintar_poligonos(l, f0, f1, (const float *)(d + d[0] + 2), d + 1, d[0], c->regla, c->rgb, c->alfa);
        break;
    }
    case PR_BANDA: pintar_banda(l, f0, f1, datos, c->rgb, c->alfa); break;
    case PR_TEXTURA: {
        size_t idx;
        memcpy(&idx, datos, sizeof idx);
        const TexRef *tr = m->tex.v + idx;
        pintar_textura_en(l, f0, f1, tr->t.px, tr->t.w, tr->t.h, tr->t.n, tr->x0, tr->y0, c->alfa);
        break;
    }
    }
}

// Rasteriza un grupo de franjas contiguas: mezcla por orden de pintura sus listas y la de primitivas largas.
// Las rachas de segmentos finos del mismo color se acumulan en un plano aparte y se revelan juntas.
enum { MAX_GRUPO = 16 };
static void tarea_grupo(void *datos, size_t g) {
    Motor *m = datos;
    Primitivas *p = &m->prim;
    int b0 = (int)g * m->grupo, b1 = MIN(p->nfranjas, b0 + m->grupo), k = b1 - b0;
    int f0 = b0 * ALTO_FRANJA, f1 = MIN(m->lienzo.h, b1 * ALTO_FRANJA), w = m->lienzo.w;
    const uint8_t *cur[MAX_GRUPO + 1], *fin[MAX_GRUPO + 1];
    for (int i = 0; i < k; i++) {
        cur[i] = p->franja[b0 + i].v;
        fin[i] = cur[i] + p->franja[b0 + i].n;
    }
    cur[k] = p->largas.v;
    fin[k] = cur[k] + p->largas.n;
    Lienzo lienzo = m->lienzo;
    if (m->tiras) {
        // Sin lienzo completo: esta tira se pinta en una memoria propia y pasa directa a la imagen final.
        lienzo.base = f0;
        lienzo.px = xmalloc(sizeof(float) * 3 * (size_t)w * (size_t)(f1 - f0));
        for (size_t i = 0; i < 3 * (size_t)w * (size_t)(f1 - f0); i++) lienzo.px[i] = 1;
    }
    float *plano = NULL;
    int racha = 0, caja[4] = {0, 0, 0, 0};
    float color[3] = {0, 0, 0};
    for (;;) {
        int mejor = -1;
        uint32_t orden = UINT32_MAX;
        for (int i = 0; i <= k; i++)
            if (cur[i] < fin[i] && ((const Cab *)cur[i])->orden <= orden) {
                orden = ((const Cab *)cur[i])->orden;
                mejor = i;
            }
        if (mejor < 0) break;
        const Cab *c = (const Cab *)cur[mejor];
        cur[mejor] += sizeof(Cab) + c->tam;
        if (!(c->fila0 < f1 && c->fila1 > f0)) continue;
        if (c->tipo == PR_FINO) {
            if (racha && memcmp(color, c->rgb, sizeof color)) {
                revelar_fino(&lienzo, plano, f0, caja, color);
                racha = 0;
            }
            if (!racha) {
                if (!plano) plano = xcalloc((size_t)w * (size_t)(f1 - f0), sizeof(float));
                memcpy(color, c->rgb, sizeof color);
                caja[0] = w;
                caja[1] = -1;
                caja[2] = f1;
                caja[3] = f0 - 1;
                racha = 1;
            }
            const double *d = (const double *)(c + 1);
            acumular_fino(plano, w, f0, MAX(f0, c->fila0), MIN(f1, c->fila1), d[0], d[1], d[2], d[3], d[4], d[5], d[6], c->alfa, caja);
            continue;
        }
        if (racha) {
            revelar_fino(&lienzo, plano, f0, caja, color);
            racha = 0;
        }
        pintar(m, &lienzo, f0, f1, c);
    }
    if (racha) revelar_fino(&lienzo, plano, f0, caja, color);
    free(plano);
    if (m->tiras) {
        uint8_t *q = m->salida + (size_t)f0 * (size_t)w * 3;
        a_bytes(lienzo.px, q, 3 * (size_t)w * (size_t)(f1 - f0));
        free(lienzo.px);
    }
}

static void rasterizar(Motor *m) {
    vaciar_banda(m);
    Primitivas *p = &m->prim;
    double t0 = reloj();
    if (p->orden || m->tiras) {
        // Si casi todo son primitivas largas (cruzan muchas franjas), conviene agrupar franjas: cada tarea
        // recorre la lista larga una sola vez. Si son cortas, franjas sueltas para repartir mejor.
        size_t cortas = p->bytes - p->largas.n;
        int tareas = 2 * nucleos();
        m->grupo = p->largas.n > cortas ? MAX(1, MIN(MAX_GRUPO, p->nfranjas / tareas)) : 1;
        paralelo((size_t)(p->nfranjas + m->grupo - 1) / (size_t)m->grupo, m, tarea_grupo);
    }
    for (int b = 0; b < p->nfranjas; b++) {
        // El contenido suele ir por zonas: una lista que ha crecido mucho no se queda con esa memoria.
        if (p->franja[b].cap > (1 << 18)) {
            free(p->franja[b].v);
            p->franja[b].v = NULL;
            p->franja[b].cap = 0;
        }
        p->franja[b].n = 0;
    }
    p->largas.n = 0;
    p->orden = 0;
    p->bytes = 0;
    for (size_t i = 0; i < m->tex.n; i++)
        if (!m->tex.v[i].prestada) free(m->tex.v[i].t.px);
    m->tex.n = 0;
    m->t_pintar += reloj() - t0;
}

// --------------------------------------------------------------------------------- pintura de caminos

// Vértices del contorno i en doble precisión (los rectángulos compactos, con sus cuatro esquinas).
static const double *contorno(Motor *m, int i, int *n) {
    const Sub *s = m->subs.v + i;
    const float *p = m->pts.v + 2 * (size_t)s->ini;
    const double *e = m->con_exactos ? m->exactos.v + 2 * (size_t)s->ini : NULL;
    int k = s[1].ini - s->ini;
    m->tmp.n = 0;
    vec_hueco(m->tmp, 2 * (size_t)k + 8);
    double *d = m->tmp.v;
    if (s->rect == 2) {
        double x0 = e ? e[0] : p[0], y0 = e ? e[1] : p[1], x1 = e ? e[2] : p[2], y1 = e ? e[3] : p[3];
        d[0] = x0, d[1] = y0, d[2] = x1, d[3] = y0, d[4] = x1, d[5] = y1, d[6] = x0, d[7] = y1;
        *n = 4;
    } else {
        for (int j = 0; j < 2 * k; j++) d[j] = e ? e[j] : p[j];
        *n = k;
    }
    return d;
}

enum { MAX_CAMINO = 1 << 26, MAX_EXACTOS = 8192, ALTO_BIN_AGUJA = 32 };
static const double FINO_RELLENO = 0.25;  // grosor medio (2 x área / perímetro) bajo el cual un contorno es «fino»
static const double FINO_TRAZO = 0.5;     // ancho de trazo bajo el cual se deposita el área en vez de trazar el contorno
static const double GUION_MIN = 1.0 / 16; // periodo de guiones, en píxeles, bajo el cual se usa su tono medio

typedef struct {
    double ax, ay, bx, by, w0, w1, largo;
    int f0, f1;
} Aguja;

typedef VEC(Aguja) AgujaVec;

typedef struct {
    const Motor *m;
    int ns, nt, h, nbandas;
    Aguja *out;
    uint32_t *cuentas;  // nt x nbandas
    int signos[64];
    int ok[64];
    uint32_t nfinos[64];
} ExtAgujas;

static void tarea_ext_agujas(void *datos, size_t tid) {
    ExtAgujas *ea = datos;
    const Motor *m = ea->m;
    int i0 = (int)((int64_t)ea->ns * (int64_t)tid / ea->nt);
    int i1 = (int)((int64_t)ea->ns * (int64_t)(tid + 1) / ea->nt);
    const Sub *subs = m->subs.v;
    const float *pts = m->pts.v;
    const double *exactos = m->con_exactos ? m->exactos.v : NULL;
    Aguja *out = ea->out;
    uint32_t *cnt = ea->cuentas + tid * (size_t)ea->nbandas;
    int h = ea->h, signo = 0, ok = 1;
    uint32_t nf = 0;
    for (int i = i0; i < i1; i++) {
        out[i].f0 = 0;
        out[i].f1 = 0;
        if (subs[i].rect == 2) { ok = 0; break; }
        int ini = subs[i].ini, n = subs[i + 1].ini - ini;
        if (n < 3) continue;
        if (n != 3 && n != 4) { ok = 0; break; }
        double p[8];
        if (exactos)
            for (int j = 0; j < 2 * n; j++) p[j] = exactos[2 * ini + j];
        else
            for (int j = 0; j < 2 * n; j++) p[j] = pts[2 * ini + j];
        double area = 0, per = 0, minimo = INFINITY;
        int corto = 0;
        for (int k = 0; k < n; k++) {
            int nxt = k + 1 < n ? k + 1 : 0;
            double dx = p[2 * nxt] - p[2 * k], dy = p[2 * nxt + 1] - p[2 * k + 1];
            area += p[2 * k] * p[2 * nxt + 1] - p[2 * nxt] * p[2 * k + 1];
            double l = sqrt(dx * dx + dy * dy);
            per += l;
            if (l < minimo) { minimo = l; corto = k; }
        }
        int sg = area > 0 ? 1 : area < 0 ? -1 : 0;
        if (sg && signo && sg != signo) { ok = 0; break; }
        if (sg) signo = sg;
        double aabs = fabs(area) * 0.5;
        if (!(per > 0 && 2.0 * aabs / per < FINO_RELLENO)) { ok = 0; break; }
        nf++;
        const double *u = p + 2 * corto, *v = p + 2 * ((corto + 1) % n);
        double ax = (u[0] + v[0]) * 0.5, ay = (u[1] + v[1]) * 0.5, bx, by;
        if (n == 3) {
            const double *w = p + 2 * ((corto + 2) % 3);
            bx = w[0];
            by = w[1];
        } else {
            const double *w = p + 2 * ((corto + 2) % 4), *z = p + 2 * ((corto + 3) % 4);
            bx = (w[0] + z[0]) * 0.5;
            by = (w[1] + z[1]) * 0.5;
        }
        double dx = bx - ax, dy = by - ay, largo = sqrt(dx * dx + dy * dy);
        if (!(largo > 0)) continue;
        double w0 = n == 3 ? 2.0 * aabs / largo : aabs / largo;
        double w1 = n == 3 ? 0.0 : w0;
        double r = fmax(w0, w1);
        int f0 = (int)floor(fmin(ay, by) - r), f1 = (int)ceil(fmax(ay, by) + r);
        if (f1 <= f0) f1 = f0 + 1;
        if (f0 < 0) f0 = 0;
        if (f1 > h) f1 = h;
        if (f0 >= f1) continue;
        out[i] = (Aguja){ax, ay, bx, by, w0, w1, largo, f0, f1};
        int b0 = f0 / ALTO_BIN_AGUJA, b1 = (f1 - 1) / ALTO_BIN_AGUJA;
        for (int b = b0; b <= b1; b++) cnt[b]++;
    }
    ea->signos[tid] = signo;
    ea->ok[tid] = ok;
    ea->nfinos[tid] = nf;
}

typedef struct {
    const Aguja *v;
    int ns, nt, nbandas;
    uint32_t *offs;
    uint32_t *idx;
} BinAgujas;

static void tarea_bin_agujas(void *datos, size_t tid) {
    BinAgujas *ba = datos;
    int i0 = (int)((int64_t)ba->ns * (int64_t)tid / ba->nt);
    int i1 = (int)((int64_t)ba->ns * (int64_t)(tid + 1) / ba->nt);
    uint32_t *off = ba->offs + tid * (size_t)ba->nbandas;
    const Aguja *v = ba->v;
    uint32_t *idx = ba->idx;
    for (int i = i0; i < i1; i++) {
        if (v[i].f0 >= v[i].f1) continue;
        int b0 = v[i].f0 / ALTO_BIN_AGUJA, b1 = (v[i].f1 - 1) / ALTO_BIN_AGUJA;
        for (int b = b0; b <= b1; b++) idx[off[b]++] = (uint32_t)i;
    }
}

typedef struct {
    Lienzo *l;
    const Aguja *v;
    const uint32_t *ini;
    const uint32_t *idx;
    float rgb[3], alfa;
} RastAgujas;

static void tarea_rast_agujas(void *datos, size_t b) {
    RastAgujas *ra = datos;
    uint32_t j0 = ra->ini[b], j1 = ra->ini[b + 1];
    if (j0 == j1) return;
    int f0 = (int)b * ALTO_BIN_AGUJA, f1 = MIN(ra->l->h, f0 + ALTO_BIN_AGUJA), w = ra->l->w;
    if (f0 >= f1) return;
    float *plano = xcalloc((size_t)w * (size_t)(f1 - f0), sizeof(float));
    int caja[4] = {w, -1, f1, f0 - 1};
    for (uint32_t j = j0; j < j1; j++) {
        const Aguja *a = ra->v + ra->idx[j];
        int y0 = MAX(f0, a->f0), y1 = MIN(f1, a->f1);
        if (y0 < y1)
            acumular_fino(plano, w, f0, y0, y1, a->ax, a->ay, a->bx, a->by, a->w0, a->w1, a->largo, ra->alfa, caja);
    }
    revelar_fino(ra->l, plano, f0, caja, ra->rgb);
    free(plano);
}

// Descompone un contorno largo unido por puentes de ida y vuelta (aristas A->B canceladas por B->A bajo
// la regla de vueltas no nula) en sus lazos elementales de 3 o 4 vértices, si todos son agujas finas del
// mismo sentido de giro. Devuelve 1 si el contorno entero quedó descompuesto sin resto.
static int descomponer_puentes_sub(const float *pts, const double *exactos, int ini, int n, int h,
                                   AgujaVec *out, uint32_t *cnt, int *signo, uint32_t *nfinos) {
    if (n < 6) return 0;
    VEC(double) st = {0};
    int ok = 1;
    // Recorrer los n vértices más el cierre al primero.
    for (int step = 0; step <= n && ok; step++) {
        int idx = ini + (step < n ? step : 0);
        double vx = exactos ? exactos[2 * idx] : pts[2 * idx];
        double vy = exactos ? exactos[2 * idx + 1] : pts[2 * idx + 1];
        size_t top = st.n / 2;
        // Ignorar vértice repetido consecutivo.
        if (top >= 1 && fabs(vx - st.v[2 * (top - 1)]) < 1e-4 && fabs(vy - st.v[2 * (top - 1) + 1]) < 1e-4)
            continue;
        // Cancelar espuela / puente de ida y vuelta (A -> B -> A).
        if (top >= 2 && fabs(vx - st.v[2 * (top - 2)]) < 1e-4 && fabs(vy - st.v[2 * (top - 2) + 1]) < 1e-4) {
            st.n -= 2;
            continue;
        }
        // ¿Cierra un triángulo o cuadrilátero elemental con st[top - 3] o st[top - 4]?
        int m = 0;
        if (top >= 3 && fabs(vx - st.v[2 * (top - 3)]) < 1e-4 && fabs(vy - st.v[2 * (top - 3) + 1]) < 1e-4)
            m = 3;
        else if (top >= 4 && fabs(vx - st.v[2 * (top - 4)]) < 1e-4 && fabs(vy - st.v[2 * (top - 4) + 1]) < 1e-4)
            m = 4;
        if (m) {
            const double *p = st.v + 2 * (top - (size_t)m);
            double area = 0, per = 0, minimo = INFINITY;
            int corto = 0;
            for (int k = 0; k < m; k++) {
                int nxt = k + 1 < m ? k + 1 : 0;
                double dx = p[2 * nxt] - p[2 * k], dy = p[2 * nxt + 1] - p[2 * k + 1];
                area += p[2 * k] * p[2 * nxt + 1] - p[2 * nxt] * p[2 * k + 1];
                double l = sqrt(dx * dx + dy * dy);
                per += l;
                if (l < minimo) { minimo = l; corto = k; }
            }
            int sg = area > 0 ? 1 : area < 0 ? -1 : 0;
            if (sg && *signo && sg != *signo) { ok = 0; break; }
            if (sg) *signo = sg;
            double aabs = fabs(area) * 0.5;
            if (!(per > 0 && 2.0 * aabs / per < FINO_RELLENO)) { ok = 0; break; }
            (*nfinos)++;
            const double *u = p + 2 * corto, *v = p + 2 * ((corto + 1) % m);
            double ax = (u[0] + v[0]) * 0.5, ay = (u[1] + v[1]) * 0.5, bx, by;
            if (m == 3) {
                const double *w = p + 2 * ((corto + 2) % 3);
                bx = w[0]; by = w[1];
            } else {
                const double *w = p + 2 * ((corto + 2) % 4), *z = p + 2 * ((corto + 3) % 4);
                bx = (w[0] + z[0]) * 0.5; by = (w[1] + z[1]) * 0.5;
            }
            double dx = bx - ax, dy = by - ay, largo = sqrt(dx * dx + dy * dy);
            if (largo > 0) {
                double w0 = m == 3 ? 2.0 * aabs / largo : aabs / largo;
                double w1 = m == 3 ? 0.0 : w0;
                double r = fmax(w0, w1);
                int f0 = (int)floor(fmin(ay, by) - r), f1 = (int)ceil(fmax(ay, by) + r);
                if (f1 <= f0) f1 = f0 + 1;
                if (f0 < 0) f0 = 0;
                if (f1 > h) f1 = h;
                if (f0 < f1) {
                    Aguja ag = {ax, ay, bx, by, w0, w1, largo, f0, f1};
                    vec_push(*out, ag);
                    int b0 = f0 / ALTO_BIN_AGUJA, b1 = (f1 - 1) / ALTO_BIN_AGUJA;
                    for (int b = b0; b <= b1; b++) cnt[b]++;
                }
            }
            // Dejar el vértice de cierre en la cima para cancelar el puente de vuelta.
            st.n = 2 * (top - (size_t)m + 1);
            continue;
        }
        vec_hueco(st, 2);
        st.v[st.n++] = vx;
        st.v[st.n++] = vy;
    }
    int limpio = ok && st.n <= 2;
    free(st.v);
    return limpio;
}

typedef struct {
    const Motor *m;
    int ns, nt, h, nbandas;
    AgujaVec outs[64];
    uint32_t *cuentas;
    int signos[64], ok[64];
    uint32_t nfinos[64];
} ExtPuentes;

static void tarea_ext_puentes(void *datos, size_t tid) {
    ExtPuentes *ep = datos;
    const Motor *m = ep->m;
    int i0 = (int)((int64_t)ep->ns * (int64_t)tid / ep->nt);
    int i1 = (int)((int64_t)ep->ns * (int64_t)(tid + 1) / ep->nt);
    const Sub *subs = m->subs.v;
    const float *pts = m->pts.v;
    const double *exactos = m->con_exactos ? m->exactos.v : NULL;
    uint32_t *cnt = ep->cuentas + tid * (size_t)ep->nbandas;
    int sg = 0, ok = 1;
    uint32_t nf = 0;
    for (int i = i0; i < i1 && ok; i++) {
        if (subs[i].rect == 2) { ok = 0; break; }
        int ini = subs[i].ini, n = subs[i + 1].ini - ini;
        if (n < 3) continue;
        if (!descomponer_puentes_sub(pts, exactos, ini, n, ep->h, ep->outs + tid, cnt, &sg, &nf)) ok = 0;
    }
    ep->signos[tid] = sg;
    ep->ok[tid] = ok;
    ep->nfinos[tid] = nf;
}

static void puntos_revelar(Motor *m);

typedef struct {
    Lienzo *l;
    const Sub *subs;
    const float *pts;
    int ns, nbandas;
    double r;  // > 0: marcos (trazo fino); 0: relleno
    float rgb[3], alfa;
} CajasPar;

static void tarea_cajas_par(void *datos, size_t k) {
    CajasPar *cp = datos;
    int h = cp->l->h, w = cp->l->w;
    int f0 = (int)((int64_t)h * (int64_t)k / cp->nbandas);
    int f1 = (int)((int64_t)h * (int64_t)(k + 1) / cp->nbandas);
    if (f0 >= f1) return;
    const Sub *subs = cp->subs;
    const float *pts = cp->pts;
    double r = cp->r;
    float alfa = cp->alfa;
    const float *rgb = cp->rgb;
    int ns = cp->ns;
    float rf = (float)r, f0f = (float)f0, f1f = (float)f1, wf = (float)w;
    if (r > 0) {
        for (int i = 0; i < ns; i++) {
            const float *p = pts + 2 * (size_t)subs[i].ini;
            float ax = p[0], ay = p[1], bx = p[2], by = p[3];
            float y0 = ay < by ? ay : by, y1 = ay > by ? ay : by;
            if (y1 + rf <= f0f || y0 - rf >= f1f) continue;
            float x0 = ax < bx ? ax : bx, x1 = ax > bx ? ax : bx;
            if (x1 + rf <= 0.0f || x0 - rf >= wf) continue;
            if ((double)x1 - x0 <= 2.0 * r || (double)y1 - y0 <= 2.0 * r) {
                pintar_caja(cp->l, f0, f1, x0 - r, y0 - r, x1 + r, y1 + r, rgb, alfa);
            } else {
                pintar_caja(cp->l, f0, f1, x0 - r, y0 - r, x1 + r, y0 + r, rgb, alfa);
                pintar_caja(cp->l, f0, f1, x0 - r, y1 - r, x1 + r, y1 + r, rgb, alfa);
                pintar_caja(cp->l, f0, f1, x0 - r, y0 + r, x0 + r, y1 - r, rgb, alfa);
                pintar_caja(cp->l, f0, f1, x1 - r, y0 + r, x1 + r, y1 - r, rgb, alfa);
            }
        }
    } else {
        for (int i = 0; i < ns; i++) {
            const float *p = pts + 2 * (size_t)subs[i].ini;
            float ax = p[0], ay = p[1], bx = p[2], by = p[3];
            float y0 = ay < by ? ay : by, y1 = ay > by ? ay : by;
            if (y1 <= f0f || y0 >= f1f) continue;
            float x0 = ax < bx ? ax : bx, x1 = ax > bx ? ax : bx;
            if (x1 <= 0.0f || x0 >= wf) continue;
            pintar_caja(cp->l, f0, f1, x0, y0, x1, y1, rgb, alfa);
        }
    }
}

static void rellenar(Motor *m, int par_impar) {
    const Estado *e = &m->e;
    int ns = (int)m->subs.n;
    float alfa = e->alfa_rell;
    int npts_tot = m->subs.v[ns].ini;
    m->segmentos += (double)npts_tot;
    if (m->contar) {
        // Tanteo: contar contornos finos (tanto sueltos de 3/4 vértices como contornos largos con puentes).
        for (int i = 0; i < ns; i++) {
            int n;
            const double *p = contorno(m, i, &n);
            if (n > 16 && npts_tot >= 12000) { m->finos += n / 4; continue; }
            if (n != 3 && n != 4) continue;
            double area = 0, per = 0;
            for (int k = 0, j = n - 1; k < n; j = k++) {
                area += p[2 * j] * p[2 * k + 1] - p[2 * k] * p[2 * j + 1];
                per += hypot(p[2 * k] - p[2 * j], p[2 * k + 1] - p[2 * j + 1]);
            }
            if (per > 0 && fabs(area) / per < FINO_RELLENO) m->finos++;
        }
        return;
    }
    if (m->puntos.activo) puntos_revelar(m);
    if (m->rec_msk.activo) {
        if (m->rec_msk.vacio) return;
        // Relleno opaco que cubre toda la caja viva del recorte: diferir hasta el siguiente recorte (congelación de anillos).
        if (alfa >= 1.0f && ns == 1 && m->con_exactos) {
            const double *p = m->exactos.v;
            int diag = m->subs.v[0].rect == 2 ? 2 : 4;
            if (diag == 2 || giro_rectangulo(p, (int)(m->exactos.n / 2))) {
                const double *q = p + diag;
                if (fmin(p[0], q[0]) <= m->rec_msk.bx0 && fmin(p[1], q[1]) <= m->rec_msk.by0 &&
                    fmax(p[0], q[0]) >= m->rec_msk.bx1 && fmax(p[1], q[1]) >= m->rec_msk.by1) {
                    m->rec_msk.pend = 1;
                    memcpy(m->rec_msk.pend_rgb, e->rell, sizeof m->rec_msk.pend_rgb);
                    return;
                }
            }
        }
        m->motivo = "relleno parcial bajo recorte";
        return;
    }
    // Camino paralelo para contornos grandes unidos por puentes de ida y vuelta (topológicamente equivalentes
    // a la unión de sus lazos elementales bajo la regla de vueltas no nula).
    if (!par_impar && alfa >= 1.0f && ns >= 1 && ns < 4096 && npts_tot >= 12000 && !m->tiras && m->subs.v[0].rect != 2) {
        int nt = MAX(1, MIN(MIN(nucleos(), 64), ns));
        int nbandas = (m->lienzo.h + ALTO_BIN_AGUJA - 1) / ALTO_BIN_AGUJA;
        uint32_t *cuentas = xcalloc((size_t)nt * (size_t)nbandas, sizeof(uint32_t));
        ExtPuentes ep = {.m = m, .ns = ns, .nt = nt, .h = m->lienzo.h, .nbandas = nbandas, .cuentas = cuentas};
        paralelo((size_t)nt, &ep, tarea_ext_puentes);
        int ok = 1, sg = 0;
        uint32_t nf = 0;
        size_t nag = 0;
        for (int t = 0; t < nt; t++) {
            ok &= ep.ok[t];
            if (ep.signos[t]) {
                if (sg && sg != ep.signos[t]) ok = 0;
                sg = ep.signos[t];
            }
            nf += ep.nfinos[t];
            nag += ep.outs[t].n;
        }
        if (ok && nag > 0) {
            m->finos += nf;
            rasterizar(m);
            double t0 = reloj();
            Aguja *av = xmalloc(sizeof(Aguja) * nag);
            size_t off = 0;
            for (int t = 0; t < nt; t++) {
                if (ep.outs[t].n) memcpy(av + off, ep.outs[t].v, sizeof(Aguja) * ep.outs[t].n);
                off += ep.outs[t].n;
                free(ep.outs[t].v);
            }
            uint32_t *ini = xmalloc(sizeof(uint32_t) * (size_t)(nbandas + 1));
            uint32_t tot = 0;
            for (int b = 0; b < nbandas; b++) {
                ini[b] = tot;
                for (int t = 0; t < nt; t++) tot += cuentas[(size_t)t * (size_t)nbandas + (size_t)b];
            }
            ini[nbandas] = tot;
            // Repartir índices por banda en paralelo sobre el vector plano `av`.
            uint32_t *c2 = xcalloc((size_t)nt * (size_t)nbandas, sizeof(uint32_t));
            int nti = (int)nag;
            for (int t = 0; t < nt; t++) {
                int a0 = (int)((int64_t)nti * t / nt), a1 = (int)((int64_t)nti * (t + 1) / nt);
                for (int i = a0; i < a1; i++) {
                    int b0 = av[i].f0 / ALTO_BIN_AGUJA, b1 = (av[i].f1 - 1) / ALTO_BIN_AGUJA;
                    for (int b = b0; b <= b1; b++) c2[(size_t)t * (size_t)nbandas + (size_t)b]++;
                }
            }
            uint32_t pos_b = 0;
            for (int b = 0; b < nbandas; b++) {
                ini[b] = pos_b;
                for (int t = 0; t < nt; t++) {
                    uint32_t c = c2[(size_t)t * (size_t)nbandas + (size_t)b];
                    c2[(size_t)t * (size_t)nbandas + (size_t)b] = pos_b;
                    pos_b += c;
                }
            }
            ini[nbandas] = pos_b;
            uint32_t *idx = xmalloc(sizeof(uint32_t) * (pos_b ? pos_b : 1));
            BinAgujas ba = {av, nti, nt, nbandas, c2, idx};
            paralelo((size_t)nt, &ba, tarea_bin_agujas);
            free(c2);
            free(cuentas);
            RastAgujas ra = {.l = &m->lienzo, .v = av, .ini = ini, .idx = idx, .alfa = alfa};
            memcpy(ra.rgb, e->rell, sizeof ra.rgb);
            paralelo((size_t)nbandas, &ra, tarea_rast_agujas);
            free(idx);
            free(ini);
            free(av);
            m->t_pintar += reloj() - t0;
            return;
        }
        for (int t = 0; t < nt; t++) free(ep.outs[t].v);
        free(cuentas);
    }
    // Camino paralelo para caminos masivos de agujas (triángulos/cuadriláteros finísimos del mismo sentido),
    // conservando la acumulación exacta en doble precisión.
    if (!par_impar && alfa >= 1.0f && ns >= 4096 && !m->tiras && m->subs.v[0].rect != 2) {
        int nt = MAX(1, MIN(nucleos(), 64));
        int nbandas = (m->lienzo.h + ALTO_BIN_AGUJA - 1) / ALTO_BIN_AGUJA;
        Aguja *av = xmalloc(sizeof(Aguja) * (size_t)ns);
        uint32_t *cuentas = xcalloc((size_t)nt * (size_t)nbandas, sizeof(uint32_t));
        ExtAgujas ea = {.m = m, .ns = ns, .nt = nt, .h = m->lienzo.h, .out = av, .cuentas = cuentas, .nbandas = nbandas};
        paralelo((size_t)nt, &ea, tarea_ext_agujas);
        int ok = 1, sg = 0;
        uint32_t nf = 0;
        for (int t = 0; t < nt; t++) {
            ok &= ea.ok[t];
            if (ea.signos[t]) {
                if (sg && sg != ea.signos[t]) ok = 0;
                sg = ea.signos[t];
            }
            nf += ea.nfinos[t];
        }
        if (ok) {
            m->finos += nf;
            rasterizar(m);
            double t0 = reloj();
            uint32_t *ini = xmalloc(sizeof(uint32_t) * (size_t)(nbandas + 1));
            uint32_t tot = 0;
            for (int b = 0; b < nbandas; b++) {
                ini[b] = tot;
                for (int t = 0; t < nt; t++) {
                    uint32_t c = cuentas[(size_t)t * (size_t)nbandas + (size_t)b];
                    cuentas[(size_t)t * (size_t)nbandas + (size_t)b] = tot;
                    tot += c;
                }
            }
            ini[nbandas] = tot;
            uint32_t *idx = xmalloc(sizeof(uint32_t) * (tot ? tot : 1));
            BinAgujas ba = {av, ns, nt, nbandas, cuentas, idx};
            paralelo((size_t)nt, &ba, tarea_bin_agujas);
            free(cuentas);
            RastAgujas ra = {.l = &m->lienzo, .v = av, .ini = ini, .idx = idx, .alfa = alfa};
            memcpy(ra.rgb, e->rell, sizeof ra.rgb);
            paralelo((size_t)nbandas, &ra, tarea_rast_agujas);
            free(idx);
            free(ini);
            free(av);
            m->t_pintar += reloj() - t0;
            return;
        }
        free(av);
        free(cuentas);
    }
    // Los rectángulos alineados con los píxeles se pintan exactos, uno a uno, si son opacos o no hay más figuras
    // y todos los contornos no degenerados comparten el mismo sentido de giro (si hay sentidos opuestos pueden
    // formar agujeros bajo la regla de vueltas no nulas y deben rasterizarse juntos).
    int separables = !par_impar && (alfa >= 1 || ns == 1);
    int todos_rect2 = separables && ns >= 4096 && !m->tiras && !m->con_exactos && !e->clip_rect_on && !m->en_forma;
    if (separables && ns > 1) {
        int signo = 0;
        for (int i = 0; i < ns && separables; i++) {
            if (m->subs.v[i].rect == 2) {
                double dx, dy;
                if (m->con_exactos) {
                    const double *ep = m->exactos.v + 2 * (size_t)m->subs.v[i].ini;
                    dx = ep[2] - ep[0]; dy = ep[3] - ep[1];
                } else {
                    const float *fp = m->pts.v + 2 * (size_t)m->subs.v[i].ini;
                    dx = (double)fp[2] - fp[0]; dy = (double)fp[3] - fp[1];
                }
                double area = dx * dy;
                int sg = area > 0 ? 1 : area < 0 ? -1 : 0;
                if (sg && signo && sg != signo) separables = 0;
                if (sg) signo = sg;
                continue;
            }
            todos_rect2 = 0;
            int n;
            const double *p = contorno(m, i, &n);
            if (n < 3) continue;
            double area = 0;
            for (int k = 0, j = n - 1; k < n; j = k++) area += p[2 * j] * p[2 * k + 1] - p[2 * k] * p[2 * j + 1];
            int sg = area > 0 ? 1 : area < 0 ? -1 : 0;
            if (sg && signo && sg != signo) separables = 0;
            if (sg) signo = sg;
        }
    }
    if (separables && todos_rect2) {
        rasterizar(m);
        double t0 = reloj();
        int nbandas = MAX(1, MIN(m->lienzo.h, 4 * nucleos()));
        CajasPar cp = {&m->lienzo, m->subs.v, m->pts.v, ns, nbandas, 0.0, {e->rell[0], e->rell[1], e->rell[2]}, alfa};
        paralelo((size_t)nbandas, &cp, tarea_cajas_par);
        m->t_pintar += reloj() - t0;
        return;
    }
    VEC(double) rp = {0};
    VEC(int) ri = {0};
    for (int i = 0; i < ns; i++) {
        if (m->prim.bytes > PRIM_MAX && !m->tiras) rasterizar(m);
        int n;
        const double *p = contorno(m, i, &n);
        if (n < 3) continue;
        if (separables && m->subs.v[i].rect == 2) {
            emitir_caja(m, p[0], p[1], p[4], p[5], e->rell, alfa);
            continue;
        }
        if (separables && (n == 3 || n == 4)) {
            // Lados: el k va del vértice k - 1 al k (el 0, del último al primero).
            double area = 0, per = 0, lado[4];
            for (int k = 0, j = n - 1; k < n; j = k++) {
                area += p[2 * j] * p[2 * k + 1] - p[2 * k] * p[2 * j + 1];
                lado[k] = hypot(p[2 * k] - p[2 * j], p[2 * k + 1] - p[2 * j + 1]);
                per += lado[k];
            }
            area = fabs(area) * 0.5;
            if (per > 0 && 2 * area / per < FINO_RELLENO) {
                m->finos++;
                // Eje de la figura: del punto medio de su lado más corto al vértice opuesto (triángulo) o al
                // punto medio del lado opuesto (cuadrilátero). El ancho se elige para conservar el área.
                int corto = 0;
                double minimo = INFINITY;
                for (int k = 0; k < n; k++) {
                    double l = lado[(k + 1) % n];  // el lado que sale del vértice k
                    if (l < minimo) minimo = l, corto = k;
                }
                const double *u = p + 2 * corto, *v = p + 2 * ((corto + 1) % n);
                double ax = (u[0] + v[0]) / 2, ay = (u[1] + v[1]) / 2, bx, by;
                if (n == 3) {
                    const double *w = p + 2 * ((corto + 2) % 3);
                    bx = w[0];
                    by = w[1];
                } else {
                    const double *w = p + 2 * ((corto + 2) % 4), *z = p + 2 * ((corto + 3) % 4);
                    bx = (w[0] + z[0]) / 2;
                    by = (w[1] + z[1]) / 2;
                }
                double largo = hypot(bx - ax, by - ay);
                if (largo > 0) {
                    if (n == 3)
                        emitir_fino(m, ax, ay, bx, by, 2 * area / largo, 0, largo, e->rell, alfa);
                    else
                        emitir_fino(m, ax, ay, bx, by, area / largo, area / largo, largo, e->rell, alfa);
                }
                continue;
            }
        }
        vec_push(ri, (int)(rp.n / 2));
        vec_hueco(rp, (size_t)(2 * n));
        memcpy(rp.v + rp.n, p, sizeof(double) * 2 * (size_t)n);
        rp.n += 2 * (size_t)n;
    }
    if (ri.n) {
        vec_push(ri, (int)(rp.n / 2));
        int nc = (int)ri.n - 1;
        // Un camino enorme de contornos sueltos (todos con el mismo sentido de giro y regla de vueltas) se
        // pinta contorno a contorno: su relleno es la unión. Si no, todo junto.
        if (nc > 64 && !par_impar && alfa >= 1) {
            int signo = 0, mismo = 1;
            for (int c = 0; c < nc && mismo; c++) {
                double area = 0;
                for (int k = ri.v[c], j = ri.v[c + 1] - 1; k < ri.v[c + 1]; j = k++) area += rp.v[2 * j] * rp.v[2 * k + 1] - rp.v[2 * k] * rp.v[2 * j + 1];
                int sg = area > 0 ? 1 : area < 0 ? -1 : 0;
                if (sg && signo && sg != signo) mismo = 0;
                if (sg) signo = sg;
            }
            if (mismo) {
                for (int c = 0; c < nc; c++) {
                    if (m->prim.bytes > PRIM_MAX && !m->tiras) rasterizar(m);
                    emitir_poli(m, rp.v, ri.v + c, 1, 0, e->rell, alfa);
                }
                nc = 0;
            }
        }
        if (nc) emitir_poli(m, rp.v, ri.v, nc, par_impar, e->rell, alfa);
    }
    free(rp.v);
    free(ri.v);
}

// Polígonos (todos en el mismo sentido) que cubren un trazo ancho: un cuadrilátero por segmento, las uniones
// y los remates. Se acumulan en `rp`/`ri` para rasterizarlos juntos.
typedef struct {
    VEC(double) p;
    VEC(int) i;
} Polis;

static void poli(Polis *o, const double *v, int n) {
    // Sentido de giro positivo, para que al acumular todos sumen.
    double area = 0;
    for (int k = 0, j = n - 1; k < n; j = k++) area += v[2 * j] * v[2 * k + 1] - v[2 * k] * v[2 * j + 1];
    if (area == 0) return;
    vec_push(o->i, (int)(o->p.n / 2));
    vec_hueco(o->p, (size_t)(2 * n));
    for (int k = 0; k < n; k++) {
        int q = area > 0 ? k : n - 1 - k;
        o->p.v[o->p.n++] = v[2 * q];
        o->p.v[o->p.n++] = v[2 * q + 1];
    }
}

static void abanico(Polis *o, double cx, double cy, double ax, double ay, double bx, double by, double r) {
    // Sector circular de centro c entre los radios a y b (por el camino corto).
    double a0 = atan2(ay, ax), a1 = atan2(by, bx), d = a1 - a0;
    while (d > M_PI) d -= 2 * M_PI;
    while (d < -M_PI) d += 2 * M_PI;
    int pasos = (int)fmax(1, ceil(fabs(d) / (M_PI / 8) * fmin(4, fmax(1, sqrt(r)))));
    double v[2 * 40];
    if (pasos > 38) pasos = 38;
    v[0] = cx;
    v[1] = cy;
    for (int k = 0; k <= pasos; k++) {
        double a = a0 + d * k / pasos;
        v[2 + 2 * k] = cx + r * cos(a);
        v[3 + 2 * k] = cy + r * sin(a);
    }
    poli(o, v, pasos + 2);
}

static void contorno_trazo(Polis *o, const double *p, int n, int cerrado, double r, int union_, int remate, double inglete) {
    int segs = cerrado ? n : n - 1;
    for (int i = 0; i < segs; i++) {
        const double *u = p + 2 * i, *v = p + 2 * ((i + 1) % n);
        double dx = v[0] - u[0], dy = v[1] - u[1], l = hypot(dx, dy);
        if (l == 0) continue;
        double nx = -dy / l * r, ny = dx / l * r, tx = dx / l * r, ty = dy / l * r;
        double ax = u[0], ay = u[1], bx = v[0], by = v[1];
        if (!cerrado && remate == 2) {
            if (i == 0) ax -= tx, ay -= ty;
            if (i == segs - 1) bx += tx, by += ty;
        }
        double q[8] = {ax + nx, ay + ny, bx + nx, by + ny, bx - nx, by - ny, ax - nx, ay - ny};
        poli(o, q, 4);
        if (!cerrado && remate == 1) {
            if (i == 0) abanico(o, u[0], u[1], nx, ny, -nx, -ny, r), abanico(o, u[0], u[1], -nx, -ny, nx, ny, r);
            if (i == segs - 1) abanico(o, v[0], v[1], nx, ny, -nx, -ny, r), abanico(o, v[0], v[1], -nx, -ny, nx, ny, r);
        }
        if (i + 1 < segs || cerrado) {
            const double *w = p + 2 * ((i + 2) % n);
            double ex = w[0] - v[0], ey = w[1] - v[1], l2 = hypot(ex, ey);
            if (l2 == 0) continue;
            double mx = -ey / l2 * r, my = ex / l2 * r, giro = dx * ey - dy * ex, sg = giro > 0 ? -1 : 1;
            double p1x = sg * nx, p1y = sg * ny, p2x = sg * mx, p2y = sg * my;
            if (union_ == 1)
                abanico(o, v[0], v[1], p1x, p1y, p2x, p2y, r);
            else {
                double cosm = (nx * mx + ny * my) / (r * r), t[8] = {v[0], v[1], v[0] + p1x, v[1] + p1y};
                int k = 2;
                if (union_ == 0 && cosm > -0.999 && 2 / (1 + cosm) <= inglete * inglete) {
                    t[4] = v[0] + (p1x + p2x) / (1 + cosm);
                    t[5] = v[1] + (p1y + p2y) / (1 + cosm);
                    k = 3;
                }
                t[2 * k] = v[0] + p2x;
                t[2 * k + 1] = v[1] + p2y;
                poli(o, t, k + 1);
            }
        }
    }
}

// Parte un contorno en los guiones de su patrón. Llama a `f` con cada tramo continuo.
static void con_guiones(const Estado *e, double escala, const double *p, int n, int cerrado, Polis *o, double r) {
    double guiones[32];
    int ng = e->nguiones;
    for (int i = 0; i < ng; i++) guiones[i] = e->guiones[i] * escala;
    if (ng & 1) {
        for (int i = 0; i < ng; i++) guiones[ng + i] = guiones[i];
        ng *= 2;
    }
    int k = 0, pinta = 1;
    double resto = guiones[0], fase = e->fase * escala;
    while (fase > 0) {
        if (fase >= resto) {
            fase -= resto;
            k = (k + 1) % ng;
            resto = guiones[k];
            pinta = !pinta;
        } else {
            resto -= fase;
            fase = 0;
        }
    }
    VEC(double) tramo = {0};
    int segs = cerrado ? n : n - 1;
    for (int i = 0; i < segs; i++) {
        const double *u = p + 2 * i, *v = p + 2 * ((i + 1) % n);
        double l = hypot(v[0] - u[0], v[1] - u[1]), hecho = 0;
        if (l == 0) continue;
        if (pinta && !tramo.n) {
            vec_push(tramo, u[0]);
            vec_push(tramo, u[1]);
        }
        while (l - hecho > resto) {
            hecho += resto;
            double x = u[0] + (v[0] - u[0]) * hecho / l, y = u[1] + (v[1] - u[1]) * hecho / l;
            if (pinta) {
                vec_push(tramo, x);
                vec_push(tramo, y);
                contorno_trazo(o, tramo.v, (int)tramo.n / 2, 0, r, e->union_, e->remate, e->inglete);
                tramo.n = 0;
            } else {
                vec_push(tramo, x);
                vec_push(tramo, y);
            }
            pinta = !pinta;
            k = (k + 1) % ng;
            resto = guiones[k];
        }
        resto -= l - hecho;
        if (pinta) {
            vec_push(tramo, v[0]);
            vec_push(tramo, v[1]);
        }
    }
    if (pinta && tramo.n >= 4) contorno_trazo(o, tramo.v, (int)tramo.n / 2, 0, r, e->union_, e->remate, e->inglete);
    free(tramo.v);
}

static void trazar(Motor *m, int cerrar) {
    const Estado *e = &m->e;
    int ns = (int)m->subs.n;
    const Sub *s = m->subs.v;
    double escala = e->escala, ancho = e->ancho * escala;
    float alfa = e->alfa_traz;
    if (!(ancho > 0)) ancho = 1;  // grosor cero: la línea más fina que se pueda dibujar, un píxel
    m->segmentos += (double)s[ns].ini;
    // Guiones: su tono medio si no se distinguen; si no, se parten de verdad.
    double periodo = 0, tinta = 0;
    int ng = e->nguiones;
    for (int i = 0; i < ng; i++) {
        periodo += e->guiones[i];
        if (!(i & 1)) tinta += e->guiones[i];
    }
    if (ng & 1) {
        // Una lista impar se repite dos veces: en la segunda vuelta se invierten guiones y huecos.
        tinta = periodo;
        periodo *= 2;
    }
    int filtrado = 0;
    if (ng && periodo > 0) {
        double largo = 0;
        for (int i = 0; i < ns; i++) {
            int n;
            const double *p = contorno(m, i, &n);
            for (int k = 1; k < n; k++) largo += hypot(p[2 * k] - p[2 * k - 2], p[2 * k + 1] - p[2 * k - 1]);
        }
        m->guiones_est += largo / (periodo * escala);
        if (periodo * escala <= GUION_MIN) {
            // Con remates redondos o cuadrados cada guion se alarga medio ancho por cada extremo.
            double fr = tinta / periodo;
            if (e->remate) fr = fmin(1, (tinta + e->ancho * (ng & 1 ? ng : (ng + 1) / 2)) / periodo);
            alfa *= (float)fr;
            filtrado = 1;
            ng = 0;
        }
    } else
        ng = 0;
    if (m->contar) {
        if (ancho < FINO_TRAZO && !ng) m->finos += ns;
        return;
    }
    double r = ancho / 2;
    if (filtrado && ancho >= 1) {
        // Franjas sin suavizar. Un solo segmento, directamente; si hay más, cada uno la suya.
        for (int i = 0; i < ns; i++) {
            int n, cerrado = cerrar || s[i].cerrado;
            const double *p = contorno(m, i, &n);
            for (int k = 0; k < (cerrado ? n : n - 1); k++) {
                const double *u = p + 2 * k, *v = p + 2 * ((k + 1) % n);
                double dx = v[0] - u[0], dy = v[1] - u[1], l = hypot(dx, dy);
                if (l == 0) continue;
                encolar_banda(m, u[0], u[1], v[0], v[1], -dy / l, dx / l, r, e->traz, alfa);
            }
        }
        return;
    }
    if (ancho < FINO_TRAZO && !ng) {
        m->finos += ns;
        if (ns >= 4096 && !m->tiras && !m->con_exactos && !e->clip_rect_on && !m->en_forma) {
            int todos_rect2 = 1;
            for (int i = 0; i < ns; i++)
                if (s[i].rect != 2) { todos_rect2 = 0; break; }
            if (todos_rect2) {
                rasterizar(m);
                double t0 = reloj();
                int nbandas = MAX(1, MIN(m->lienzo.h, 4 * nucleos()));
                CajasPar cp = {&m->lienzo, s, m->pts.v, ns, nbandas, r, {e->traz[0], e->traz[1], e->traz[2]}, alfa};
                paralelo((size_t)nbandas, &cp, tarea_cajas_par);
                m->t_pintar += reloj() - t0;
                return;
            }
        }
        for (int i = 0; i < ns; i++) {
            if (m->prim.bytes > PRIM_MAX && !m->tiras) rasterizar(m);
            if (s[i].rect == 2) {
                // Marco de un rectángulo: cuatro barras que no se pisan (lectura directa sin copiar).
                double px0, py0, px1, py1;
                if (m->con_exactos) {
                    const double *ep = m->exactos.v + 2 * (size_t)s[i].ini;
                    px0 = ep[0]; py0 = ep[1]; px1 = ep[2]; py1 = ep[3];
                } else {
                    const float *fp = m->pts.v + 2 * (size_t)s[i].ini;
                    px0 = fp[0]; py0 = fp[1]; px1 = fp[2]; py1 = fp[3];
                }
                double x0 = fmin(px0, px1), x1 = fmax(px0, px1), y0 = fmin(py0, py1), y1 = fmax(py0, py1);
                if (x1 - x0 <= 2 * r || y1 - y0 <= 2 * r) {
                    emitir_caja(m, x0 - r, y0 - r, x1 + r, y1 + r, e->traz, alfa);
                    continue;
                }
                emitir_caja(m, x0 - r, y0 - r, x1 + r, y0 + r, e->traz, alfa);
                emitir_caja(m, x0 - r, y1 - r, x1 + r, y1 + r, e->traz, alfa);
                emitir_caja(m, x0 - r, y0 + r, x0 + r, y1 - r, e->traz, alfa);
                emitir_caja(m, x1 - r, y0 + r, x1 + r, y1 - r, e->traz, alfa);
                continue;
            }
            int n, cerrado = cerrar || s[i].cerrado;
            const double *p = contorno(m, i, &n);
            int segs = cerrado ? n : n - 1;
            for (int k = 0; k < segs; k++) {
                const double *u = p + 2 * k, *v = p + 2 * ((k + 1) % n);
                double ux = u[0], uy = u[1], vx = v[0], vy = v[1];
                // Los extremos libres con remate saliente alargan el segmento (medio ancho el cuadrado; el
                // redondo, lo que da la misma área).
                if (!cerrado && e->remate && (k == 0 || k == segs - 1)) {
                    double l = hypot(vx - ux, vy - uy), ex = e->remate == 2 ? r : r * M_PI / 4;
                    if (l > 0) {
                        double tx = (vx - ux) / l * ex, ty = (vy - uy) / l * ex;
                        if (k == 0) ux -= tx, uy -= ty;
                        if (k == segs - 1) vx += tx, vy += ty;
                    }
                }
                if (ux == vx || uy == vy)
                    emitir_caja(m, fmin(ux, vx) - (uy == vy ? 0 : r), fmin(uy, vy) - (uy == vy ? r : 0), fmax(ux, vx) + (uy == vy ? 0 : r),
                                fmax(uy, vy) + (uy == vy ? r : 0), e->traz, alfa);
                else
                    emitir_fino(m, ux, uy, vx, vy, ancho, ancho, hypot(vx - ux, vy - uy), e->traz, alfa);
            }
        }
        return;
    }
    // Trazo ancho: su contorno, como polígonos que se rasterizan juntos.
    Polis o = {0};
    for (int i = 0; i < ns; i++) {
        int n, cerrado = cerrar || s[i].cerrado;
        const double *p = contorno(m, i, &n);
        if (n < 2) continue;
        if (ng)
            con_guiones(e, escala, p, n, cerrado, &o, r);
        else
            contorno_trazo(&o, p, n, cerrado, r, e->union_, e->remate, e->inglete);
    }
    if (o.i.n) {
        vec_push(o.i, (int)(o.p.n / 2));
        emitir_poli(m, o.p.v, o.i.v, (int)o.i.n - 1, 0, e->traz, alfa);
    }
    free(o.p.v);
    free(o.i.v);
}

// --------------------------------------------------------------------------------- texto

static void mostrar(Motor *m, const Codigo *c, double pos, double largo) {
    Estado *e = &m->e;
    // Modo 3: texto invisible. No pinta nada, pero avanza como cualquier otro.
    int invisible = e->tr == 3;
    if (e->fuente < 0 || (e->tr != 0 && !invisible)) {
        m->motivo = e->fuente < 0 ? "texto sin fuente" : "modo de texto distinto de relleno";
        return;
    }
    const Fuente *f = e->fuente_ptr;
    if (!f) {
        f = puente_fuente(m->puente, m->rec[e->fuente].obj);
        if (!f) {
            m->motivo = "fuente no admitida";
            return;
        }
        e->fuente_ptr = f;
    }
    uint8_t buf[512];
    int es_hex = largo >= 1e9;
    Token t = {.clase = es_hex ? TK_HEX : TK_CADENA, .txt = c->texto + (size_t)pos, .n = (uint32_t)(es_hex ? largo - 1e9 : largo)};
    if (t.n > sizeof buf) {
        m->motivo = "cadena demasiado larga";
        return;
    }
    const uint8_t *str;
    size_t n;
    if (!es_hex && !memchr(t.txt, '\\', t.n) && !memchr(t.txt, '\r', t.n)) {
        str = t.txt;
        n = t.n;
    } else {
        n = cadena_decodificar(&t, buf, sizeof buf);
        str = buf;
    }
    double th = e->tz / 100;
    Mat tp = mat_mul(m->tm, e->ctm);
    double tp_esc = (m->tm.b == 0 && m->tm.c == 0 && fabs(m->tm.a) == fabs(m->tm.d))
                        ? e->escala * fabs(m->tm.a)
                        : mat_escala(tp);
    double cuerpo_px = e->cuerpo * tp_esc;
    int eje = alineada(tp);
    m->segmentos += (double)n * 8;
    // Por debajo de medio píxel ni siquiera se separan los glifos: una sola caja con la tinta de toda la cadena.
    int junta = cuerpo_px < 0.5 && eje;
    if (junta) {
        double jx0 = 0, jx1 = 0, jy0 = INFINITY, jy1 = -INFINITY, jtinta = 0, avance = 0;
        double esc_x = e->cuerpo * th;
        for (size_t i = 0; i < n; i++) {
            int ch = str[i];
            if (!m->contar && !invisible && f->tinta[ch] > 0) {
                const float *cj = f->caja[ch];
                if (jtinta == 0) jx0 = avance + cj[0] * esc_x;
                jx1 = avance + cj[2] * esc_x;
                if (cj[1] < jy0) jy0 = cj[1];
                if (cj[3] > jy1) jy1 = cj[3];
                jtinta += f->tinta[ch];
            }
            avance += (f->avance[ch] * e->cuerpo + e->tc + (ch == 32 ? e->tw : 0)) * th;
        }
        m->tm.e += avance * m->tm.a;
        m->tm.f += avance * m->tm.b;
        if (jtinta > 0 && jx1 > jx0 && jy1 > jy0) {
            double area = (jx1 - jx0) * (jy1 - jy0) * e->cuerpo;
            double x0, y0, x1, y1;
            mat_pt(tp, jx0, jy0 * e->cuerpo + e->ts, &x0, &y0);
            mat_pt(tp, jx1, jy1 * e->cuerpo + e->ts, &x1, &y1);
            emitir_caja(m, x0, y0, x1, y1, e->rell, (float)fmin(1, jtinta * e->cuerpo * e->cuerpo * th / area) * e->alfa_rell);
        }
        return;
    }
    Mat base = mat_mul((Mat){e->cuerpo * th, 0, 0, e->cuerpo, 0, e->ts}, tp);
    for (size_t i = 0; i < n; i++) {
        int ch = str[i];
        if (!m->contar && !invisible && f->tinta[ch] > 0) {
            const float *cj = f->caja[ch];
            if (cuerpo_px >= 1) {
                // Contornos reales del glifo.
                int c0 = f->cont[ch], c1 = f->cont[ch + 1], v0 = f->ini[c0], v1 = f->ini[c1], nc = c1 - c0;
                double local[2 * 256], *p = v1 - v0 <= 256 ? local : xmalloc(sizeof(double) * 2 * (size_t)(v1 - v0));
                int inis[64];
                if (nc <= 63) {
                    for (int k = v0; k < v1; k++) mat_pt(base, f->pts[2 * k], f->pts[2 * k + 1], p + 2 * (k - v0), p + 2 * (k - v0) + 1);
                    for (int k = 0; k <= nc; k++) inis[k] = f->ini[c0 + k] - v0;
                    emitir_poli(m, p, inis, nc, 0, e->rell, e->alfa_rell);
                }
                if (p != local) free(p);
            } else {
                // Menos de un píxel de cuerpo: la tinta del glifo repartida en su caja.
                double x0, y0, x1, y1, area = (double)(cj[2] - cj[0]) * (cj[3] - cj[1]);
                mat_pt(base, cj[0], cj[1], &x0, &y0);
                mat_pt(base, cj[2], cj[3], &x1, &y1);
                if (area > 0 && eje)
                    emitir_caja(m, x0, y0, x1, y1, e->rell, (float)fmin(1, f->tinta[ch] / area) * e->alfa_rell);
                else if (area > 0) {
                    // Girado: un segmento a media altura con el ancho que conserva la tinta.
                    double mx0, my0, mx1, my1, alto = f->tinta[ch] / (cj[2] - cj[0]) * cuerpo_px;
                    mat_pt(base, cj[0], (cj[1] + cj[3]) / 2, &mx0, &my0);
                    mat_pt(base, cj[2], (cj[1] + cj[3]) / 2, &mx1, &my1);
                    emitir_fino(m, mx0, my0, mx1, my1, alto, alto, hypot(mx1 - mx0, my1 - my0), e->rell, e->alfa_rell);
                }
            }
        }
        double tx = (f->avance[ch] * e->cuerpo + e->tc + (ch == 32 ? e->tw : 0)) * th;
        m->tm.e += tx * m->tm.a;
        m->tm.f += tx * m->tm.b;
        base.e += tx * tp.a;
        base.f += tx * tp.b;
    }
}

// --------------------------------------------------------------------------------- intérprete

static void estado_inicial(Motor *m) {
    Estado *e = &m->e;
    memset(e, 0, sizeof *e);
    e->ctm = m->geo->ctm;
    e->escala = mat_escala(e->ctm);
    e->alfa_rell = e->alfa_traz = 1;
    e->patron = -1;
    e->ancho = 1;
    e->inglete = 10;
    e->clip_rect[0] = 0;
    e->clip_rect[1] = 0;
    e->clip_rect[2] = m->lienzo.w;
    e->clip_rect[3] = m->lienzo.h;
    e->fuente = -1;
    e->fuente_ptr = NULL;
    e->tz = 100;
    m->npila = 0;
    m->pts.n = m->subs.n = m->exactos.n = 0;
    m->ncurvas = 0;
    m->con_exactos = 1;
    m->abierto = 0;
    m->en_texto = 0;
    m->tm = m->tlm = MAT_ID;
}

// --------------------------------------------------------------------------------- recortes no rectangulares (4x4) y discos de longitud cero

static inline void rec_congelar_px(Motor *m, size_t idx, uint16_t muerto) {
    if (!m->rec_msk.pend || !muerto) return;
    int cnt = __builtin_popcount((unsigned)muerto);
    float *a = m->rec_msk.acc + idx * 3;
    a[0] += m->rec_msk.pend_rgb[0] * (float)cnt;
    a[1] += m->rec_msk.pend_rgb[1] * (float)cnt;
    a[2] += m->rec_msk.pend_rgb[2] * (float)cnt;
    m->rec_msk.cov[idx] = (uint8_t)(m->rec_msk.cov[idx] + cnt);
}

static void rec_vaciar(Motor *m) {
    if (!m->rec_msk.activo) return;
    int w = m->lienzo.w, h = m->lienzo.h;
    if (m->rec_msk.pend && !m->rec_msk.vacio) {
        for (int y = m->rec_msk.by0; y < m->rec_msk.by1; y++) {
            size_t row = (size_t)y * (size_t)w;
            for (int x = m->rec_msk.bx0; x < m->rec_msk.bx1; x++) {
                uint16_t mk = m->rec_msk.mask[row + (size_t)x];
                if (mk) rec_congelar_px(m, row + (size_t)x, mk);
            }
        }
    }
    double t0 = reloj();
    size_t npx = (size_t)w * (size_t)h;
    for (size_t i = 0; i < npx; i++) {
        uint8_t c = m->rec_msk.cov[i];
        if (!c) continue;
        float inv = 1.0f / 16.0f, resto = 1.0f - (float)c * inv;
        float *p = m->lienzo.px + i * 3;
        const float *a = m->rec_msk.acc + i * 3;
        p[0] = p[0] * resto + a[0] * inv;
        p[1] = p[1] * resto + a[1] * inv;
        p[2] = p[2] * resto + a[2] * inv;
    }
    m->t_pintar += reloj() - t0;
    free(m->rec_msk.mask);
    free(m->rec_msk.acc);
    free(m->rec_msk.cov);
    free(m->rec_msk.rx0);
    free(m->rec_msk.rx1);
    memset(&m->rec_msk, 0, sizeof m->rec_msk);
}

// Comprueba si un camino diferido de k curvas Bézier cúbicas cerradas (k >= 4) es un círculo en píxeles.
static int es_circulo_pend(const Motor *m, double *cx_out, double *cy_out, double *r_out) {
    int k = m->ncurvas;
    if (k < 4 || k > 16 || m->subs.n != 1 || m->pts.n != 2) return 0;
    double px[17], py[17];
    mat_pt(m->e.ctm, m->ix, m->iy, px, py);
    double x0 = px[0], x1 = px[0], y0 = py[0], y1 = py[0];
    for (int i = 0; i < k; i++) {
        mat_pt(m->e.ctm, m->curvas_pend[i][4], m->curvas_pend[i][5], px + i + 1, py + i + 1);
        if (px[i + 1] < x0) x0 = px[i + 1];
        if (px[i + 1] > x1) x1 = px[i + 1];
        if (py[i + 1] < y0) y0 = py[i + 1];
        if (py[i + 1] > y1) y1 = py[i + 1];
    }
    if (fabs(px[k] - px[0]) > 0.05 || fabs(py[k] - py[0]) > 0.05) return 0;
    double cx = (x0 + x1) * 0.5, cy = (y0 + y1) * 0.5;
    double rx = (x1 - x0) * 0.5, ry = (y1 - y0) * 0.5;
    if (!(rx > 1.0 && ry > 1.0) || fabs(rx - ry) > 0.15) return 0;
    double r = (rx + ry) * 0.5;
    double rmin = r - fmax(0.08, r * 2e-3), rmax = r + fmax(0.08, r * 2e-3);
    double rmin2 = rmin * rmin, rmax2 = rmax * rmax;
    // Verificar los k extremos y el punto medio (t = 0,5) de cada curva cúbica sobre el círculo.
    for (int i = 0; i < k; i++) {
        double dx = px[i] - cx, dy = py[i] - cy, d2 = dx * dx + dy * dy;
        if (d2 < rmin2 || d2 > rmax2) return 0;
        double c1x, c1y, c2x, c2y;
        mat_pt(m->e.ctm, m->curvas_pend[i][0], m->curvas_pend[i][1], &c1x, &c1y);
        mat_pt(m->e.ctm, m->curvas_pend[i][2], m->curvas_pend[i][3], &c2x, &c2y);
        double mx = 0.125 * (px[i] + 3 * c1x + 3 * c2x + px[i + 1]) - cx;
        double my = 0.125 * (py[i] + 3 * c1y + 3 * c2y + py[i + 1]) - cy;
        double md2 = mx * mx + my * my;
        if (md2 < rmin2 || md2 > rmax2) return 0;
    }
    *cx_out = cx; *cy_out = cy; *r_out = r;
    return 1;
}

static void vaciar_curvas_pend(Motor *m);

static int es_circulo_contorno(const double *p, int n, double *cx_out, double *cy_out, double *r_out) {
    if (n < 16) return 0;
    double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
    for (int i = 0; i < n; i++) {
        double x = p[2 * i], y = p[2 * i + 1];
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
    }
    double rx = (x1 - x0) * 0.5, ry = (y1 - y0) * 0.5;
    if (!(rx > 1.0 && ry > 1.0) || fabs(rx - ry) > 0.15) return 0;
    double cx = (x0 + x1) * 0.5, cy = (y0 + y1) * 0.5, r = (rx + ry) * 0.5;
    double tol = fmax(0.08, r * 2e-3);
    for (int i = 0; i < n; i++) {
        double d = hypot(p[2 * i] - cx, p[2 * i + 1] - cy);
        if (fabs(d - r) > tol) return 0;
    }
    *cx_out = cx; *cy_out = cy; *r_out = r;
    return 1;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static int cubre_lienzo(const Motor *m);

static void rec_aplicar(Motor *m, int par_impar) {
    int ns = (int)m->subs.n;
    if (!ns) return;

    // Detección instantánea de círculo en curvas diferidas (sin aplanar 200 vértices).
    double cx = 0, cy = 0, R = 0;
    int es_cir = m->ncurvas && !par_impar && es_circulo_pend(m, &cx, &cy, &R);
    if (!es_cir) {
        if (m->ncurvas) vaciar_curvas_pend(m);
        Sub fin = {(int)(m->pts.n / 2), 0, 0};
        vec_push(m->subs, fin);
        m->subs.n--;
        if (cubre_lienzo(m)) return;

        // Caso 1: recorte rectangular alineado con los ejes (sin máscara no rectangular activa).
        if (!m->rec_msk.activo && ns == 1 && m->con_exactos) {
            const double *p = m->exactos.v;
            int diag = m->subs.v[0].rect == 2 ? 2 : 4;
            if (diag == 2 || giro_rectangulo(p, (int)(m->exactos.n / 2))) {
                const double *q = p + diag;
                double rx0 = fmin(p[0], q[0]), ry0 = fmin(p[1], q[1]);
                double rx1 = fmax(p[0], q[0]), ry1 = fmax(p[1], q[1]);
                m->e.clip_rect[0] = fmax(m->e.clip_rect[0], rx0);
                m->e.clip_rect[1] = fmax(m->e.clip_rect[1], ry0);
                m->e.clip_rect[2] = fmin(m->e.clip_rect[2], rx1);
                m->e.clip_rect[3] = fmin(m->e.clip_rect[3], ry1);
                m->e.clip_rect_on = 1;
                return;
            }
        }
    }

    m->recortes++;
    if (m->contar) { m->texturas++; return; }
    if (m->tiras) { m->motivo = "recorte en tiras"; return; }

    int w = m->lienzo.w, h = m->lienzo.h;
    if (!m->rec_msk.activo) {
        rasterizar(m);
        size_t npx = (size_t)w * (size_t)h;
        m->rec_msk.mask = xcalloc(npx, sizeof(uint16_t));
        m->rec_msk.acc = xcalloc(npx * 3, sizeof(float));
        m->rec_msk.cov = xcalloc(npx, sizeof(uint8_t));
        m->rec_msk.rx0 = xmalloc(sizeof(int) * (size_t)h);
        m->rec_msk.rx1 = xmalloc(sizeof(int) * (size_t)h);
        int x0 = MAX(0, (int)floor(m->e.clip_rect[0])), y0 = MAX(0, (int)floor(m->e.clip_rect[1]));
        int x1 = MIN(w, (int)ceil(m->e.clip_rect[2])), y1 = MIN(h, (int)ceil(m->e.clip_rect[3]));
        for (int y = 0; y < h; y++) { m->rec_msk.rx0[y] = x1; m->rec_msk.rx1[y] = x0; }
        for (int y = y0; y < y1; y++) {
            m->rec_msk.rx0[y] = x0; m->rec_msk.rx1[y] = x1;
            for (int x = x0; x < x1; x++) m->rec_msk.mask[(size_t)y * (size_t)w + (size_t)x] = 0xFFFFu;
        }
        m->rec_msk.bx0 = x0; m->rec_msk.by0 = y0; m->rec_msk.bx1 = x1; m->rec_msk.by1 = y1;
        m->rec_msk.npila_ini = m->npila;
        m->rec_msk.activo = 1;
        m->rec_msk.vacio = x0 >= x1 || y0 >= y1;
    }
    if (m->rec_msk.vacio) return;

    int bx0 = m->rec_msk.bx0, by0 = m->rec_msk.by0, bx1 = m->rec_msk.bx1, by1 = m->rec_msk.by1;
    if (!es_cir) {
        int n0 = 0;
        const double *p0 = ns == 1 && !par_impar ? contorno(m, 0, &n0) : NULL;
        es_cir = p0 && es_circulo_contorno(p0, n0, &cx, &cy, &R);
    }
    if (es_cir) {
        double r_in = R - 0.5;
        if (r_in > 0) {
            double r2_in = r_in * r_in;
            double mdx = fmax(fabs(bx0 - cx), fabs(bx1 - cx)), mdy = fmax(fabs(by0 - cy), fabs(by1 - cy));
            if (mdx * mdx + mdy * mdy <= r2_in) return;
        }
        double R2 = R * R;
        int cy0 = MAX(by0, (int)floor(cy - R - 1.0)), cy1 = MIN(by1, (int)ceil(cy + R + 1.0));
        int *rx0 = m->rec_msk.rx0, *rx1 = m->rec_msk.rx1;
        for (int y = by0; y < cy0; y++) {
            int l = rx0[y], r = rx1[y];
            if (l >= r) continue;
            size_t row = (size_t)y * (size_t)w;
            for (int x = l; x < r; x++) {
                uint16_t old = m->rec_msk.mask[row + (size_t)x];
                if (old) { rec_congelar_px(m, row + (size_t)x, old); m->rec_msk.mask[row + (size_t)x] = 0; }
            }
            rx0[y] = w; rx1[y] = 0;
        }
        for (int y = MAX(cy1, by0); y < by1; y++) {
            int l = rx0[y], r = rx1[y];
            if (l >= r) continue;
            size_t row = (size_t)y * (size_t)w;
            for (int x = l; x < r; x++) {
                uint16_t old = m->rec_msk.mask[row + (size_t)x];
                if (old) { rec_congelar_px(m, row + (size_t)x, old); m->rec_msk.mask[row + (size_t)x] = 0; }
            }
            rx0[y] = w; rx1[y] = 0;
        }
        int nx0 = bx1, nx1 = bx0, ny0 = cy1, ny1 = cy0;
        for (int y = cy0; y < cy1; y++) {
            int fl0 = rx0[y], fr0 = rx1[y];
            if (fl0 >= fr0) continue;
            // Comprobación O(1) sin sqrt: si las esquinas del tramo vivo [fl0, fr0) x [y, y+1] caben en el círculo, saltar fila.
            double mdx_r = fmax(fabs((double)fl0 - cx), fabs((double)fr0 - cx));
            double mdy_r = fmax(fabs((double)y - cy), fabs((double)(y + 1) - cy));
            if (mdx_r * mdx_r + mdy_r * mdy_r <= R2) {
                if (fl0 < nx0) nx0 = fl0;
                if (fr0 > nx1) nx1 = fr0;
                if (y < ny0) ny0 = y;
                if (y + 1 > ny1) ny1 = y + 1;
                continue;
            }
            double xa[4], xb[4];
            double min_xa = INFINITY, max_xa = -INFINITY, min_xb = INFINITY, max_xb = -INFINITY;
            int algun_sub = 0;
            for (int sy = 0; sy < 4; sy++) {
                double dy = y + (sy + 0.5) * 0.25 - cy;
                double rem = R2 - dy * dy;
                if (rem > 0) {
                    double dx = sqrt(rem);
                    xa[sy] = cx - dx; xb[sy] = cx + dx;
                    if (xa[sy] < min_xa) min_xa = xa[sy];
                    if (xa[sy] > max_xa) max_xa = xa[sy];
                    if (xb[sy] < min_xb) min_xb = xb[sy];
                    if (xb[sy] > max_xb) max_xb = xb[sy];
                    algun_sub++;
                } else {
                    xa[sy] = 1e30; xb[sy] = -1e30;
                }
            }
            size_t row = (size_t)y * (size_t)w;
            if (!algun_sub) {
                for (int x = fl0; x < fr0; x++) {
                    uint16_t old = m->rec_msk.mask[row + (size_t)x];
                    if (old) { rec_congelar_px(m, row + (size_t)x, old); m->rec_msk.mask[row + (size_t)x] = 0; }
                }
                rx0[y] = w; rx1[y] = 0;
                continue;
            }
            // Atajo O(1) por fila: si el tramo vivo [fl0, fr0) cae entero dentro del círculo, no tocar memoria.
            if (algun_sub == 4 && fl0 >= (int)ceil(max_xa) && fr0 <= (int)floor(min_xb)) {
                if (fl0 < nx0) nx0 = fl0;
                if (fr0 > nx1) nx1 = fr0;
                if (y < ny0) ny0 = y;
                if (y + 1 > ny1) ny1 = y + 1;
                continue;
            }
            int out_l = MIN(fr0, MAX(fl0, (int)floor(min_xa)));
            int out_r = MAX(fl0, MIN(fr0, (int)ceil(max_xb)));
            int in_l = algun_sub == 4 ? MIN(out_r, MAX(out_l, (int)ceil(max_xa))) : out_r;
            int in_r = algun_sub == 4 ? MAX(in_l, MIN(out_r, (int)floor(min_xb))) : in_l;
            for (int x = fl0; x < out_l; x++) {
                uint16_t old = m->rec_msk.mask[row + (size_t)x];
                if (old) { rec_congelar_px(m, row + (size_t)x, old); m->rec_msk.mask[row + (size_t)x] = 0; }
            }
            for (int x = out_r; x < fr0; x++) {
                uint16_t old = m->rec_msk.mask[row + (size_t)x];
                if (old) { rec_congelar_px(m, row + (size_t)x, old); m->rec_msk.mask[row + (size_t)x] = 0; }
            }
            int nfl = out_r, nfr = out_l;
            int tramos[2][2] = {{out_l, in_l}, {in_r, out_r}};
            for (int tr = 0; tr < 2; tr++) {
                for (int x = tramos[tr][0]; x < tramos[tr][1]; x++) {
                    uint16_t old = m->rec_msk.mask[row + (size_t)x];
                    if (!old) continue;
                    uint16_t sub = 0;
                    for (int sy = 0; sy < 4; sy++) {
                        if (xa[sy] > xb[sy]) continue;
                        double px0 = x + 0.125;
                        for (int sx = 0; sx < 4; sx++) {
                            double px = px0 + sx * 0.25;
                            if (px >= xa[sy] && px <= xb[sy]) sub |= (uint16_t)(1u << (sy * 4 + sx));
                        }
                    }
                    uint16_t nw = old & sub;
                    if (nw != old) {
                        rec_congelar_px(m, row + (size_t)x, (uint16_t)(old & ~nw));
                        m->rec_msk.mask[row + (size_t)x] = nw;
                    }
                    if (nw) { if (x < nfl) nfl = x; if (x + 1 > nfr) nfr = x + 1; }
                }
            }
            if (in_l < in_r) {
                if (in_l < nfl) {
                    int f = in_l;
                    while (f < in_r && !m->rec_msk.mask[row + (size_t)f]) f++;
                    if (f < in_r && f < nfl) nfl = f;
                }
                if (in_r > nfr) {
                    int f = in_r - 1;
                    while (f >= in_l && !m->rec_msk.mask[row + (size_t)f]) f--;
                    if (f >= in_l && f + 1 > nfr) nfr = f + 1;
                }
            }
            rx0[y] = nfl; rx1[y] = nfr;
            if (nfl < nfr) {
                if (nfl < nx0) nx0 = nfl;
                if (nfr > nx1) nx1 = nfr;
                if (y < ny0) ny0 = y;
                if (y + 1 > ny1) ny1 = y + 1;
            }
        }
        if (nx0 >= nx1 || ny0 >= ny1) m->rec_msk.vacio = 1;
        else { m->rec_msk.bx0 = nx0; m->rec_msk.by0 = ny0; m->rec_msk.bx1 = nx1; m->rec_msk.by1 = ny1; }
        return;
    }

    // Caso general: intersección 4x4 por líneas de barrido para cualquier polígono/agujero/W*.
    typedef struct { double x0, y0, x1, y1; int dir; } AristaC;
    VEC(AristaC) ar = {0};
    for (int i = 0; i < ns; i++) {
        int n;
        const double *p = contorno(m, i, &n);
        if (n < 3) continue;
        for (int k = 0, j = n - 1; k < n; j = k++) {
            double x0 = p[2 * j], y0 = p[2 * j + 1], x1 = p[2 * k], y1 = p[2 * k + 1];
            if (y0 == y1) continue;
            AristaC a = y0 < y1 ? (AristaC){x0, y0, x1, y1, 1} : (AristaC){x1, y1, x0, y0, -1};
            vec_push(ar, a);
        }
    }
    int nx0 = bx1, nx1 = bx0, ny0 = by1, ny1 = by0;
    VEC(double) cruces = {0};
    VEC(int) dirs = {0};
    for (int y = by0; y < by1; y++) {
        size_t row = (size_t)y * (size_t)w;
        uint16_t sub_fila[4096];
        int rw = bx1 - bx0;
        uint16_t *sf = rw <= 4096 ? sub_fila : xmalloc(sizeof(uint16_t) * (size_t)rw);
        memset(sf, 0, sizeof(uint16_t) * (size_t)rw);
        for (int sy = 0; sy < 4; sy++) {
            double ys = y + (sy + 0.5) * 0.25;
            cruces.n = dirs.n = 0;
            for (size_t e = 0; e < ar.n; e++) {
                if (ar.v[e].y0 <= ys && ys < ar.v[e].y1) {
                    double xc = ar.v[e].x0 + (ys - ar.v[e].y0) * (ar.v[e].x1 - ar.v[e].x0) / (ar.v[e].y1 - ar.v[e].y0);
                    vec_push(cruces, xc);
                    vec_push(dirs, ar.v[e].dir);
                }
            }
            if (cruces.n < 2) continue;
            // Ordenar cruces (con dirección para regla no nula).
            for (size_t a = 1; a < cruces.n; a++) {
                double xv = cruces.v[a]; int dv = dirs.v[a];
                size_t b = a;
                while (b > 0 && cruces.v[b - 1] > xv) { cruces.v[b] = cruces.v[b - 1]; dirs.v[b] = dirs.v[b - 1]; b--; }
                cruces.v[b] = xv; dirs.v[b] = dv;
            }
            int vuelta = 0;
            for (size_t a = 0; a + 1 < cruces.n; a++) {
                vuelta += dirs.v[a];
                int dentro = par_impar ? (a & 1) == 0 : vuelta != 0;
                if (!dentro) continue;
                double xa = cruces.v[a], xb = cruces.v[a + 1];
                int ix0 = MAX(bx0, (int)floor(xa)), ix1 = MIN(bx1, (int)ceil(xb));
                for (int x = ix0; x < ix1; x++) {
                    for (int sx = 0; sx < 4; sx++) {
                        double xs = x + (sx + 0.5) * 0.25;
                        if (xs >= xa && xs <= xb) sf[x - bx0] |= (uint16_t)(1u << (sy * 4 + sx));
                    }
                }
            }
        }
        int fila_viva = 0;
        for (int x = bx0; x < bx1; x++) {
            uint16_t old = m->rec_msk.mask[row + (size_t)x];
            if (!old) continue;
            uint16_t nw = old & sf[x - bx0];
            if (nw != old) {
                rec_congelar_px(m, row + (size_t)x, (uint16_t)(old & ~nw));
                m->rec_msk.mask[row + (size_t)x] = nw;
            }
            if (nw) { fila_viva = 1; if (x < nx0) nx0 = x; if (x + 1 > nx1) nx1 = x + 1; }
        }
        if (fila_viva) { if (y < ny0) ny0 = y; if (y + 1 > ny1) ny1 = y + 1; }
        if (sf != sub_fila) free(sf);
    }
    free(ar.v); free(cruces.v); free(dirs.v);
    (void)cmp_double;
    if (nx0 >= nx1 || ny0 >= ny1) m->rec_msk.vacio = 1;
    else { m->rec_msk.bx0 = nx0; m->rec_msk.by0 = ny0; m->rec_msk.bx1 = nx1; m->rec_msk.by1 = ny1; }
}

// --- discos de longitud cero con remate redondo (estampado 4x4 paralelo en máscara por franjas)

typedef struct {
    const Punto *v;
    size_t n;
    uint16_t *mask;
    int w, h, nbandas;
    float r;
    double cr[4];
} EstamparPuntos;

static void tarea_estampar_puntos(void *datos, size_t b) {
    EstamparPuntos *ep = datos;
    int f0 = (int)((int64_t)ep->h * (int64_t)b / ep->nbandas);
    int f1 = (int)((int64_t)ep->h * (int64_t)(b + 1) / ep->nbandas);
    int cy0 = MAX(f0, (int)floor(ep->cr[1])), cy1 = MIN(f1, (int)ceil(ep->cr[3]));
    if (cy0 >= cy1) return;
    int cx0 = MAX(0, (int)floor(ep->cr[0])), cx1 = MIN(ep->w, (int)ceil(ep->cr[2]));
    if (cx0 >= cx1) return;
    float r = ep->r, r2 = r * r;
    float fy0 = (float)cy0 - r - 1.0f, fy1 = (float)cy1 + r + 1.0f;
    float cr0 = (float)ep->cr[0], cr1 = (float)ep->cr[1], cr2 = (float)ep->cr[2], cr3 = (float)ep->cr[3];
    uint16_t *mask = ep->mask;
    int w = ep->w;
    const Punto *v = ep->v;
    size_t n = ep->n;
    for (size_t i = 0; i < n; i++) {
        float py = v[i].y;
        if (py < fy0 || py > fy1) continue;
        float px = v[i].x;
        int y0 = MAX(cy0, (int)floorf(py - r));
        int y1 = MIN(cy1 - 1, (int)floorf(py + r));
        int x0 = MAX(cx0, (int)floorf(px - r));
        int x1 = MIN(cx1 - 1, (int)floorf(px + r));
        for (int y = y0; y <= y1; y++) {
            float dy[4];
            for (int sy = 0; sy < 4; sy++) {
                float ys = (float)y + (sy + 0.5f) * 0.25f;
                dy[sy] = (ys >= cr1 && ys <= cr3) ? (ys - py) * (ys - py) : 1e30f;
            }
            uint16_t *fila = mask + (size_t)y * (size_t)w;
            for (int x = x0; x <= x1; x++) {
                if (fila[x] == 0xFFFFu) continue;
                uint16_t bits = 0;
                for (int sy = 0; sy < 4; sy++) {
                    float rem = r2 - dy[sy];
                    if (rem < 0.0f) continue;
                    for (int sx = 0; sx < 4; sx++) {
                        float xs = (float)x + (sx + 0.5f) * 0.25f;
                        if (xs < cr0 || xs > cr2) continue;
                        float dx = xs - px;
                        if (dx * dx <= rem) bits |= (uint16_t)(1u << (sy * 4 + sx));
                    }
                }
                fila[x] |= bits;
            }
        }
    }
}

static void puntos_estampar_lote(Motor *m) {
    if (!m->puntos.v.n) return;
    double t0 = reloj();
    if (!m->puntos.mask) m->puntos.mask = xcalloc((size_t)m->lienzo.w * (size_t)m->lienzo.h, sizeof(uint16_t));
    int nbandas = MAX(1, MIN(m->lienzo.h, 4 * nucleos()));
    EstamparPuntos ep = {m->puntos.v.v, m->puntos.v.n, m->puntos.mask, m->lienzo.w, m->lienzo.h, nbandas, m->puntos.r,
                         {m->puntos.cr[0], m->puntos.cr[1], m->puntos.cr[2], m->puntos.cr[3]}};
    paralelo((size_t)nbandas, &ep, tarea_estampar_puntos);
    m->puntos.v.n = 0;
    m->t_pintar += reloj() - t0;
}

typedef struct {
    Lienzo *l;
    uint16_t *mask;
    float rgb[3];
    int bx0, by0, bx1, by1, nbandas;
} RevelarPuntos;

static void tarea_revelar_puntos(void *datos, size_t b) {
    RevelarPuntos *rp = datos;
    int h = rp->by1 - rp->by0;
    int y0 = rp->by0 + (int)((int64_t)h * (int64_t)b / rp->nbandas);
    int y1 = rp->by0 + (int)((int64_t)h * (int64_t)(b + 1) / rp->nbandas);
    int w = rp->l->w;
    const float *rgb = rp->rgb;
    for (int y = y0; y < y1; y++) {
        uint16_t *mk = rp->mask + (size_t)y * (size_t)w;
        float *p = rp->l->px + ((size_t)(y - rp->l->base) * (size_t)w + (size_t)rp->bx0) * 3;
        for (int x = rp->bx0; x < rp->bx1; x++, p += 3) {
            uint16_t v = mk[x];
            if (!v) continue;
            mk[x] = 0;
            if (v == 0xFFFFu) {
                p[0] = rgb[0]; p[1] = rgb[1]; p[2] = rgb[2];
            } else {
                float a = (float)__builtin_popcount((unsigned)v) * (1.0f / 16.0f);
                p[0] += a * (rgb[0] - p[0]);
                p[1] += a * (rgb[1] - p[1]);
                p[2] += a * (rgb[2] - p[2]);
            }
        }
    }
}

static void puntos_revelar(Motor *m) {
    if (!m->puntos.activo) return;
    puntos_estampar_lote(m);
    if (m->puntos.mask && m->puntos.bx0 < m->puntos.bx1 && m->puntos.by0 < m->puntos.by1) {
        rasterizar(m);
        double t0 = reloj();
        int nbandas = MAX(1, MIN(m->puntos.by1 - m->puntos.by0, 2 * nucleos()));
        RevelarPuntos rp = {&m->lienzo, m->puntos.mask, {m->puntos.rgb[0], m->puntos.rgb[1], m->puntos.rgb[2]},
                            m->puntos.bx0, m->puntos.by0, m->puntos.bx1, m->puntos.by1, nbandas};
        paralelo((size_t)nbandas, &rp, tarea_revelar_puntos);
        m->t_pintar += reloj() - t0;
    }
    m->puntos.activo = 0;
}

static void punto_cero(Motor *m, double x, double y) {
    const Estado *e = &m->e;
    if (e->remate != 1) return;  // ISO 32000 §8.4.3.3: un trazo de longitud cero solo pinta con remate redondo (1 J).
    m->segmentos += 2;
    if (m->contar) { m->finos++; return; }
    if (e->nguiones || e->alfa_traz < 1.0f || m->rec_msk.activo || m->tiras) {
        m->motivo = "punto de longitud cero complejo";
        return;
    }
    double dx, dy;
    mat_pt(e->ctm, x, y, &dx, &dy);
    float r = (float)(0.5 * e->ancho * mat_escala(e->ctm));
    if (!(r > 0)) r = 0.5f;
    if (dx + r <= e->clip_rect[0] || dx - r >= e->clip_rect[2] ||
        dy + r <= e->clip_rect[1] || dy - r >= e->clip_rect[3])
        return;
    if (m->puntos.activo &&
        (memcmp(m->puntos.rgb, e->traz, sizeof m->puntos.rgb) || fabsf(m->puntos.r - r) > 1e-4f ||
         memcmp(m->puntos.cr, e->clip_rect, sizeof m->puntos.cr)))
        puntos_revelar(m);
    if (!m->puntos.activo) {
        m->puntos.activo = 1;
        memcpy(m->puntos.rgb, e->traz, sizeof m->puntos.rgb);
        m->puntos.r = r;
        memcpy(m->puntos.cr, e->clip_rect, sizeof m->puntos.cr);
        m->puntos.bx0 = MAX(0, (int)floor(e->clip_rect[0]));
        m->puntos.by0 = MAX(0, (int)floor(e->clip_rect[1]));
        m->puntos.bx1 = MIN(m->lienzo.w, (int)ceil(e->clip_rect[2]));
        m->puntos.by1 = MIN(m->lienzo.h, (int)ceil(e->clip_rect[3]));
    }
    Punto pt = {(float)dx, (float)dy};
    vec_push(m->puntos.v, pt);
    if (m->puntos.v.n >= (1u << 20)) puntos_estampar_lote(m);
}

static int estado_ext(Motor *m, Obj *g) {
    Doc *d = m->d;
    Estado *e = &m->e;
    if (!es_dic(g)) return 0;
    for (int i = 0; i < g->dic.n; i++) {
        const char *k = g->dic.v[i].clave;
        Obj *v = resolver(d, g->dic.v[i].valor);
        if (!strcmp(k, "Type")) continue;
        if (!strcmp(k, "ca") && es_num(v)) e->alfa_rell = (float)fmin(1, fmax(0, num(v, 1)));
        else if (!strcmp(k, "CA") && es_num(v)) e->alfa_traz = (float)fmin(1, fmax(0, num(v, 1)));
        else if (!strcmp(k, "LW") && es_num(v)) e->ancho = num(v, 1);
        else if (!strcmp(k, "LC") && es_num(v)) e->remate = (int)num(v, 0);
        else if (!strcmp(k, "LJ") && es_num(v)) e->union_ = (int)num(v, 0);
        else if (!strcmp(k, "ML") && es_num(v)) e->inglete = num(v, 10);
        else if (!strcmp(k, "BM") && (es_nombre(v, "Normal") || es_nombre(v, "Compatible"))) continue;
        else if (!strcmp(k, "SMask") && es_nombre(v, "None")) continue;
        else if (!strcmp(k, "AIS") || !strcmp(k, "SA") || !strcmp(k, "OP") || !strcmp(k, "op") || !strcmp(k, "OPM")) continue;
        else return 0;
    }
    return 1;
}

// ¿Es el camino un único rectángulo alineado que contiene todo el lienzo?
static int cubre_lienzo(const Motor *m) {
    if (m->subs.n != 1 || !m->con_exactos) return 0;
    const double *p = m->exactos.v;
    int diagonal = m->subs.v[0].rect == 2 ? 2 : 4;
    if (diagonal == 4 && !giro_rectangulo(p, (int)(m->exactos.n / 2))) return 0;
    const double *q = p + diagonal;
    return fmin(p[0], q[0]) <= 0 && fmin(p[1], q[1]) <= 0 &&
           fmax(p[0], q[0]) >= m->lienzo.w && fmax(p[1], q[1]) >= m->lienzo.h;
}

static inline void nuevo_sub(Motor *m, int rect) {
    Sub s = {(int)(m->pts.n / 2), (uint8_t)rect, (uint8_t)rect};
    vec_push(m->subs, s);
}
static inline void punto_dev(Motor *m, double x, double y) {
    double dx, dy;
    mat_pt(m->e.ctm, x, y, &dx, &dy);
    vec_hueco(m->pts, 2);
    m->pts.v[m->pts.n++] = (float)dx;
    m->pts.v[m->pts.n++] = (float)dy;
    if (m->con_exactos) {
        if (m->exactos.n >= 2 * MAX_EXACTOS)
            m->con_exactos = 0;
        else {
            vec_hueco(m->exactos, 2);
            m->exactos.v[m->exactos.n++] = dx;
            m->exactos.v[m->exactos.n++] = dy;
        }
    }
}
static void curva(Motor *m, double x1, double y1, double x2, double y2, double x3, double y3) {
    // Curva completamente degenerada (todos los puntos en el actual): no añadir vértice duplicado.
    if (x1 == m->px && y1 == m->py && x2 == m->px && y2 == m->py && x3 == m->px && y3 == m->py) return;
    // Si los controles caen sobre el segmento [p0, p3], es un tramo recto: evitar subdividir (sin hypot).
    double esc = m->e.escala;
    double dx = x3 - m->px, dy = y3 - m->py, len2 = dx * dx + dy * dy;
    double tol = 1e-2 / (esc > 0 ? esc : 1.0);
    double c1 = (x1 - m->px) * dy - (y1 - m->py) * dx;
    double c2 = (x2 - m->px) * dy - (y2 - m->py) * dx;
    if (len2 > 0 ? (c1 * c1 <= tol * tol * len2 && c2 * c2 <= tol * tol * len2)
                 : ((x1 - m->px) * (x1 - m->px) + (y1 - m->py) * (y1 - m->py) <= tol * tol &&
                    (x2 - m->px) * (x2 - m->px) + (y2 - m->py) * (y2 - m->py) <= tol * tol)) {
        double minx = fmin(m->px, x3) - tol, maxx = fmax(m->px, x3) + tol;
        double miny = fmin(m->py, y3) - tol, maxy = fmax(m->py, y3) + tol;
        if (x1 >= minx && x1 <= maxx && x2 >= minx && x2 <= maxx &&
            y1 >= miny && y1 <= maxy && y2 >= miny && y2 <= maxy) {
            punto_dev(m, x3, y3);
            m->px = x3;
            m->py = y3;
            return;
        }
    }
    // Aplanado con tantos tramos como pida su tamaño en píxeles.
    double tam = (fabs(x1 - m->px) + fabs(y1 - m->py) + fabs(x2 - x1) + fabs(y2 - y1) + fabs(x3 - x2) + fabs(y3 - y2)) * esc;
    int n = (int)fmin(64, fmax(2, ceil(sqrt(tam) * 1.5)));
    for (int i = 1; i <= n; i++) {
        double t = (double)i / n, u = 1 - t;
        punto_dev(m, u * u * u * m->px + 3 * u * u * t * x1 + 3 * u * t * t * x2 + t * t * t * x3,
                  u * u * u * m->py + 3 * u * u * t * y1 + 3 * u * t * t * y2 + t * t * t * y3);
    }
    m->px = x3;
    m->py = y3;
}

static void vaciar_curvas_pend(Motor *m) {
    int k = m->ncurvas;
    if (!k) return;
    m->ncurvas = 0;
    double px = m->ix, py = m->iy;
    m->px = px; m->py = py;
    for (int i = 0; i < k; i++)
        curva(m, m->curvas_pend[i][0], m->curvas_pend[i][1], m->curvas_pend[i][2], m->curvas_pend[i][3],
              m->curvas_pend[i][4], m->curvas_pend[i][5]);
}

// --------------------------------------------------------------------------------- caché de Form XObjects entre páginas

enum { MAX_FORMAS_CACHE = 4 };
typedef struct {
    Doc *d;
    int num;
    Mat ctm;
    int x0, y0;
    Textura t;
} FormaEnt;
static FormaEnt formas_cache[MAX_FORMAS_CACHE];
static int nformas_cache;

void motor_cerrar(void) {
    for (int i = 0; i < nformas_cache; i++) free(formas_cache[i].t.px);
    nformas_cache = 0;
}

typedef struct {
    Motor *sub;
    uint8_t *rgba;
    int grupo;
} FormaTira;

static void tarea_forma_tira(void *datos, size_t g) {
    FormaTira *ft = datos;
    Motor *m = ft->sub;
    Primitivas *p = &m->prim;
    int b0 = (int)g * ft->grupo, b1 = MIN(p->nfranjas, b0 + ft->grupo), k = b1 - b0;
    int f0 = b0 * ALTO_FRANJA, f1 = MIN(m->lienzo.h, b1 * ALTO_FRANJA), w = m->lienzo.w;
    const uint8_t *cur[MAX_GRUPO + 1], *fin[MAX_GRUPO + 1];
    int vacio = p->largas.n == 0;
    for (int i = 0; i < k; i++) {
        cur[i] = p->franja[b0 + i].v;
        fin[i] = cur[i] + p->franja[b0 + i].n;
        if (cur[i] < fin[i]) vacio = 0;
    }
    cur[k] = p->largas.v;
    fin[k] = cur[k] + p->largas.n;
    if (vacio) return;
    size_t npx = (size_t)w * (size_t)(f1 - f0);
    Lienzo l = {w, m->lienzo.h, xcalloc(npx * 3, sizeof(float)), f0, xcalloc(npx, sizeof(float))};
    for (;;) {
        int mejor = -1;
        uint32_t orden = UINT32_MAX;
        for (int i = 0; i <= k; i++)
            if (cur[i] < fin[i] && ((const Cab *)cur[i])->orden <= orden) {
                orden = ((const Cab *)cur[i])->orden;
                mejor = i;
            }
        if (mejor < 0) break;
        const Cab *c = (const Cab *)cur[mejor];
        cur[mejor] += sizeof(Cab) + c->tam;
        if (!(c->fila0 < f1 && c->fila1 > f0)) continue;
        pintar(m, &l, f0, f1, c);
    }
    uint8_t *q = ft->rgba + (size_t)f0 * (size_t)w * 4;
    const float *px = l.px, *al = l.alfa;
    for (size_t i = 0; i < npx; i++, px += 3, q += 4) {
        float av = al[i];
        if (av <= 0.0f) continue;
        float r = px[0] * 255.0f + 0.5f, gg = px[1] * 255.0f + 0.5f, bb = px[2] * 255.0f + 0.5f, aa = av * 255.0f + 0.5f;
        q[0] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
        q[1] = (uint8_t)(gg < 0 ? 0 : gg > 255 ? 255 : gg);
        q[2] = (uint8_t)(bb < 0 ? 0 : bb > 255 ? 255 : bb);
        q[3] = (uint8_t)(aa < 0 ? 0 : aa > 255 ? 255 : aa);
    }
    free(l.px);
    free(l.alfa);
}

static int interpretar(Motor *m, const Codigo *c);
static void liberar(Motor *m);

// Dibuja (o recupera de la caché) un Form XObject sencillo sin grupo ni sub-XObjects en RGBA premultiplicada.
static int forma_motor_obtener(Motor *m, Obj *o, Mat ctm, int *x0_out, int *y0_out, Textura *t_out) {
    if (m->en_forma || !es_flujo(o) || !o->dic.num || !es_nombre(dic_get(m->d, o, "Subtype"), "Form")) return 0;
    if (dic_crudo(o, "Group") || dic_crudo(o, "SMask") || dic_crudo(o, "OC")) return 0;
    Obj *res = dic_get(m->d, o, "Resources");
    if (es_dic(res) && (dic_crudo(res, "XObject") || dic_crudo(res, "ExtGState") || dic_crudo(res, "Shading") || dic_crudo(res, "Pattern")))
        return 0;
    double bb[4];
    if (!lista_nums(m->d, dic_get(m->d, o, "BBox"), bb, 4)) return 0;
    Mat fm = MAT_ID;
    double mv[6];
    if (lista_nums(m->d, dic_get(m->d, o, "Matrix"), mv, 6)) fm = (Mat){mv[0], mv[1], mv[2], mv[3], mv[4], mv[5]};
    Mat total = mat_mul(fm, ctm);
    double px0 = INFINITY, py0 = INFINITY, px1 = -INFINITY, py1 = -INFINITY;
    for (int k = 0; k < 4; k++) {
        double x, y;
        mat_pt(total, bb[k & 1 ? 2 : 0], bb[k & 2 ? 3 : 1], &x, &y);
        if (x < px0) px0 = x;
        if (x > px1) px1 = x;
        if (y < py0) py0 = y;
        if (y > py1) py1 = y;
    }
    int ix0 = MAX(0, (int)floor(px0)), iy0 = MAX(0, (int)floor(py0));
    int ix1 = MIN(m->lienzo.w, (int)ceil(px1)), iy1 = MIN(m->lienzo.h, (int)ceil(py1));
    int bw = ix1 - ix0, bh = iy1 - iy0;
    if (bw <= 0 || bh <= 0 || (size_t)bw * (size_t)bh > (16u << 20)) return 0;

    // En la pasada de tanteo basta comprobar que el formulario es traducible sin texto/recursos raros;
    // se evita rasterizar antes de decidir la ruta.
    m->texturas++;
    if (m->contar) {
        for (int i = 0; i < nformas_cache; i++)
            if (formas_cache[i].d == m->d && formas_cache[i].num == o->dic.num) return 1;
        size_t flen = 0;
        uint8_t *fd = flujo_datos(m->d, o, &flen, (size_t)16 << 20);
        if (!fd) return 0;
        // Comprobar rápidamente que define color propio antes de pintar (sin heredar color del llamante).
        Cursor cur = {fd, fd + flen};
        Token tok;
        int ok = 1, tiene_rell = 0, tiene_traz = 0, tiene_w = 0;
        while (ok) {
            TokClase kc = token(&cur, &tok);
            if (kc == TK_FIN) break;
            if (kc != TK_OP) continue;
            if (op_es(&tok, "rg") || op_es(&tok, "g") || op_es(&tok, "sc") || op_es(&tok, "scn")) tiene_rell = 1;
            else if (op_es(&tok, "RG") || op_es(&tok, "G") || op_es(&tok, "SC") || op_es(&tok, "SCN")) tiene_traz = 1;
            else if (op_es(&tok, "w")) tiene_w = 1;
            else if (op_es(&tok, "f") || op_es(&tok, "F") || op_es(&tok, "f*")) ok = tiene_rell;
            else if (op_es(&tok, "S") || op_es(&tok, "s")) ok = tiene_traz && tiene_w;
            else if (op_es(&tok, "B") || op_es(&tok, "B*") || op_es(&tok, "b") || op_es(&tok, "b*")) ok = tiene_rell && tiene_traz && tiene_w;
            else if (op_es(&tok, "BT") || op_es(&tok, "Do") || op_es(&tok, "gs") || op_es(&tok, "sh") || op_es(&tok, "W") || op_es(&tok, "W*")) ok = 0;
        }
        free(fd);
        return ok;
    }

    // Buscar en caché por documento, número de objeto y matriz exacta.
    for (int i = 0; i < nformas_cache; i++) {
        FormaEnt *fe = formas_cache + i;
        if (fe->d == m->d && fe->num == o->dic.num && fe->x0 == ix0 && fe->y0 == iy0 &&
            fe->t.w == bw && fe->t.h == bh && !memcmp(&fe->ctm, &total, sizeof total)) {
            *x0_out = fe->x0; *y0_out = fe->y0; *t_out = fe->t;
            return 1;
        }
    }

    size_t flen = 0;
    uint8_t *fd = flujo_datos(m->d, o, &flen, (size_t)16 << 20);
    if (!fd) return 0;

    Geo gsub = *m->geo;
    gsub.w = bw; gsub.h = bh;
    gsub.ctm = mat_mul(total, (Mat){1, 0, 0, 1, -ix0, -iy0});
    Motor sub = {.d = m->d, .puente = m->puente, .pagina = m->pagina, .geo = &gsub, .en_forma = 1, .recursos_forma = res};
    sub.crec = 32;
    sub.rec = xcalloc((size_t)sub.crec, sizeof(Recurso));
    sub.lienzo.w = bw; sub.lienzo.h = bh;
    sub.tiras = 1;
    sub.prim.nfranjas = (bh + ALTO_FRANJA - 1) / ALTO_FRANJA;
    sub.prim.franja = xcalloc((size_t)sub.prim.nfranjas, sizeof *sub.prim.franja);
    sub.cod = xcalloc(1, sizeof(Codigo));
    sub.ncod = 1;
    traducir(&sub, sub.cod, fd, flen, 1);
    free(fd);
    int ok = !sub.cod[0].motivo && sub.cod[0].limpio;
    if (ok) {
        estado_inicial(&sub);
        ok = interpretar(&sub, sub.cod) && !sub.motivo && !sub.rec_msk.activo && !sub.puntos.activo;
    }
    Textura tex = {0};
    if (ok) {
        vaciar_banda(&sub);
        tex.w = bw; tex.h = bh; tex.n = 4;
        tex.px = xcalloc((size_t)bw * (size_t)bh, 4);
        int tareas = 2 * nucleos();
        int gr = MAX(1, MIN(MAX_GRUPO, sub.prim.nfranjas / tareas));
        FormaTira ft = {&sub, tex.px, gr};
        paralelo((size_t)(sub.prim.nfranjas + gr - 1) / (size_t)gr, &ft, tarea_forma_tira);
    }
    liberar(&sub);
    if (!ok) return 0;

    if (nformas_cache == MAX_FORMAS_CACHE) {
        free(formas_cache[0].t.px);
        memmove(formas_cache, formas_cache + 1, sizeof(FormaEnt) * (MAX_FORMAS_CACHE - 1));
        nformas_cache--;
    }
    formas_cache[nformas_cache++] = (FormaEnt){m->d, o->dic.num, total, ix0, iy0, tex};
    *x0_out = ix0; *y0_out = iy0; *t_out = tex;
    return 1;
}

static int textura_en(Motor *m, const Textura *t, int x0, int y0, float alfa, int prestada) {
    TexRef tr = {*t, x0, y0, prestada};
    vec_push(m->tex, tr);
    static const float nada[3] = {0, 0, 0};
    void *d = primitiva(m, PR_TEXTURA, 0, y0, y0 + t->h, nada, alfa, sizeof(size_t));
    if (!d) return 0;
    size_t idx = m->tex.n - 1;
    memcpy(d, &idx, sizeof idx);
    return 1;
}

static int textura_pantalla(Motor *m, Textura *t, float alfa) {
    return textura_en(m, t, 0, 0, alfa, 0);
}

// Relleno con patrón de mosaico sobre un camino cualquiera (incluso con agujeros o regla par-impar).
static int rellenar_patron(Motor *m, Obj *pat, int par_impar, float alfa) {
    if (!es_dic(pat) || !pat->dic.num || !patron_admitido(m->d, pat)) return 0;
    m->texturas++;
    if (m->contar) return 1;
    int w = m->lienzo.w, h = m->lienzo.h;
    if (cubre_lienzo(m)) {
        Textura t;
        if (!patron_dibujar(m->d, pat, m->geo->ctm, 0, 0, w, h, &t)) return 0;
        textura_pantalla(m, &t, alfa);
        return 1;
    }
    int ns = (int)m->subs.n;
    // Atajo exacto para dos rectángulos alineados con regla par-impar (cuadro con agujero): sin máscara flotante.
    if (par_impar && ns == 2 && m->subs.v[0].rect == 2 && m->subs.v[1].rect == 2) {
        const double *r0 = contorno(m, 0, &(int){0});
        double ax0 = fmin(r0[0], r0[4]), ay0 = fmin(r0[1], r0[5]), ax1 = fmax(r0[0], r0[4]), ay1 = fmax(r0[1], r0[5]);
        const double *r1 = contorno(m, 1, &(int){0});
        double bx0 = fmin(r1[0], r1[4]), by0 = fmin(r1[1], r1[5]), bx1 = fmax(r1[0], r1[4]), by1 = fmax(r1[1], r1[5]);
        // Ordenar: exterior en a, interior en b (si uno contiene al otro y ambos caen en píxeles enteros).
        if (bx0 <= ax0 && by0 <= ay0 && bx1 >= ax1 && by1 >= ay1) {
            double t;
            t = ax0; ax0 = bx0; bx0 = t; t = ay0; ay0 = by0; by0 = t;
            t = ax1; ax1 = bx1; bx1 = t; t = ay1; ay1 = by1; by1 = t;
        }
        int iax0 = (int)llround(ax0), iay0 = (int)llround(ay0), iax1 = (int)llround(ax1), iay1 = (int)llround(ay1);
        int ibx0 = (int)llround(bx0), iby0 = (int)llround(by0), ibx1 = (int)llround(bx1), iby1 = (int)llround(by1);
        if (bx0 >= ax0 && by0 >= ay0 && bx1 <= ax1 && by1 <= ay1 &&
            fabs(ax0 - iax0) < 1e-4 && fabs(ay0 - iay0) < 1e-4 && fabs(ax1 - iax1) < 1e-4 && fabs(ay1 - iay1) < 1e-4 &&
            fabs(bx0 - ibx0) < 1e-4 && fabs(by0 - iby0) < 1e-4 && fabs(bx1 - ibx1) < 1e-4 && fabs(by1 - iby1) < 1e-4) {
            int cx0 = MAX(0, iax0), cy0 = MAX(0, iay0), cx1 = MIN(w, iax1), cy1 = MIN(h, iay1);
            int cw = cx1 - cx0, ch = cy1 - cy0;
            if (cw <= 0 || ch <= 0) return 1;
            Textura t;
            if (!patron_dibujar(m->d, pat, m->geo->ctm, cx0, cy0, cw, ch, &t)) return 0;
            if (t.n == 3) {
                size_t npx = (size_t)cw * (size_t)ch;
                uint8_t *rgba = xmalloc(npx * 4);
                for (size_t i = 0; i < npx; i++) {
                    rgba[4 * i + 0] = t.px[3 * i + 0];
                    rgba[4 * i + 1] = t.px[3 * i + 1];
                    rgba[4 * i + 2] = t.px[3 * i + 2];
                    rgba[4 * i + 3] = 255;
                }
                free(t.px);
                t.px = rgba;
                t.n = 4;
            }
            int hx0 = MAX(cx0, ibx0) - cx0, hy0 = MAX(cy0, iby0) - cy0;
            int hx1 = MIN(cx1, ibx1) - cx0, hy1 = MIN(cy1, iby1) - cy0;
            if (hx0 < hx1 && hy0 < hy1)
                for (int y = hy0; y < hy1; y++)
                    memset(t.px + ((size_t)y * (size_t)cw + (size_t)hx0) * 4, 0, (size_t)(hx1 - hx0) * 4);
            textura_en(m, &t, cx0, cy0, alfa, 0);
            return 1;
        }
    }
    double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
    VEC(float) pts = {0};
    VEC(int) ini = {0};
    for (int i = 0; i < ns; i++) {
        int n;
        const double *p = contorno(m, i, &n);
        if (n < 3) continue;
        vec_push(ini, (int)(pts.n / 2));
        vec_hueco(pts, (size_t)(2 * n));
        for (int k = 0; k < n; k++) {
            double px = p[2 * k], py = p[2 * k + 1];
            x0 = fmin(x0, px); x1 = fmax(x1, px);
            y0 = fmin(y0, py); y1 = fmax(y1, py);
            pts.v[pts.n++] = (float)px;
            pts.v[pts.n++] = (float)py;
        }
    }
    if (!ini.n) { free(pts.v); free(ini.v); return 1; }
    vec_push(ini, (int)(pts.n / 2));
    int bx0 = MAX(0, (int)floor(x0)), by0 = MAX(0, (int)floor(y0));
    int bx1 = MIN(w, (int)ceil(x1)), by1 = MIN(h, (int)ceil(y1));
    int bw = bx1 - bx0, bh = by1 - by0;
    if (bw <= 0 || bh <= 0) { free(pts.v); free(ini.v); return 1; }
    for (size_t i = 0; i < pts.n; i += 2) { pts.v[i] -= (float)bx0; pts.v[i + 1] -= (float)by0; }
    Textura t;
    if (!patron_dibujar(m->d, pat, m->geo->ctm, bx0, by0, bw, bh, &t)) {
        free(pts.v); free(ini.v);
        return 0;
    }
    // Cobertura exacta del camino sobre el rectángulo [bx0, bx1) x [by0, by1).
    Lienzo msk = {bw, bh, xcalloc((size_t)bw * (size_t)bh * 3, sizeof(float)), 0, NULL};
    static const float uno[3] = {1, 1, 1};
    pintar_poligonos(&msk, 0, bh, pts.v, ini.v, (int)ini.n - 1, par_impar, uno, 1.0f);
    free(pts.v);
    free(ini.v);
    size_t npx = (size_t)bw * (size_t)bh;
    if (t.n == 3) {
        uint8_t *rgba = xmalloc(npx * 4);
        for (size_t i = 0; i < npx; i++) {
            float c = msk.px[3 * i];
            rgba[4 * i + 0] = (uint8_t)(t.px[3 * i + 0] * c + 0.5f);
            rgba[4 * i + 1] = (uint8_t)(t.px[3 * i + 1] * c + 0.5f);
            rgba[4 * i + 2] = (uint8_t)(t.px[3 * i + 2] * c + 0.5f);
            rgba[4 * i + 3] = (uint8_t)(255.0f * c + 0.5f);
        }
        free(t.px);
        t.px = rgba;
        t.n = 4;
    } else {
        for (size_t i = 0; i < npx; i++) {
            float c = msk.px[3 * i];
            if (c >= 1.0f) continue;
            if (c <= 0.0f) {
                t.px[4 * i + 0] = t.px[4 * i + 1] = t.px[4 * i + 2] = t.px[4 * i + 3] = 0;
            } else {
                t.px[4 * i + 0] = (uint8_t)(t.px[4 * i + 0] * c + 0.5f);
                t.px[4 * i + 1] = (uint8_t)(t.px[4 * i + 1] * c + 0.5f);
                t.px[4 * i + 2] = (uint8_t)(t.px[4 * i + 2] * c + 0.5f);
                t.px[4 * i + 3] = (uint8_t)(t.px[4 * i + 3] * c + 0.5f);
            }
        }
    }
    free(msk.px);
    textura_en(m, &t, bx0, by0, alfa, 0);
    return 1;
}

// Ejecuta el código de un tramo. Devuelve 0 si encuentra algo que no admite (motivo en m->motivo).
static int interpretar(Motor *m, const Codigo *c) {
    Estado *e = &m->e;
    const double *a = c->args.v;
    const uint8_t *ops = c->ops.v;
    size_t n = c->ops.n;
    for (size_t i = 0; i < n && !m->motivo; i++) {
        int op = ops[i];
        switch (op) {
        case C_RECT: {
            if (m->ncurvas) vaciar_curvas_pend(m);
            double x = a[0], y = a[1], w = a[2], h = a[3];
            if (alineada(e->ctm)) {
                nuevo_sub(m, 2);
                punto_dev(m, x, y);
                punto_dev(m, x + w, y + h);
            } else {
                nuevo_sub(m, 1);
                punto_dev(m, x, y);
                punto_dev(m, x + w, y);
                punto_dev(m, x + w, y + h);
                punto_dev(m, x, y + h);
            }
            m->px = m->ix = x;
            m->py = m->iy = y;
            m->abierto = 0;
            break;
        }
        case C_MOVER:
            if (m->ncurvas) vaciar_curvas_pend(m);
            nuevo_sub(m, 0);
            punto_dev(m, a[0], a[1]);
            m->px = m->ix = a[0];
            m->py = m->iy = a[1];
            m->abierto = 1;
            break;
        case C_LINEA:
            if (m->ncurvas) vaciar_curvas_pend(m);
            if (!m->subs.n) m->motivo = "línea sin punto de partida";
            else {
                if (!m->abierto) {
                    // Tras cerrar un contorno, el siguiente empieza en su punto inicial.
                    nuevo_sub(m, 0);
                    punto_dev(m, m->ix, m->iy);
                    m->abierto = 1;
                }
                punto_dev(m, a[0], a[1]);
                m->px = a[0];
                m->py = a[1];
            }
            break;
        case C_CURVA:
        case C_CURVA_V:
        case C_CURVA_Y:
            if (!m->subs.n) m->motivo = "curva sin punto de partida";
            else {
                if (!m->abierto) {
                    if (m->ncurvas) vaciar_curvas_pend(m);
                    nuevo_sub(m, 0);
                    punto_dev(m, m->ix, m->iy);
                    m->abierto = 1;
                }
                double x1, y1, x2, y2, x3, y3;
                if (op == C_CURVA) { x1 = a[0]; y1 = a[1]; x2 = a[2]; y2 = a[3]; x3 = a[4]; y3 = a[5]; }
                else if (op == C_CURVA_V) { x1 = m->px; y1 = m->py; x2 = a[0]; y2 = a[1]; x3 = a[2]; y3 = a[3]; }
                else { x1 = a[0]; y1 = a[1]; x2 = a[2]; y2 = a[3]; x3 = a[2]; y3 = a[3]; }
                if (m->subs.n == 1 && m->pts.n == 2 && m->ncurvas < 16) {
                    double *cp = m->curvas_pend[m->ncurvas++];
                    cp[0] = x1; cp[1] = y1; cp[2] = x2; cp[3] = y2; cp[4] = x3; cp[5] = y3;
                    m->px = x3; m->py = y3;
                } else {
                    if (m->ncurvas) vaciar_curvas_pend(m);
                    curva(m, x1, y1, x2, y2, x3, y3);
                }
            }
            break;
        case C_CERRAR:
            if (m->ncurvas) vaciar_curvas_pend(m);
            if (m->subs.n) {
                m->subs.v[m->subs.n - 1].cerrado = 1;
                m->px = m->ix;
                m->py = m->iy;
                m->abierto = 0;
            }
            break;
        case C_PINTAR: {
            int modo = (int)a[0];
            if (m->ncurvas) {
                if (modo == 0) m->ncurvas = 0;  // `n` (descartar camino tras W n): no aplanar nunca
                else vaciar_curvas_pend(m);
            }
            if (m->subs.n && m->pts.n / 2 < MAX_CAMINO) {
                Sub fin = {(int)(m->pts.n / 2), 0, 0};
                vec_push(m->subs, fin);
                m->subs.n--;
                if (modo & P_RELLENA) {
                    if (e->patron >= 0) {
                        Obj *pat = m->rec[e->patron].obj;
                        if (!rellenar_patron(m, pat, (modo & P_PAR_IMPAR) != 0, e->alfa_rell))
                            m->motivo = "relleno con patrón";
                    } else
                        rellenar(m, (modo & P_PAR_IMPAR) != 0);
                }
                if ((modo & P_TRAZA) && !m->motivo) {
                    // También recoger trazos de longitud cero si no llegaron fundidos (p. ej. separados por borde de lote).
                    if (!(modo & P_RELLENA) && m->subs.n == 1 && m->subs.v[0].rect == 0 &&
                        m->pts.n == 4 && m->pts.v[0] == m->pts.v[2] && m->pts.v[1] == m->pts.v[3]) {
                        punto_cero(m, m->px, m->py);
                    } else {
                        if (m->puntos.activo) puntos_revelar(m);
                        trazar(m, (modo & P_CIERRA) != 0);
                    }
                }
            } else if (m->subs.n)
                m->motivo = "camino desmesurado";
            m->pts.n = m->subs.n = m->exactos.n = 0;
            m->con_exactos = 1;
            m->abierto = 0;
            break;
        }
        case C_RELLENO:
            e->rell[0] = (float)fmin(1, fmax(0, a[0]));
            e->rell[1] = (float)fmin(1, fmax(0, a[1]));
            e->rell[2] = (float)fmin(1, fmax(0, a[2]));
            e->patron = -1;
            break;
        case C_TRAZO:
            e->traz[0] = (float)fmin(1, fmax(0, a[0]));
            e->traz[1] = (float)fmin(1, fmax(0, a[1]));
            e->traz[2] = (float)fmin(1, fmax(0, a[2]));
            break;
        case C_PATRON: e->patron = (int)a[0]; break;
        case C_ANCHO: e->ancho = a[0]; break;
        case C_REMATE: e->remate = (int)a[0]; break;
        case C_UNION: e->union_ = (int)a[0]; break;
        case C_INGLETE: e->inglete = a[0]; break;
        case C_GUIONES: {
            int ng = (int)a[0];
            e->fase = a[1];
            e->nguiones = 0;
            double suma = 0;
            for (int k = 0; k < ng; k++) {
                e->guiones[k] = a[2 + k];
                suma += a[2 + k];
                if (a[2 + k] < 0) suma = -INFINITY;
            }
            if (ng && suma > 0) e->nguiones = ng;
            a += 2 + ng;
            continue;
        }
        case C_GUARDAR:
            if (m->npila == 64) m->motivo = "demasiados q anidados";
            else m->pila[m->npila++] = *e;
            break;
        case C_PUNTO:
            if (m->subs.n) {
                // Había un camino abierto antes: ejecutar como m l S normal.
                nuevo_sub(m, 0);
                punto_dev(m, a[0], a[1]);
                punto_dev(m, a[0], a[1]);
                m->px = m->ix = a[0];
                m->py = m->iy = a[1];
                Sub fin = {(int)(m->pts.n / 2), 0, 0};
                vec_push(m->subs, fin);
                m->subs.n--;
                if (m->puntos.activo) puntos_revelar(m);
                trazar(m, 0);
                m->pts.n = m->subs.n = m->exactos.n = 0;
                m->con_exactos = 1;
                m->abierto = 0;
            } else {
                m->px = m->ix = a[0];
                m->py = m->iy = a[1];
                punto_cero(m, a[0], a[1]);
            }
            break;
        case C_RESTAURAR:
            if (m->rec_msk.activo && m->npila <= m->rec_msk.npila_ini) rec_vaciar(m);
            if (m->npila) *e = m->pila[--m->npila];
            break;
        case C_MATRIZ:
            if (m->subs.n) m->motivo = "cm a mitad de un camino";
            e->ctm = mat_mul((Mat){a[0], a[1], a[2], a[3], a[4], a[5]}, e->ctm);
            e->escala = mat_escala(e->ctm);
            break;
        case C_RECORTE: {
            if (m->puntos.activo) puntos_revelar(m);
            rec_aplicar(m, (int)a[0]);
            break;
        }
        case C_TEXTO_INI:
            m->tm = m->tlm = MAT_ID;
            m->en_texto = 1;
            break;
        case C_TEXTO_FIN: m->en_texto = 0; break;
        case C_FUENTE:
            if (e->fuente != (int)a[0]) {
                e->fuente = (int)a[0];
                e->fuente_ptr = NULL;
            }
            e->cuerpo = a[1];
            break;
        case C_TD_INTERLINEA: e->tl = -a[1];  // y sigue como Td
        // fallthrough
        case C_TD:
            m->tlm = mat_mul((Mat){1, 0, 0, 1, a[0], a[1]}, m->tlm);
            m->tm = m->tlm;
            break;
        case C_TM:
            m->tm = m->tlm = (Mat){a[0], a[1], a[2], a[3], a[4], a[5]};
            break;
        case C_T_SALTO:
            m->tlm = mat_mul((Mat){1, 0, 0, 1, 0, -e->tl}, m->tlm);
            m->tm = m->tlm;
            break;
        case C_TC: e->tc = a[0]; break;
        case C_TW: e->tw = a[0]; break;
        case C_TZ: e->tz = a[0]; break;
        case C_TL: e->tl = a[0]; break;
        case C_TS: e->ts = a[0]; break;
        case C_TR: e->tr = (int)a[0]; break;
        case C_CADENA: mostrar(m, c, a[0], a[1]); break;
        case C_AJUSTE:
            m->tm = mat_mul((Mat){1, 0, 0, 1, -a[0] / 1000 * e->cuerpo * e->tz / 100, 0}, m->tm);
            break;
        case C_ESTADO_EXT:
            if (!estado_ext(m, m->rec[(int)a[0]].obj)) m->motivo = "ExtGState con mezcla, máscara u otra cosa no admitida";
            break;
        case C_SOMBRA: {
            Obj *sh = m->rec[(int)a[0]].obj;
            if (!es_dic(sh) || !sh->dic.num || sombra_admitida(m->d, sh) < 2) m->motivo = "sombreado";
            else {
                m->texturas++;
                Textura t;
                if (!m->contar) {
                    if (!sombra_dibujar(m->d, sh, e->ctm, 0, 0, m->lienzo.w, m->lienzo.h, &t)) m->motivo = "sombreado";
                    else textura_pantalla(m, &t, e->alfa_rell);
                }
            }
            break;
        }
        case C_OBJETO: {
            // Imagen grande alineada con los píxeles, o Form XObject sencillo (cacheado entre páginas).
            Obj *o = m->rec[(int)a[0]].obj;
            Mat c2 = e->ctm;
            if (es_flujo(o) && es_nombre(dic_get(m->d, o, "Subtype"), "Form")) {
                int fx0 = 0, fy0 = 0;
                Textura ft = {0};
                if (!forma_motor_obtener(m, o, c2, &fx0, &fy0, &ft)) m->motivo = "XObject";
                else if (!m->contar) textura_en(m, &ft, fx0, fy0, e->alfa_rell, 1);
                break;
            }
            int ix0 = (int)llround(c2.e), iy0 = (int)llround(c2.f + c2.d);
            int iw = (int)llround(c2.a), ih = (int)llround(-c2.d);
            int alineada_img = c2.b == 0 && c2.c == 0 && c2.a > 0 && c2.d < 0 &&
                               fabs(c2.e - ix0) < 1e-2 && fabs((c2.f + c2.d) - iy0) < 1e-2 &&
                               fabs(c2.a - iw) < 1e-2 && fabs(-c2.d - ih) < 1e-2 &&
                               iw >= 1 && ih >= 1 && ix0 >= 0 && iy0 >= 0 &&
                               ix0 + iw <= m->lienzo.w && iy0 + ih <= m->lienzo.h;
            if (!alineada_img || !es_flujo(o) || !es_nombre(dic_get(m->d, o, "Subtype"), "Image") || !imagen_admitida(m->d, o) ||
                num(dic_get(m->d, o, "Width"), 0) < iw || num(dic_get(m->d, o, "Height"), 0) < ih)
                m->motivo = "XObject";
            else {
                m->texturas++;
                Textura t;
                if (!m->contar) {
                    if (!imagen_reducir(m->d, o, iw, ih, &t)) m->motivo = "imagen";
                    else textura_en(m, &t, ix0, iy0, e->alfa_rell, 0);
                }
            }
            break;
        }
        default: m->motivo = "código desconocido";
        }
        a += NARGS[op];
    }
    return !m->motivo;
}

// --------------------------------------------------------------------------------- lectura por lotes

// Las fronteras entre tramos caen en cualquier sitio. Para traducirlos a la vez, cada tramo empieza en su
// primer «punto limpio»: detrás de algo con pinta de operador (de una a tres letras, tras un blanco o el cierre
// de un operando) y delante de un salto de línea o, si no hay ninguno, de un blanco. Lo anterior es del tramo
// previo. Es una apuesta, no una garantía (puede ser texto de una cadena, o datos de una imagen en línea);
// por eso luego se comprueba que cada tramo acaba justo donde empieza el siguiente y sin nada a medias, y si
// no cuadra el lote se traduce de corrido.
static int fuera_de_cadena(const uint8_t *p, size_t i, size_t n) {
    // Dentro de una cadena, el primer paréntesis que aparece es el que la cierra.
    size_t tope = MIN(n, i + 512);
    for (size_t k = i; k < tope; k++) {
        if (p[k] == '\\') {
            k++;
            continue;
        }
        if (p[k] == '(') return 1;
        if (p[k] == ')') return 0;
    }
    return 1;
}

static size_t punto_limpio(const uint8_t *p, size_t n) {
    size_t tope = MIN(n, (size_t)60000), blanco = 0;
    for (size_t i = 2; i < tope; i++) {
        int c = p[i], salto = c == '\n' || c == '\r';
        if (!salto && (blanco || (c != ' ' && c != '\t'))) continue;
        size_t j = i;
        while (j > 0 && i - j < 4) {
            int a = p[j - 1];
            if (!((a >= 'a' && a <= 'z') || (a >= 'A' && a <= 'Z') || a == '*' || a == '\'' || a == '"')) break;
            j--;
        }
        if (j == i || i - j > 3 || j == 0) continue;
        int antes = p[j - 1];
        if (!es_blanco(antes) && antes != ')' && antes != ']' && antes != '>') continue;
        if (!fuera_de_cadena(p, i, n)) continue;
        if (salto) return i;
        blanco = i;
    }
    return blanco;
}

// Con más primitivas pendientes que esto se rasteriza al acabar una parte, sin esperar al final.
enum { PRIM_PARTE = 6 << 20 };

// Etapa en paralelo: cada parte del contenido se traduce desde su punto limpio hasta su último operador
// completo. Lo de antes del punto limpio, junto con lo que dejó sin traducir la parte anterior, es la costura.
static void mapa_contenido(void *ctx, const Parte *p) {
    Motor *m = ctx;
    double t0 = reloj();
    Codigo *c = m->cod + p->ranura;
    size_t s = punto_limpio(p->datos, p->n);
    m->sinc[p->ranura] = s;
    if (s) traducir(m, c, p->datos + s, p->n - s, 0);
    m->t_parte[p->ranura] = reloj() - t0;
}

static int guardar_resto(Motor *m, const Codigo *u) {
    m->nresto = u->n - u->consumido;
    if (m->nresto > ((size_t)64 << 20)) return (m->motivo = "operando desmesurado") != NULL;
    if (m->nresto > m->cresto) m->resto = xrealloc(m->resto, m->cresto = m->nresto * 2 + 64);
    memcpy(m->resto, u->texto + u->consumido, m->nresto);
    return 0;
}

// Etapa en serie: se traduce la costura, se comprueba la apuesta y se interpreta todo en orden.
static int orden_contenido(void *ctx, const Parte *p) {
    Motor *m = ctx;
    double t0 = reloj();
    Codigo *c = m->cod + p->ranura, *u = m->cod + FLUJO_RANURAS;
    size_t s = m->sinc[p->ranura];
    m->t_traducir += m->t_parte[p->ranura];
    int partido = s > 0;
    if (partido) {
        size_t nc = m->nresto + s;
        if (nc + 64 > m->ccabeza) m->cabeza = xrealloc(m->cabeza, m->ccabeza = nc * 2 + 64);
        memcpy(m->cabeza, m->resto, m->nresto);
        memcpy(m->cabeza + m->nresto, p->datos, s);
        traducir(m, u, m->cabeza, nc, 1);
        // La costura debe terminar limpia justo en su final, y nadie debe haber tropezado con nada raro, que
        // aquí lo más probable es que venga de haber empezado donde no era.
        if (u->motivo || !u->limpio || c->motivo) partido = 0;
        for (size_t k = u->consumido; k < u->n && partido; k++)
            if (!es_blanco(u->texto[k])) partido = 0;
    }
    if (!partido) {
        // De corrido: lo pendiente y la parte entera, seguidos. Lo que aquí no se entienda, no se entiende.
        m->sin_partir++;
        size_t total = m->nresto + p->n;
        if (total + 64 > m->ccabeza) m->cabeza = xrealloc(m->cabeza, m->ccabeza = total * 2 + 64);
        memcpy(m->cabeza, m->resto, m->nresto);
        memcpy(m->cabeza + m->nresto, p->datos, p->n);
        traducir(m, u, m->cabeza, total, 0);
        if (u->motivo) return (m->motivo = u->motivo) != NULL;
    }
    m->t_traducir += reloj() - t0;
    t0 = reloj();
    if (!interpretar(m, u)) return 1;
    if (partido && !interpretar(m, c)) return 1;
    m->t_interpretar += reloj() - t0;
    // Lo que queda sin consumir, para la parte siguiente.
    if (guardar_resto(m, partido ? c : u)) return 1;
    if (!m->contar && m->prim.bytes > PRIM_PARTE) rasterizar(m);
    return 0;
}

static void liberar(Motor *m) {
    for (int i = 0; i < m->ncod; i++) {
        free(m->cod[i].ops.v);
        free(m->cod[i].args.v);
    }
    free(m->cod);
    free(m->resto);
    free(m->cabeza);
    free(m->rec);
    free(m->pts.v);
    free(m->subs.v);
    free(m->tmp.v);
    free(m->exactos.v);
    for (int b = 0; b < m->prim.nfranjas; b++) free(m->prim.franja[b].v);
    free(m->prim.franja);
    free(m->prim.largas.v);
    for (size_t i = 0; i < m->tex.n; i++)
        if (!m->tex.v[i].prestada) free(m->tex.v[i].t.px);
    free(m->tex.v);
    free(m->rec_msk.mask);
    free(m->rec_msk.acc);
    free(m->rec_msk.cov);
    free(m->rec_msk.rx0);
    free(m->rec_msk.rx1);
    free(m->puntos.v.v);
    free(m->puntos.mask);
}

enum { TAM_STREAMING = 1 << 20 };

// /Contents es un solo programa. El tamaño es el de todas las partes juntas,
// pero cada una debe admitir descompresión por lotes.
static int admite_lotes(Doc *d, Obj *cont, int n) {
    int64_t faltan = TAM_STREAMING;
    for (int i = 0; i < n; i++) {
        int64_t pos, len;
        Obj *parte = es_lista(cont) ? lista_get(d, cont, i) : cont;
        if (flujo_info(d, parte, &pos, &len) == FILTRO_OTRO) return 0;
        if (faltan > 0) faltan -= len;
    }
    return faltan <= 0;
}

typedef struct {
    Lienzo *l;
    uint8_t *rgb;
} Final;
static void tarea_final(void *datos, size_t y) {
    Final *f = datos;
    const float *p = f->l->px + y * (size_t)f->l->w * 3;
    uint8_t *q = f->rgb + y * (size_t)f->l->w * 3;
    a_bytes(p, q, 3 * (size_t)f->l->w);
}
static void tarea_blanco(void *datos, size_t y) {
    Lienzo *l = datos;
    float *p = l->px + y * (size_t)l->w * 3;
    for (int i = 0; i < 3 * l->w; i++) p[i] = 1;
}

int motor_dibujar(Doc *d, Puente *puente, const Pagina *pg, const Geo *g, Imagen *out) {
    // Lo que esta ruta no mira: anotaciones y capas opcionales.
    if (dic_crudo(pg->pagina, "Annots") || dic_crudo(dic_get(d, doc_trailer(d), "Root"), "OCProperties")) return 0;
    Obj *cont = dic_get(d, pg->pagina, "Contents");
    if (!cont) return 0;
    int n = es_lista(cont) ? cont->lista.n : 1;

    Motor m = {.d = d, .puente = puente, .pagina = pg, .geo = g};
    m.crec = 256;
    m.rec = xcalloc((size_t)m.crec, sizeof(Recurso));
    m.lienzo.w = g->w;
    m.lienzo.h = g->h;
    m.prim.nfranjas = (g->h + ALTO_FRANJA - 1) / ALTO_FRANJA;
    m.prim.franja = xcalloc((size_t)m.prim.nfranjas, sizeof *m.prim.franja);
    int hecho = 0;
    double t0 = reloj();
    if (!admite_lotes(d, cont, n)) {
        // Contenido pequeño: en memoria. Primero se tantea sin pintar, y solo si la página es de las que esta
        // ruta dibuja mejor (o de las que MuPDF no acaba) se pinta de verdad.
        VEC(uint8_t) todo = {0};
        int ok = 1;
        for (int i = 0; i < n && ok; i++) {
            size_t k;
            uint8_t *trozo = flujo_datos(d, es_lista(cont) ? lista_get(d, cont, i) : cont, &k, (size_t)64 << 20);
            if (!trozo) ok = 0;
            else {
                vec_hueco(todo, k + 1);
                memcpy(todo.v + todo.n, trozo, k);
                todo.n += k;
                todo.v[todo.n++] = '\n';
                free(trozo);
            }
        }
        if (ok && todo.n) {
            m.cod = xcalloc(1, sizeof(Codigo));
            m.ncod = 1;
            traducir(&m, m.cod, todo.v, todo.n, 1);
            if (!m.cod[0].motivo && m.cod[0].limpio) {
                m.contar = 1;
                estado_inicial(&m);
                int pesada = interpretar(&m, m.cod) && (m.finos >= 512 || m.guiones_est >= 20000 || m.segmentos >= 400000 || m.texturas > 0);
                if (pesada) {
                    // Una sola pasada: sin lienzo completo, cada tira va directa a la imagen final.
                    m.contar = 0;
                    m.tiras = m.segmentos < 4e6 && m.finos < 4096 && m.recortes == 0;
                    m.segmentos = m.finos = m.guiones_est = m.texturas = 0;
                    m.recortes = 0;
                    if (m.tiras)
                        m.salida = xmalloc((size_t)g->w * (size_t)g->h * 3);
                    else {
                        m.lienzo.px = xmalloc(sizeof(float) * 3 * (size_t)g->w * (size_t)g->h);
                        paralelo((size_t)g->h, &m.lienzo, tarea_blanco);
                    }
                    estado_inicial(&m);
                    hecho = interpretar(&m, m.cod);
                    if (hecho) {
                        puntos_revelar(&m);
                        rec_vaciar(&m);
                        rasterizar(&m);
                    }
                }
            } else if (m.cod[0].motivo)
                m.motivo = m.cod[0].motivo;
        }
        free(todo.v);
    } else {
        m.lienzo.px = xmalloc(sizeof(float) * 3 * (size_t)g->w * (size_t)g->h);
        paralelo((size_t)g->h, &m.lienzo, tarea_blanco);
        estado_inicial(&m);
        // QUIJOTE_TROZO (bytes de entrada por tramo) existe para las pruebas: con tramos diminutos las fronteras
        // caen en todas partes, también en mitad de un operador.
        const char *e = getenv("QUIJOTE_TROZO");
        long trozo = e ? atol(e) : 0;
        FlujoCfg cfg = {.fd = doc_fd(d), .trozo = trozo >= 256 ? (size_t)trozo : 96 * 1024,
                        .mapa = mapa_contenido, .orden = orden_contenido, .ctx = &m};
        m.ncod = FLUJO_RANURAS + 1;
        m.cod = xcalloc((size_t)m.ncod, sizeof(Codigo));
        int r = 0;
        for (int i = 0; i < n && !r && !m.motivo; i++) {
            Obj *parte = es_lista(cont) ? lista_get(d, cont, i) : cont;
            cfg.flate = flujo_info(d, parte, &cfg.pos, &cfg.len) == FILTRO_FLATE;
            // Como en la ruta en memoria, separar los tokens sin reiniciar la pila gráfica,
            // el camino ni los operandos pendientes de la última instrucción.
            if (i && m.nresto) {
                if (m.nresto == m.cresto) m.resto = xrealloc(m.resto, m.cresto += 64);
                m.resto[m.nresto++] = '\n';
            }
            r = flujo_tuberia(&cfg);
        }
        if (r == 0 && !m.motivo) {
            // Lo pendiente al final: el último operador si no llevaba nada detrás, o blancos.
            traducir(&m, m.cod, m.resto, m.nresto, 1);
            if (m.cod[0].motivo)
                m.motivo = m.cod[0].motivo;
            else if (!m.cod[0].limpio)
                m.motivo = "contenido cortado";
            else if (interpretar(&m, m.cod)) {
                puntos_revelar(&m);
                rec_vaciar(&m);
                rasterizar(&m);
                hecho = 1;
            }
        }
        if (m.sin_partir) traza("ruta vectorial: %d tramos traducidos de corrido (su frontera no cuadraba)", m.sin_partir);
    }
    if (hecho) {
        out->w = g->w;
        out->h = g->h;
        if (m.tiras) {
            out->rgb = m.salida;
            m.salida = NULL;
        } else {
            out->rgb = xmalloc((size_t)g->w * (size_t)g->h * 3);
            Final f = {&m.lienzo, out->rgb};
            paralelo((size_t)g->h, &f, tarea_final);
        }
        traza("ruta vectorial: %.1f ms (traducir %.1f, interpretar %.1f, pintar %.1f); %.3g segmentos, %.3g figuras finas, "
              "%.3g guiones", (reloj() - t0) * 1e3, m.t_traducir * 1e3, m.t_interpretar * 1e3, m.t_pintar * 1e3,
              m.segmentos, m.finos, m.guiones_est);
    } else if (m.motivo)
        traza("ruta vectorial descartada: %s", m.motivo);
    free(m.lienzo.px);
    free(m.salida);
    liberar(&m);
    return hecho;
}
