// Árbol de páginas (7.7.3): búsqueda de la página n con sus atributos heredados.
//
// El recorrido normal baja por /Kids guiándose por /Count y carga solo los nodos del camino. En un árbol
// degenerado (un nodo por página, repartidos al azar en object streams) ese camino tiene tantos nodos como
// páginas: al detectarlo se construye en paralelo un índice compacto de todos los nodos /Pages que hay en
// object streams, y el recorrido pasa a hacerse sobre el índice, sin materializar ningún objeto.
//
// Cada hilo examina object streams enteros con sus propios búferes: los descomprime, lee la tabla de
// posiciones y busca la clave /Kids en el texto. Un diccionario de nodo corriente (claves y valores sencillos)
// lo lee un analizador mínimo que no crea objetos; ante cualquier otra cosa se usa el general. Después cada
// hijo se cambia por la posición de su registro, de modo que bajar un nivel es una sola lectura de memoria.
#include "pdf.h"
#include "inflar.h"
#include <stdatomic.h>
#include <unistd.h>

enum { H_MEDIABOX = 1, H_CROPBOX = 2, H_ROTATE = 4, H_RESOURCES = 8 };
// Si localizar una página obliga a decodificar más object streams que esto, se indexa el árbol entero.
enum { UMBRAL_INDICE = 12 };
// Registro de un nodo en el índice: número de objeto, cuenta, (herencia << 24 | hijos) y los hijos. Cada hijo
// es la posición del registro de otro nodo (con HIJO_NODO), el número de objeto de una página que vive en un
// object stream examinado, o algo que no se pudo clasificar (con HIJO_DUDOSO).
enum { R_NUM, R_CUENTA, R_HIJOS, R_CAB };
#define HIJO_NODO 0x80000000u
#define HIJO_DUDOSO 0x40000000u
#define HIJO_VALOR 0x3FFFFFFFu

typedef struct {
    uint32_t *pozo;
    size_t npozo;
    uint32_t raiz;  // posición + 1 del registro de la raíz del árbol; 0 si no está en el índice
} Indice;

void **doc_indice(Doc *d, void (*liberar)(void *));

static void liberar_indice(void *p) {
    Indice *x = p;
    free(x->pozo);
    free(x);
}

static int herencia(const Obj *nodo) {
    return (dic_crudo(nodo, "MediaBox") ? H_MEDIABOX : 0) | (dic_crudo(nodo, "CropBox") ? H_CROPBOX : 0) |
           (dic_crudo(nodo, "Rotate") ? H_ROTATE : 0) | (dic_crudo(nodo, "Resources") ? H_RESOURCES : 0);
}

static int es_nodo(const Obj *o) {
    return es_dic(o) && (es_nombre(dic_crudo(o, "Type"), "Pages") || (!dic_crudo(o, "Type") && dic_crudo(o, "Kids")));
}

typedef VEC(uint32_t) Registros;

typedef struct {
    Doc *d;
    int nx, hilos;
    int *flujos;             // números de objeto de los object streams
    size_t n;
    atomic_size_t sig;       // siguiente por examinar
    Registros *reg;          // registros encontrados en cada uno
    uint8_t *estado;         // 1 hecho, 2 habría que repetirlo en serie, 3 inservible
    _Atomic uint8_t *visto;  // por número de objeto: es un object stream ya apuntado (luego: examinado con éxito)
    Registros *listas;       // object streams que encuentra cada hilo al recorrer la xref
    // Montaje.
    uint32_t *pos_reg;       // por número de objeto: posición + 1 de su registro en el pozo
    uint32_t *pozo;
    size_t *base;            // posición en el pozo de los registros de cada object stream
} Barrido;

// Búferes de un hilo, que se reutilizan de un object stream al siguiente.
typedef struct {
    uint8_t *ent, *sal;
    size_t cent, csal;
    uint32_t *nums, *pos, *cand;
    size_t ctabla, ccand;
    Arena a;
} Mesa;

// --------------------------------------------------------------------------------- nodos, sin crear objetos

// Clase de cada byte: 1 blanco, 2 otro delimitador.
static const uint8_t CLASE[256] = {[0] = 1,   ['\t'] = 1, ['\n'] = 1, ['\f'] = 1, ['\r'] = 1, [' '] = 1, ['('] = 2, [')'] = 2, ['<'] = 2,
                                   ['>'] = 2, ['['] = 2,  [']'] = 2,  ['{'] = 2,  ['}'] = 2,  ['/'] = 2, ['%'] = 2};
static inline int blanco(int c) { return CLASE[(uint8_t)c] == 1; }
static inline int delimita(int c) { return CLASE[(uint8_t)c] != 0; }

// Entero sin signo escrito solo con cifras y seguido de un delimitador. 0 si no lo es (o es desmesurado).
static inline int entero(const uint8_t **pp, const uint8_t *fin, uint32_t *v) {
    const uint8_t *p = *pp;
    uint64_t n = 0;
    while (p < fin && (unsigned)(*p - '0') < 10 && p - *pp < 10) n = n * 10 + (unsigned)(*p++ - '0');
    if (p == *pp || n > 0x7FFFFFFF || (p < fin && !delimita(*p))) return 0;
    *v = (uint32_t)n;
    *pp = p;
    return 1;
}

static inline const uint8_t *tras_blancos(const uint8_t *p, const uint8_t *fin) {
    while (p < fin && blanco(*p)) p++;
    return p;
}

// Salta un valor sencillo: nombre, número, referencia, booleano, null, o una lista o un diccionario formados
// por valores sencillos. NULL si no lo es (cadenas, comentarios, escapes...): que decida el analizador general.
static const uint8_t *saltar_valor(const uint8_t *p, const uint8_t *fin, int prof) {
    if (p >= fin || prof > 8) return NULL;
    int c = *p;
    if (c == '/') {
        for (p++; p < fin && !delimita(*p); p++)
            if (*p == '#') return NULL;
        return p;
    }
    if ((unsigned)(c - '0') < 10 || c == '-' || c == '.') {
        // Número; si son dos enteros y una R, referencia.
        const uint8_t *q = p;
        uint32_t a, b;
        if (entero(&q, fin, &a)) {
            const uint8_t *r = tras_blancos(q, fin);
            if (entero(&r, fin, &b)) {
                r = tras_blancos(r, fin);
                if (r < fin && *r == 'R' && (r + 1 >= fin || delimita(r[1]))) return r + 1;
            }
            return q;
        }
        if (c == '-') p++;
        int cifras = 0, puntos = 0;
        for (; p < fin && ((unsigned)(*p - '0') < 10 || *p == '.'); p++) {
            cifras += *p != '.';
            puntos += *p == '.';
        }
        return cifras && puntos <= 1 && cifras <= 15 && (p >= fin || delimita(*p)) ? p : NULL;
    }
    if (c == '[') {
        for (p = tras_blancos(p + 1, fin); p < fin && *p != ']'; p = tras_blancos(p, fin))
            if (!(p = saltar_valor(p, fin, prof + 1))) return NULL;
        return p < fin ? p + 1 : NULL;
    }
    if (c == '<' && p + 1 < fin && p[1] == '<') {
        for (p = tras_blancos(p + 2, fin);; p = tras_blancos(p, fin)) {
            if (p + 1 >= fin) return NULL;
            if (p[0] == '>' && p[1] == '>') return p + 2;
            if (*p != '/' || !(p = saltar_valor(p, fin, prof + 1))) return NULL;  // la clave
            p = tras_blancos(p, fin);
            if (!(p = saltar_valor(p, fin, prof + 1))) return NULL;
        }
    }
    static const char *const palabras[3] = {"true", "false", "null"};
    for (int i = 0; i < 3; i++) {
        size_t n = strlen(palabras[i]);
        if ((size_t)(fin - p) >= n && !memcmp(p, palabras[i], n) && (p + n >= fin || delimita(p[n]))) return p + n;
    }
    return NULL;
}

// Lee un diccionario de nodo corriente y añade su registro. Devuelve 1 si era un nodo (registro añadido), 0 si
// es un diccionario que no lo es y -1 si lleva algo fuera de lo corriente.
static int nodo_sencillo(const uint8_t *p, const uint8_t *fin, uint32_t num, Registros *reg) {
    enum { V_TYPE = 1, V_KIDS = 2, V_COUNT = 4 };
    p = tras_blancos(p, fin);
    if (fin - p < 2 || p[0] != '<' || p[1] != '<') return -1;
    int vistas = 0, es_pages = 0, her = 0;
    uint32_t cuenta = 0, hijos = 0;
    size_t ini = reg->n;
    vec_hueco(*reg, R_CAB);
    reg->n += R_CAB;
    for (p = tras_blancos(p + 2, fin);; p = tras_blancos(p, fin)) {
        if (p + 1 >= fin) goto raro;
        if (p[0] == '>' && p[1] == '>') break;
        if (*p != '/') goto raro;
        const uint8_t *k = p + 1;
        for (p = k; p < fin && !delimita(*p); p++)
            if (*p == '#') goto raro;
        size_t nk = (size_t)(p - k);
        p = tras_blancos(p, fin);
#define CLAVE(s) (nk == sizeof(s) - 1 && !memcmp(k, s, sizeof(s) - 1))
        if (CLAVE("Kids")) {
            if ((vistas & V_KIDS) || p >= fin || *p != '[') goto raro;
            vistas |= V_KIDS;
            for (p = tras_blancos(p + 1, fin); p < fin && *p != ']'; p = tras_blancos(p + 1, fin)) {
                uint32_t a, b;
                if (!entero(&p, fin, &a)) goto raro;
                p = tras_blancos(p, fin);
                if (!entero(&p, fin, &b)) goto raro;
                p = tras_blancos(p, fin);
                if (p >= fin || *p != 'R' || (p + 1 < fin && !delimita(p[1]))) goto raro;
                vec_push(*reg, a);
                hijos++;
            }
            if (p >= fin || hijos >= (1 << 24)) goto raro;
            p++;
        } else if (CLAVE("Count")) {
            const uint8_t *q = p;
            // Si detrás viniera otro entero y una R sería una referencia: eso, al analizador general.
            if ((vistas & V_COUNT) || !entero(&q, fin, &cuenta) || saltar_valor(p, fin, 0) != q) goto raro;
            vistas |= V_COUNT;
            p = q;
        } else if (CLAVE("Type")) {
            if ((vistas & V_TYPE) || p >= fin || *p != '/') goto raro;
            vistas |= V_TYPE;
            const uint8_t *v = p + 1;
            if (!(p = saltar_valor(p, fin, 0))) goto raro;
            es_pages = p - v == 5 && !memcmp(v, "Pages", 5);
        } else {
            int h = CLAVE("MediaBox") ? H_MEDIABOX : CLAVE("CropBox") ? H_CROPBOX : CLAVE("Rotate") ? H_ROTATE : CLAVE("Resources") ? H_RESOURCES : 0;
            if (her & h) goto raro;
            her |= h;
            if (!(p = saltar_valor(p, fin, 0))) goto raro;
        }
#undef CLAVE
    }
    // Como es_nodo: /Type /Pages, o sin /Type y con /Kids. Y hace falta la lista de hijos.
    if (!(vistas & V_KIDS) || ((vistas & V_TYPE) && !es_pages)) {
        reg->n = ini;
        return 0;
    }
    if (!(vistas & V_COUNT)) goto raro;
    reg->v[ini + R_NUM] = num;
    reg->v[ini + R_CUENTA] = cuenta;
    reg->v[ini + R_HIJOS] = (uint32_t)her << 24 | hijos;
    return 1;
raro:
    reg->n = ini;
    return -1;
}

// Lo mismo con el analizador general. Devuelve 0 si el nodo es inservible para el índice.
static int nodo_general(const uint8_t *p, const uint8_t *fin, uint32_t num, Registros *reg, Arena *a) {
    arena_vaciar(a);
    Lex lx = {p, fin, a, 0};
    Obj *nodo = leer_objeto(&lx);
    Obj *hijos = dic_crudo(nodo, "Kids"), *cuenta = dic_crudo(nodo, "Count");
    if (!es_nodo(nodo)) return 1;
    if (!es_lista(hijos)) return 0;
    if (!cuenta || cuenta->tipo != T_ENT || cuenta->i < 0 || cuenta->i > 0x7FFFFFFF || hijos->lista.n >= (1 << 24)) return 0;
    for (int h = 0; h < hijos->lista.n; h++)
        if (hijos->lista.v[h]->tipo != T_REF) return 0;
    vec_push(*reg, num);
    vec_push(*reg, (uint32_t)cuenta->i);
    vec_push(*reg, (uint32_t)herencia(nodo) << 24 | (uint32_t)hijos->lista.n);
    for (int h = 0; h < hijos->lista.n; h++) vec_push(*reg, (uint32_t)hijos->lista.v[h]->ref.num);
    return 1;
}

// --------------------------------------------------------------------------------- barrido de un object stream

// ¿Hay alguna referencia dentro del objeto? Resolverla exigiría la caché compartida del documento.
static int con_referencias(const Obj *o, int prof) {
    if (!o || prof > 16) return o != NULL;
    if (o->tipo == T_REF) return 1;
    if (o->tipo == T_LISTA)
        for (int i = 0; i < o->lista.n; i++)
            if (con_referencias(o->lista.v[i], prof + 1)) return 1;
    if (o->tipo == T_DIC)
        for (int i = 0; i < o->dic.n; i++)
            if (con_referencias(o->dic.v[i].valor, prof + 1)) return 1;
    return 0;
}

// Datos decodificados del object stream en el búfer del hilo. Con un único FlateDecode, que es lo normal, sin
// reservar nada; con otros filtros, por el camino general. 0 si no se puede.
static int datos_del_flujo(Doc *d, Obj *o, Mesa *m, const uint8_t **datos, size_t *n) {
    int64_t pos, len;
    if (flujo_info(d, o, &pos, &len) == FILTRO_FLATE && len < ((int64_t)1 << 28)) {
        if ((size_t)len + INFLAR_RELLENO > m->cent) {
            free(m->ent);
            m->ent = xmalloc(m->cent = (size_t)len * 2 + INFLAR_RELLENO + 4096);
        }
        if (len && pread(doc_fd(d), m->ent, (size_t)len, pos) != (ssize_t)len) return 0;
        memset(m->ent + len, 0, INFLAR_RELLENO);
        if (!m->csal) m->sal = xmalloc(m->csal = MAX((size_t)len * 6, (size_t)1 << 16) + INFLAR_COLA + 1);
        for (int zlib = 1; zlib >= 0; zlib--) {  // con cabecera de zlib y, si no vale, Deflate crudo
            for (;;) {
                ptrdiff_t r = inflar_bloque(m->ent, (size_t)len, m->sal, m->csal, zlib);
                if (r >= 0) {
                    *datos = m->sal;
                    *n = (size_t)r;
                    return 1;
                }
                if (r != -2 || m->csal > ((size_t)1 << 30)) break;
                free(m->sal);
                m->sal = xmalloc(m->csal = m->csal * 2);
            }
        }
        return 0;
    }
    size_t k;
    uint8_t *buf = flujo_datos(d, o, &k, (size_t)1 << 30);
    if (!buf) return 0;
    free(m->sal);
    m->sal = buf;
    m->csal = k;
    *datos = buf;
    *n = k;
    return 1;
}

// Mira si el objeto j del object stream es un nodo y apunta su registro. Devuelve 0 si deja el stream inservible.
static int mirar_objeto(Barrido *b, int num, const Mesa *m, size_t j, const uint8_t *cab, const uint8_t *fin, int sencillo,
                        Registros *reg, Arena *a) {
    int64_t donde;
    int indice;
    if (m->pos[j + 1] < m->pos[j] || doc_xref(b->d, (int)m->nums[j], &donde, &indice) != 2 || donde != num || indice != (int)j)
        return 1;
    const uint8_t *ini = cab + m->pos[j], *lim = cab + m->pos[j + 1];
    if (sencillo && nodo_sencillo(ini, lim, m->nums[j], reg) >= 0) return 1;
    return nodo_general(ini, fin, m->nums[j], reg, a);
}

// Examina un object stream: lee de verdad los objetos que pueden ser nodos del árbol (los que contienen la
// clave /Kids, o algún nombre con escapes #xx que podría ocultarla).
static void barrer(Barrido *b, size_t k, Mesa *m) {
    Doc *d = b->d;
    int num = b->flujos[k];
    int64_t pos;
    int idx;
    Registros *reg = b->reg + k;
    b->estado[k] = 3;
    arena_vaciar(&m->a);
    if (doc_xref(d, num, &pos, &idx) != 1) return;
    Obj *o = doc_objeto_en(d, num, &m->a);
    if (!es_flujo(o) || !es_nombre(dic_crudo(o, "Type"), "ObjStm")) return;
    // Con valores indirectos habría que consultar la caché compartida: sus nodos se cargarán uno a uno.
    if (con_referencias(o, 0)) {
        b->estado[k] = 2;
        return;
    }
    Obj *on = dic_crudo(o, "N"), *of = dic_crudo(o, "First");
    if (!on || on->tipo != T_ENT || !of || of->tipo != T_ENT || on->i < 0 || on->i > 10000000 || of->i < 0) return;
    const size_t primero = (size_t)of->i, cuantos = (size_t)on->i;
    const uint8_t *buf;
    size_t n;
    if (!datos_del_flujo(d, o, m, &buf, &n) || primero > n) return;
    // Tabla de pares (número, posición) del principio.
    if (cuantos + 1 > m->ctabla) {
        m->ctabla = cuantos * 2 + 16;
        m->nums = xrealloc(m->nums, sizeof(uint32_t) * m->ctabla);
        m->pos = xrealloc(m->pos, sizeof(uint32_t) * m->ctabla);
    }
    const uint8_t *p = buf, *cab = buf + primero, *fin = buf + n;
    int creciente = 1;
    for (size_t j = 0; j < cuantos; j++) {
        uint32_t par[2];
        for (int e = 0; e < 2; e++) {
            p = tras_blancos(p, cab);
            // Lo normal: unas pocas cifras y un blanco.
            const uint8_t *q = p;
            uint32_t v = 0;
            while (q < cab && (unsigned)(*q - '0') < 10 && q - p < 9) v = v * 10 + (unsigned)(*q++ - '0');
            if (q > p && q < cab && blanco(*q)) {
                par[e] = v;
                p = q;
                continue;
            }
            if (!entero(&p, cab, par + e)) {
                // Escrito de otra manera (con signo, con más cifras...): el lector general de números.
                double v;
                int ent;
                if (!leer_numero(&p, cab, &v, &ent) || !ent || (e && v < 0)) return;
                par[e] = v >= 0 && v < 2147483648.0 ? (uint32_t)v : 0x7FFFFFFF;
            }
        }
        if (primero + (size_t)par[1] > n) return;
        if (j && par[1] < m->pos[j - 1]) creciente = 0;
        m->nums[j] = par[0];
        m->pos[j] = par[1];
    }
    m->pos[cuantos] = (uint32_t)(n - primero);
    if (cuantos && m->pos[cuantos] < m->pos[cuantos - 1]) creciente = 0;
    // El objeto j ocupa desde su posición hasta la del siguiente (si las posiciones no retroceden).
    if (!creciente || memchr(cab, '#', (size_t)(fin - cab))) {
        // Posiciones desordenadas o nombres con escapes: objeto a objeto, con el analizador general.
        for (size_t j = 0; j < cuantos; j++) {
            if (m->pos[j + 1] < m->pos[j]) continue;
            const uint8_t *ini = cab + m->pos[j];
            size_t largo = m->pos[j + 1] - m->pos[j];
            if (((largo >= 5 && memmem(ini, largo, "/Kids", 5)) || memchr(ini, '#', largo)) &&
                !mirar_objeto(b, num, m, j, cab, fin, 0, reg, &m->a))
                return;
        }
    } else if (cuantos) {
        // Una sola pasada por el texto: cada «/Kids» señala un objeto que mirar. Primero se apuntan todos (y se
        // va pidiendo su entrada de la xref, que está en cualquier parte de una tabla enorme); luego se leen.
        size_t j = 0, hecho = SIZE_MAX, nc = 0;
        for (const uint8_t *q = cab; (q = memchr(q, 'K', (size_t)(fin - q))); q++) {
            if (q == cab || q[-1] != '/' || fin - q < 4 || memcmp(q, "Kids", 4)) continue;
            size_t donde = (size_t)(q - 1 - cab);
            // (Con posiciones repetidas el texto es del último objeto que empieza ahí; los anteriores están vacíos.)
            while (j + 1 < cuantos && m->pos[j + 1] <= donde) j++;
            if (donde < m->pos[j] || donde + 5 > m->pos[j + 1] || j == hecho) continue;
            hecho = j;
            if (nc == m->ccand) m->cand = xrealloc(m->cand, sizeof(uint32_t) * (m->ccand = m->ccand * 2 + 256));
            m->cand[nc++] = (uint32_t)j;
            doc_xref_avisar(d, (int)m->nums[j]);
        }
        for (size_t i = 0; i < nc; i++)
            if (!mirar_objeto(b, num, m, m->cand[i], cab, fin, 1, reg, &m->a)) return;
    }
    b->estado[k] = 1;
}

static void barrendero(void *datos, size_t hilo) {
    (void)hilo;
    Barrido *b = datos;
    Mesa m = {0};
    for (size_t k; (k = atomic_fetch_add(&b->sig, 1)) < b->n;) barrer(b, k, &m);
    free(m.ent);
    free(m.sal);
    free(m.nums);
    free(m.pos);
    free(m.cand);
    arena_liberar(&m.a);
}

// Recorre un trozo de la xref y apunta los object streams que aparecen por primera vez.
static void buscar_flujos(void *datos, size_t hilo) {
    Barrido *b = datos;
    int desde = (int)((int64_t)b->nx * (int64_t)hilo / b->hilos), hasta = (int)((int64_t)b->nx * (int64_t)(hilo + 1) / b->hilos);
    for (int i = MAX(desde, 1); i < hasta; i++) {
        int64_t a;
        int idx;
        if (doc_xref(b->d, i, &a, &idx) == 2 && a > 0 && a < b->nx && !atomic_load_explicit(&b->visto[a], memory_order_relaxed) &&
            !atomic_exchange(&b->visto[a], 1))
            vec_push(b->listas[hilo], (uint32_t)a);
    }
}

// Copia al pozo los registros de un object stream y apunta dónde queda cada nodo.
static void montar(void *datos, size_t k) {
    Barrido *b = datos;
    const Registros *r = b->reg + k;
    if (!r->n) return;
    memcpy(b->pozo + b->base[k], r->v, sizeof(uint32_t) * r->n);
    for (size_t i = 0; i < r->n; i += R_CAB + (r->v[i + R_HIJOS] & 0xFFFFFF))
        if (r->v[i + R_NUM] < (uint32_t)b->nx) b->pos_reg[r->v[i + R_NUM]] = (uint32_t)(b->base[k] + i) + 1;
}

// Cambia cada hijo por lo que es: otro nodo del índice (su posición) o una página.
static void enlazar(void *datos, size_t k) {
    Barrido *b = datos;
    uint32_t *r = b->pozo + b->base[k], *fin = r + b->reg[k].n;
    for (; r < fin; r += R_CAB + (r[R_HIJOS] & 0xFFFFFF)) {
        uint32_t hijos = r[R_HIJOS] & 0xFFFFFF;
        for (uint32_t h = 0; h < hijos; h++) {
            uint32_t hijo = r[R_CAB + h];
            int64_t a;
            int idx;
            if (hijo == 0 || hijo >= (uint32_t)b->nx || hijo > HIJO_VALOR)
                r[R_CAB + h] = HIJO_DUDOSO;
            else if (b->pos_reg[hijo])
                r[R_CAB + h] = HIJO_NODO | (b->pos_reg[hijo] - 1);
            else if (!(doc_xref(b->d, (int)hijo, &a, &idx) == 2 && atomic_load_explicit(&b->visto[a], memory_order_relaxed)))
                // No es un nodo indexado: es una página, salvo que viva fuera de los object streams examinados.
                r[R_CAB + h] = HIJO_DUDOSO | hijo;
        }
    }
}

static int por_numero(const void *a, const void *b) { return *(const int *)a < *(const int *)b ? -1 : *(const int *)a > *(const int *)b; }

static Indice *construir_indice(Doc *d) {
    double t0 = reloj();
    int nx = doc_num_objetos(d);
    Indice *x = xcalloc(1, sizeof *x);
    Barrido b = {.d = d, .nx = nx, .hilos = MAX(1, MIN(nucleos(), 64))};
    // Los object streams que hay, sacados de la xref.
    b.visto = xcalloc((size_t)nx + 1, sizeof *b.visto);
    b.listas = xcalloc((size_t)b.hilos, sizeof *b.listas);
    paralelo((size_t)b.hilos, &b, buscar_flujos);
    VEC(int) flujos = {0};
    for (int h = 0; h < b.hilos; h++) {
        for (size_t i = 0; i < b.listas[h].n; i++) vec_push(flujos, (int)b.listas[h].v[i]);
        free(b.listas[h].v);
    }
    free(b.listas);
    if (flujos.n) qsort(flujos.v, flujos.n, sizeof(int), por_numero);
    b.flujos = flujos.v;
    b.n = flujos.n;
    b.reg = xcalloc(flujos.n + 1, sizeof *b.reg);
    b.estado = xcalloc(flujos.n + 1, 1);
    atomic_init(&b.sig, 0);
    double t1 = reloj();
    paralelo(MIN((size_t)b.hilos, flujos.n), &b, barrendero);
    double t2 = reloj();
    // Montaje: todos los registros seguidos en un pozo.
    b.base = xmalloc(sizeof(size_t) * (flujos.n + 1));
    size_t total = 0;
    for (size_t k = 0; k < flujos.n; k++) {
        if (b.estado[k] != 1) {
            // No se pudo examinar: sus nodos se cargarán uno a uno durante el recorrido.
            atomic_store(&b.visto[flujos.v[k]], 0);
            b.reg[k].n = 0;
        }
        b.base[k] = total;
        total += b.reg[k].n;
    }
    if (total < HIJO_VALOR) {
        b.pos_reg = xcalloc((size_t)nx + 1, sizeof(uint32_t));
        b.pozo = xmalloc(sizeof(uint32_t) * (total + 1));
        paralelo(flujos.n, &b, montar);
        paralelo(flujos.n, &b, enlazar);
        x->pozo = b.pozo;
        x->npozo = total;
        Obj *raiz = dic_crudo(dic_get(d, doc_trailer(d), "Root"), "Pages");
        if (raiz && raiz->tipo == T_REF && raiz->ref.num > 0 && raiz->ref.num < nx) x->raiz = b.pos_reg[raiz->ref.num];
        free(b.pos_reg);
    }
    for (size_t k = 0; k < flujos.n; k++) free(b.reg[k].v);
    traza("índice del árbol de páginas: %zu object streams, %zu palabras, %.1f ms (buscarlos %.1f, examinarlos %.1f, montaje %.1f)",
          flujos.n, x->npozo, (reloj() - t0) * 1e3, (t1 - t0) * 1e3, (t2 - t1) * 1e3, (reloj() - t2) * 1e3);
    free(b.reg);
    free(b.estado);
    free(b.base);
    free(b.visto);
    free(flujos.v);
    return x;
}

int doc_paginas(Doc *d) {
    Obj *raiz = dic_get(d, dic_get(d, doc_trailer(d), "Root"), "Pages");
    Obj *cuenta = dic_get(d, raiz, "Count");
    if (!es_dic(raiz) || !cuenta || cuenta->tipo != T_ENT || cuenta->i < 0 || cuenta->i > INT32_MAX) return -1;
    return (int)cuenta->i;
}

static void rellenar(Doc *d, Pagina *p, Obj *hoja, Obj *mb, Obj *cb, Obj *rot, Obj *res) {
    Obj *v;
    p->pagina = hoja;
    p->mediabox = (v = dic_get(d, hoja, "MediaBox")) ? v : resolver(d, mb);
    p->cropbox = (v = dic_get(d, hoja, "CropBox")) ? v : resolver(d, cb);
    p->recursos = (v = dic_get(d, hoja, "Resources")) ? v : resolver(d, res);
    v = (v = dic_get(d, hoja, "Rotate")) ? v : resolver(d, rot);
    p->rotar = (int)num(v, 0);
    p->unidad = num(dic_get(d, hoja, "UserUnit"), 1);
}

// Recorrido sobre el índice. Devuelve 1 si encontró la página, 0 si no existe y -1 si el índice no basta.
static int pagina_indexada(Doc *d, Indice *x, int n, Pagina *p) {
    if (!x->raiz) return -1;
    const uint32_t *pozo = x->pozo;
    uint32_t pos = x->raiz - 1;
    int origen[4] = {0, 0, 0, 0};
    for (size_t nivel = 0; nivel <= x->npozo; nivel++) {
        const uint32_t *r = pozo + pos;
        uint32_t banderas = r[R_HIJOS] >> 24, hijos = r[R_HIJOS] & 0xFFFFFF;
        if (banderas)
            for (int k = 0; k < 4; k++)
                if (banderas & (1u << k)) origen[k] = (int)r[R_NUM];
        int bajar = 0;
        for (uint32_t h = 0; h < hijos && !bajar; h++) {
            uint32_t hijo = r[R_CAB + h];
            if (hijo & HIJO_NODO) {
                uint32_t q = hijo & HIJO_VALOR, cuenta = pozo[q + R_CUENTA];
                if ((uint32_t)n < cuenta) {
                    pos = q;
                    bajar = 1;
                } else
                    n -= (int)cuenta;
                continue;
            }
            if (hijo & HIJO_DUDOSO) return -1;
            if (n > 0) {
                n--;
                continue;
            }
            Obj *hoja = doc_objeto(d, (int)hijo);
            if (!es_dic(hoja) || es_nodo(hoja)) return -1;
            Obj *m[4];
            static const char *clave[4] = {"MediaBox", "CropBox", "Rotate", "Resources"};
            for (int k = 0; k < 4; k++) m[k] = origen[k] ? dic_crudo(doc_objeto(d, origen[k]), clave[k]) : NULL;
            rellenar(d, p, hoja, m[0], m[1], m[2], m[3]);
            return 1;
        }
        if (!bajar) return 0;
    }
    return 0;
}

int doc_pagina(Doc *d, int n, Pagina *p) {
    memset(p, 0, sizeof *p);
    if (n < 0) return 0;
    Indice **px = (Indice **)doc_indice(d, liberar_indice);
    if (*px) {
        int r = pagina_indexada(d, *px, n, p);
        if (r >= 0) return r;
    }
    Obj *nodo = dic_get(d, dic_get(d, doc_trailer(d), "Root"), "Pages");
    Obj *mb = NULL, *cb = NULL, *rot = NULL, *res = NULL, *v;
    int cargas = doc_cargas(d), pedido = n;
    for (int nivel = 0; es_dic(nodo) && nivel < 50000000; nivel++) {
        if ((v = dic_crudo(nodo, "MediaBox"))) mb = v;
        if ((v = dic_crudo(nodo, "CropBox"))) cb = v;
        if ((v = dic_crudo(nodo, "Rotate"))) rot = v;
        if ((v = dic_crudo(nodo, "Resources"))) res = v;
        Obj *hijos = dic_get(d, nodo, "Kids");
        if (!es_lista(hijos)) return 0;
        Obj *sig = NULL;
        for (int i = 0; i < hijos->lista.n && !sig; i++) {
            Obj *h = resolver(d, hijos->lista.v[i]);
            if (!es_dic(h)) continue;
            if (!*px && doc_cargas(d) - cargas > UMBRAL_INDICE) {
                // Demasiados nodos para ir uno a uno: indexar el árbol entero y volver a empezar.
                *px = construir_indice(d);
                double t0 = reloj();
                int r = pagina_indexada(d, *px, pedido, p);
                traza("página %d localizada en el índice en %.1f ms", pedido + 1, (reloj() - t0) * 1e3);
                if (r >= 0) return r;
            }
            if (es_nodo(h)) {
                Obj *c = dic_get(d, h, "Count");
                if (!c || c->tipo != T_ENT || c->i < 0) return 0;
                if (n < c->i)
                    sig = h;
                else
                    n -= (int)c->i;
            } else if (n == 0) {
                rellenar(d, p, h, mb, cb, rot, res);
                return 1;
            } else
                n--;
        }
        nodo = sig;
    }
    return 0;
}
