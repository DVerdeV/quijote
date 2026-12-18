// Funciones de tipo 4: análisis, reenrollado de bloques repetidos, compilación a un grafo y evaluación por lotes.
#include "funcion.h"
#if defined(__aarch64__) && !defined(SIN_NEON)
#include <arm_neon.h>
#endif

// --------------------------------------------------------------------------------- programa PostScript

enum {
    P_ABS, P_ADD, P_ATAN, P_CEILING, P_COS, P_CVI, P_CVR, P_DIV, P_EXP, P_FLOOR, P_IDIV, P_LN, P_LOG, P_MOD, P_MUL,
    P_NEG, P_ROUND, P_SIN, P_SQRT, P_SUB, P_TRUNCATE, P_AND, P_BITSHIFT, P_EQ, P_FALSE, P_GE, P_GT, P_LE, P_LT, P_NE,
    P_NOT, P_OR, P_TRUE, P_XOR, P_COPY, P_DUP, P_EXCH, P_INDEX, P_POP, P_ROLL, P_IF, P_IFELSE, P_CUANTOS
};
static const char *const NOMBRES[P_CUANTOS] = {
    "abs", "add", "atan", "ceiling", "cos", "cvi", "cvr", "div", "exp", "floor", "idiv", "ln", "log", "mod", "mul",
    "neg", "round", "sin", "sqrt", "sub", "truncate", "and", "bitshift", "eq", "false", "ge", "gt", "le", "lt", "ne",
    "not", "or", "true", "xor", "copy", "dup", "exch", "index", "pop", "roll", "if", "ifelse"};

typedef struct Lista Lista;
typedef struct {
    uint8_t clase;  // 0 número, 1 operador, 2 procedimiento { ... }
    uint8_t op;
    double v;
    Lista *proc;
    uint64_t huella;
} Item;
struct Lista {
    Item *v;
    int n;
    uint64_t huella;
};

// Operador por su nombre, con una tabla de dispersión que se llena la primera vez. P_CUANTOS si no existe.
static int operador(const uint8_t *p, size_t n) {
    static int8_t tabla[256];
    static uint8_t largo[P_CUANTOS];
    static int lista;
    if (!lista) {
        memset(tabla, -1, sizeof tabla);
        for (int op = 0; op < P_CUANTOS; op++) {
            const char *s = NOMBRES[op];
            size_t l = strlen(s);
            largo[op] = (uint8_t)l;
            unsigned h = ((unsigned)s[0] * 7 + (unsigned)s[l - 1] * 31 + (unsigned)l * 3) & 255;
            while (tabla[h] >= 0) h = (h + 1) & 255;
            tabla[h] = (int8_t)op;
        }
        lista = 1;
    }
    if (!n || n > 8) return P_CUANTOS;
    for (unsigned h = ((unsigned)p[0] * 7 + (unsigned)p[n - 1] * 31 + (unsigned)n * 3) & 255; tabla[h] >= 0; h = (h + 1) & 255) {
        if (largo[tabla[h]] == n && !memcmp(NOMBRES[tabla[h]], p, n)) return tabla[h];
    }
    return P_CUANTOS;
}

static uint64_t mezclar(uint64_t h, uint64_t x) {
    h ^= x + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xFF51AFD7ED558CCDull;
}

typedef VEC(Item) ItemVec;

// Los programas enormes suelen ser un mismo trozo de texto escrito miles de veces. Si desde el elemento `j`
// hasta el que está a punto de leerse en `p` hay un periodo de bytes que se repite a continuación, las
// repeticiones no se vuelven a analizar: se copian los elementos ya leídos. Bytes iguales que empiezan en una
// frontera entre elementos y van seguidos del mismo byte se leen igual, así que no cambia nada.
static const uint8_t *copiar_repetidos(ItemVec *v, const uint32_t *pos, const int *ops, const uint8_t *base, const uint8_t *p,
                                       const uint8_t *fin, uint64_t *h, int *nops) {
    size_t i = v->n;
    for (size_t j = i; j-- > 0;) {
        const uint8_t *q = base + pos[j];
        size_t periodo = (size_t)(p - q);
        if (*q != *p || (size_t)(fin - p) <= periodo || memcmp(q, p, periodo + 1)) continue;
        size_t veces = 0;
        while ((size_t)(fin - p) > periodo * (veces + 1) && !memcmp(q, p + periodo * veces, periodo) && p[periodo * (veces + 1)] == *p)
            veces++;
        size_t n = i - j;
        int por_vuelta = *nops - ops[j];
        for (size_t k = 0; k < veces; k++) {
            vec_hueco(*v, n);
            memcpy(v->v + v->n, v->v + j, sizeof(Item) * n);
            for (size_t e = 0; e < n; e++) *h = mezclar(*h, v->v[v->n + e].huella);
            v->n += n;
        }
        *nops += por_vuelta * (int)veces;
        return p + periodo * veces;
    }
    return p;
}

// Los programas largos escritos por una máquina repiten los mismos trozos de texto, aunque no siempre en el
// mismo orden. Cada tirada de texto sin llaves (lo que hay entre dos llaves seguidas, sean las que sean) se
// apunta la primera vez que se lee, con sus elementos; cuando vuelve a aparecer, se copian sin analizar nada.
enum { TIRADA_MIN = 16, TIRADA_MAX = 4096, TIRADAS = 256 };
typedef struct {
    const uint8_t *txt;
    uint32_t n, nitems, nops;
    uint64_t huella;
    Item *items;
    uint32_t *pos;  // dónde empieza cada elemento dentro de la tirada
    uint16_t *ops;  // y cuántos operadores iban hasta él
    Lista *lista;   // si la tirada es un procedimiento entero { ... }, su lista ya hecha
} Tirada;
typedef struct {
    Tirada v[TIRADAS];
    int n;
    int16_t indice[4 * TIRADAS];  // por huella: posición + 1 de la tirada, con sondeo lineal
} Tiradas;

// Final de la tirada que empieza en p: la primera llave. NULL si es corta, larguísima o lleva un comentario.
static const uint8_t *fin_de_tirada(const uint8_t *p, const uint8_t *fin) {
    size_t n = MIN((size_t)(fin - p), (size_t)TIRADA_MAX);
    const uint8_t *a = memchr(p, '{', n), *b = memchr(p, '}', a ? (size_t)(a - p) : n);
    const uint8_t *e = b ? b : a;
    return e && e - p >= TIRADA_MIN && !memchr(p, '%', (size_t)(e - p)) ? e : NULL;
}

static uint64_t huella_texto(const uint8_t *p, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n, x;
    for (; n >= 8; n -= 8, p += 8) {
        memcpy(&x, p, 8);
        h = (h ^ x) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    x = 0;
    memcpy(&x, p, n);
    h = (h ^ x) * 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 32);
}

static Tirada *buscar_tirada(Tiradas *tiradas, const uint8_t *p, size_t n, uint64_t ht) {
    for (unsigned k = (unsigned)ht % (4 * TIRADAS); tiradas->indice[k]; k = (k + 1) % (4 * TIRADAS)) {
        Tirada *c = tiradas->v + tiradas->indice[k] - 1;
        if (c->huella == ht && c->n == n && !memcmp(c->txt, p, n)) return c;
    }
    return NULL;
}

static Lista *leer_lista(Arena *a, Tiradas *tiradas, const uint8_t **pp, const uint8_t *fin, int prof, int *nops) {
    ItemVec v = {0};
    VEC(uint32_t) pos = {0};  // dónde empieza cada elemento (para buscar texto repetido)
    VEC(int) ops = {0};       // y cuántos operadores iban hasta ahí
    const uint8_t *p = *pp, *base = p;
    Lista *l = NULL;
    uint64_t h = 7;
    size_t mirar = 64;
    Tirada *unica = NULL;  // la tirada que acaba de apuntarse, si es todo lo que lleva la lista hasta ahora
    // Tirada que se está leyendo por primera vez, para apuntarla al llegar a su final.
    const uint8_t *tirada = NULL, *tirada_fin = NULL;
    size_t tirada_ini = 0;
    int tirada_ops = 0;
    uint64_t tirada_huella = 0;
    for (;;) {
        while (p < fin && (es_blanco(*p) || *p == '%')) {
            if (*p == '%')
                while (p < fin && *p != '\n' && *p != '\r') p++;
            else
                p++;
        }
        if (p >= fin) break;
        if (tirada && p >= tirada_fin) {
            // Leída entera: se guarda con sus elementos, si queda sitio.
            size_t n = v.n - tirada_ini;
            if (tiradas->n < TIRADAS && n && n < 60000 && mirar != SIZE_MAX) {
                Tirada *t = tiradas->v + tiradas->n++;
                unsigned k = (unsigned)tirada_huella % (4 * TIRADAS);
                while (tiradas->indice[k]) k = (k + 1) % (4 * TIRADAS);
                tiradas->indice[k] = (int16_t)tiradas->n;
                t->txt = tirada;
                t->n = (uint32_t)(tirada_fin - tirada);
                t->huella = tirada_huella;
                t->nitems = (uint32_t)n;
                t->nops = (uint32_t)(*nops - tirada_ops);
                t->items = arena_pedir(a, sizeof(Item) * n);
                t->pos = arena_pedir(a, sizeof(uint32_t) * n);
                t->ops = arena_pedir(a, sizeof(uint16_t) * n);
                memcpy(t->items, v.v + tirada_ini, sizeof(Item) * n);
                for (size_t i = 0; i < n; i++) {
                    t->pos[i] = pos.v[tirada_ini + i] - (uint32_t)(tirada - base);
                    t->ops[i] = (uint16_t)(ops.v[tirada_ini + i] - tirada_ops);
                }
                t->lista = NULL;
                if (!tirada_ini && tirada == base) unica = t;
            }
            tirada = NULL;
        }
        if (v.n >= mirar && mirar != SIZE_MAX && (size_t)(p - base) < UINT32_MAX) {
            const uint8_t *q = copiar_repetidos(&v, pos.v, ops.v, base, p, fin, &h, nops);
            // Lo copiado no se apunta: desde aquí se vuelve a mirar cuando lo nuevo sea otro tanto.
            mirar = q != p ? SIZE_MAX : MAX(mirar * 2, v.n + 1);
            if (q != p) {
                p = q;
                tirada = NULL;
                continue;
            }
        }
        if (!tirada && *p != '{' && *p != '}' && mirar != SIZE_MAX && (size_t)(fin - base) < UINT32_MAX) {
            // Empieza una tirada: si ya se leyó una igual, se copian sus elementos.
            const uint8_t *e = fin_de_tirada(p, fin);
            if (e) {
                size_t n = (size_t)(e - p);
                uint64_t ht = huella_texto(p, n);
                const Tirada *t = buscar_tirada(tiradas, p, n, ht);
                if (t) {
                    vec_hueco(v, t->nitems);
                    vec_hueco(pos, t->nitems);
                    vec_hueco(ops, t->nitems);
                    memcpy(v.v + v.n, t->items, sizeof(Item) * t->nitems);
                    for (uint32_t i = 0; i < t->nitems; i++) {
                        h = mezclar(h, t->items[i].huella);
                        pos.v[pos.n++] = (uint32_t)(p - base) + t->pos[i];
                        ops.v[ops.n++] = *nops + t->ops[i];
                    }
                    v.n += t->nitems;
                    *nops += (int)t->nops;
                    p = e;
                    continue;
                }
                tirada = p;
                tirada_fin = e;
                tirada_ini = v.n;
                tirada_ops = *nops;
                tirada_huella = ht;
            }
        }
        if (mirar != SIZE_MAX && (size_t)(p - base) < UINT32_MAX) {
            vec_push(pos, (uint32_t)(p - base));
            vec_push(ops, *nops);
        }
        Item it = {0};
        if (*p == '}') {
            p++;
            l = arena_pedir(a, sizeof *l);
            l->n = (int)v.n;
            l->v = arena_pedir(a, sizeof(Item) * (v.n + 1));
            if (v.n) memcpy(l->v, v.v, sizeof(Item) * v.n);
            l->huella = h;
            // Un procedimiento que es una sola tirada: la próxima vez que aparezca vale esta misma lista.
            if (unica && unica->nitems == v.n && unica->txt + unica->n == p - 1) unica->lista = l;
            break;
        }
        if (*p == '{') {
            p++;
            if (prof > 100) break;
            it.clase = 2;
            const uint8_t *e = fin_de_tirada(p, fin);
            const Tirada *t = e && *e == '}' ? buscar_tirada(tiradas, p, (size_t)(e - p), huella_texto(p, (size_t)(e - p))) : NULL;
            if (t && t->lista) {
                it.proc = t->lista;
                *nops += (int)t->nops;
                p = e + 1;
            } else
                it.proc = leer_lista(a, tiradas, &p, fin, prof + 1, nops);
            if (!it.proc) break;
            it.huella = mezclar(3, it.proc->huella);
        } else if ((*p >= '0' && *p <= '9') || *p == '-' || *p == '+' || *p == '.') {
            int entero;
            if (!leer_numero(&p, fin, &it.v, &entero) || (p < fin && !es_blanco(*p) && !es_delimitador(*p))) break;
            uint64_t bits;
            memcpy(&bits, &it.v, 8);
            it.huella = mezclar(1, bits);
        } else {
            const uint8_t *ini = p;
            while (p < fin && !es_blanco(*p) && !es_delimitador(*p)) p++;
            size_t n = (size_t)(p - ini);
            int op = operador(ini, n);
            if (op == P_CUANTOS) break;
            it.clase = 1;
            it.op = (uint8_t)op;
            it.huella = mezclar(2, (uint64_t)op);
            ++*nops;
        }
        h = mezclar(h, it.huella);
        vec_push(v, it);
    }
    free(v.v);
    free(pos.v);
    free(ops.v);
    *pp = p;
    return l;
}

static int iguales(const Item *a, const Item *b) {
    if (a->huella != b->huella || a->clase != b->clase) return 0;
    if (a->clase == 0) return a->v == b->v;
    if (a->clase == 1) return a->op == b->op;
    if (a->proc == b->proc) return 1;
    if (a->proc->n != b->proc->n) return 0;
    for (int i = 0; i < a->proc->n; i++)
        if (!iguales(a->proc->v + i, b->proc->v + i)) return 0;
    return 1;
}

// Busca el tramo [ini, ini + periodo * veces) de la lista formado por un mismo bloque repetido.
static int buscar_repeticion(const Lista *l, int *ini, int *periodo) {
    int mejor = 0, n = l->n;
    for (int s = 0; s < n && s < 512; s++) {
        int intentos = 0;
        for (int q = s + 1; q < n && q - s <= 16384 && intentos < 24; q++) {
            if (!iguales(l->v + s, l->v + q)) continue;
            intentos++;
            int p = q - s, veces = 1;
            while (s + (veces + 1) * p <= n) {
                int j = 0;
                while (j < p && iguales(l->v + s + j, l->v + s + veces * p + j)) j++;
                if (j < p) break;
                veces++;
            }
            if (veces >= 4 && veces * p > mejor * *periodo) {
                mejor = veces;
                *ini = s;
                *periodo = p;
            }
            if (veces >= 4) break;
        }
        if (mejor && (long)mejor * *periodo * 2 >= n) break;
    }
    return mejor;
}

// --------------------------------------------------------------------------------- grafo de expresiones

enum {
    N_ENT, N_K, N_MOV, N_ADD, N_SUB, N_MUL, N_DIV, N_IDIV, N_MOD, N_NEG, N_ABS, N_SQRT, N_SIN, N_COS, N_ATAN, N_POW, N_LN,
    N_LOG, N_FLOOR, N_CEIL, N_ROUND, N_TRUNC, N_LT, N_LE, N_GT, N_GE, N_EQ, N_NE, N_AND, N_OR, N_XOR, N_NOT, N_BAND,
    N_BOR, N_BXOR, N_BNOT, N_SHIFT, N_SEL,
    // Instrucciones compuestas que solo existen en el programa lineal (ver fundir).
    F_ADDK, F_SUBK, F_MULK, F_LTK, F_LEK, F_GTK, F_GEK, F_MULADD, F_MULKADD, F_SUBADD, F_ADDLTK, F_MULMULKADD
};
enum { TY_NUM, TY_BOOL };

typedef struct {
    uint8_t op, tipo;
    int a, b, c;
    double k;
} Nodo;

typedef struct {
    Nodo *v;
    int n, cap;
    int *tabla, tcap;
} Grafo;

static const double GRADOS = 0.017453292519943295;

static double calcular(int op, double x, double y, double z) {
    switch (op) {
    case N_MOV: return x;
    case N_ADD: return x + y;
    case N_SUB: return x - y;
    case N_MUL: return x * y;
    case N_DIV: return x / y;
    case N_IDIV: return y != 0 ? trunc(trunc(x) / trunc(y)) : 0;
    case N_MOD: return y != 0 ? fmod(trunc(x), trunc(y)) : 0;
    case N_NEG: return -x;
    case N_ABS: return fabs(x);
    case N_SQRT: return sqrt(x);
    case N_SIN: return sin(x * GRADOS);
    case N_COS: return cos(x * GRADOS);
    case N_ATAN: {
        double a = atan2(x, y) / GRADOS;
        return a < 0 ? a + 360 : a;
    }
    case N_POW: return pow(x, y);
    case N_LN: return log(x);
    case N_LOG: return log10(x);
    case N_FLOOR: return floor(x);
    case N_CEIL: return ceil(x);
    case N_ROUND: return floor(x + 0.5);
    case N_TRUNC: return trunc(x);
    case N_LT: return x < y;
    case N_LE: return x <= y;
    case N_GT: return x > y;
    case N_GE: return x >= y;
    case N_EQ: return x == y;
    case N_NE: return x != y;
    case N_AND: return x != 0 && y != 0;
    case N_OR: return x != 0 || y != 0;
    case N_XOR: return (x != 0) != (y != 0);
    case N_NOT: return x == 0;
    case N_BAND: return (double)((int32_t)x & (int32_t)y);
    case N_BOR: return (double)((int32_t)x | (int32_t)y);
    case N_BXOR: return (double)((int32_t)x ^ (int32_t)y);
    case N_BNOT: return (double)(~(int32_t)x);
    case N_SHIFT: {
        int32_t v = (int32_t)x, s = (int32_t)y;
        if (s >= 32 || s <= -32) return 0;
        return s >= 0 ? (double)(int32_t)((uint32_t)v << s) : (double)(int32_t)((uint32_t)v >> -s);
    }
    case N_SEL: return x != 0 ? y : z;
    default: return 0;
    }
}

static int aridad(int op) {
    switch (op) {
    case N_ENT:
    case N_K: return 0;
    case N_MOV:
    case N_NEG:
    case N_ABS:
    case N_SQRT:
    case N_SIN:
    case N_COS:
    case N_LN:
    case N_LOG:
    case N_FLOOR:
    case N_CEIL:
    case N_ROUND:
    case N_TRUNC:
    case N_NOT:
    case N_BNOT: return 1;
    case N_SEL: return 3;
    default: return 2;
    }
}

// Nodo nuevo, o el ya existente con la misma operación y operandos. Las constantes se pliegan.
static int nodo(Grafo *g, int op, int tipo, int a, int b, int c, double k) {
    // Un único nodo para «a b add» y «b a add», o «a b lt» y «b a gt».
    // No se reagrupan operaciones: cada producto y cada suma conserva su redondeo.
    if (op == N_GT || op == N_GE || ((op == N_ADD || op == N_MUL || op == N_EQ || op == N_NE) && a > b)) {
        int t = a;
        a = b;
        b = t;
        if (op == N_GT) op = N_LT;
        else if (op == N_GE) op = N_LE;
    }
    int ar = aridad(op);
    if (ar >= 1 && g->v[a].op == N_K && (ar < 2 || g->v[b].op == N_K) && (ar < 3 || g->v[c].op == N_K)) {
        k = calcular(op, g->v[a].k, ar >= 2 ? g->v[b].k : 0, ar >= 3 ? g->v[c].k : 0);
        op = N_K;
        a = b = c = 0;
    }
    if (op == N_SEL && b == c) return b;
    uint64_t bits;
    memcpy(&bits, &k, 8);
    uint64_t h = mezclar(mezclar(mezclar(mezclar((uint64_t)op * 31 + (uint64_t)tipo, (uint64_t)a), (uint64_t)b), (uint64_t)c), bits);
    if ((g->n + 1) * 2 > g->tcap) {
        int tcap = g->tcap ? g->tcap * 2 : 256;
        int *t = xmalloc(sizeof(int) * (size_t)tcap);
        memset(t, -1, sizeof(int) * (size_t)tcap);
        for (int i = 0; i < g->n; i++) {
            Nodo *x = g->v + i;
            uint64_t kb;
            memcpy(&kb, &x->k, 8);
            uint64_t hh = mezclar(mezclar(mezclar(mezclar((uint64_t)x->op * 31 + x->tipo, (uint64_t)x->a), (uint64_t)x->b), (uint64_t)x->c), kb);
            unsigned pos = (unsigned)hh & (unsigned)(tcap - 1);
            while (t[pos] >= 0) pos = (pos + 1) & (unsigned)(tcap - 1);
            t[pos] = i;
        }
        free(g->tabla);
        g->tabla = t;
        g->tcap = tcap;
    }
    unsigned pos = (unsigned)h & (unsigned)(g->tcap - 1);
    for (; g->tabla[pos] >= 0; pos = (pos + 1) & (unsigned)(g->tcap - 1)) {
        Nodo *x = g->v + g->tabla[pos];
        if (x->op == op && x->tipo == tipo && x->a == a && x->b == b && x->c == c && !memcmp(&x->k, &k, 8)) return g->tabla[pos];
    }
    if (g->n == g->cap) {
        g->cap = g->cap ? g->cap * 2 : 256;
        g->v = xrealloc(g->v, sizeof(Nodo) * (size_t)g->cap);
    }
    g->v[g->n] = (Nodo){(uint8_t)op, (uint8_t)tipo, a, b, c, k};
    g->tabla[pos] = g->n;
    return g->n++;
}

// --------------------------------------------------------------------------------- ejecución simbólica

enum { MAX_NODOS = 60000, MAX_PILA = 4096 };

typedef struct {
    int v[MAX_PILA];  // v[0] es el fondo
    int n;
    int ent;          // ranuras de la pila de entrada ya consumidas (0 = la cima)
} Pila;

typedef struct {
    Grafo *g;
    const uint8_t *tipos;  // tipo de cada ranura de entrada, desde la cima
    int max_ent;
    int error;
} Sim;

// Garantiza m elementos en la pila sacando ranuras de entrada por debajo.
static int asegurar(Sim *s, Pila *p, int m) {
    if (m > MAX_PILA) return s->error = 1, 0;
    while (p->n < m) {
        if (p->ent >= s->max_ent || s->g->n > MAX_NODOS) return s->error = 1, 0;
        memmove(p->v + 1, p->v, sizeof(int) * (size_t)p->n);
        p->v[0] = nodo(s->g, N_ENT, s->tipos[p->ent], p->ent, 0, 0, 0);
        p->ent++;
        p->n++;
    }
    return 1;
}
static int sacar(Sim *s, Pila *p) {
    if (!asegurar(s, p, 1)) return 0;
    return p->v[--p->n];
}
static void meter(Sim *s, Pila *p, int id) {
    if (p->n >= MAX_PILA)
        s->error = 1;
    else
        p->v[p->n++] = id;
}
// Entero constante en la cima (para copy, index y roll): si depende de los datos no se puede compilar.
static int sacar_entero(Sim *s, Pila *p, int *v) {
    int id = sacar(s, p);
    if (s->error) return 0;
    Nodo *x = s->g->v + id;
    if (x->op != N_K || x->tipo != TY_NUM || x->k != floor(x->k) || fabs(x->k) > 1e6) return s->error = 1, 0;
    *v = (int)x->k;
    return 1;
}

static int ejecutar(Sim *s, Pila *p, const Item *it, int n);

// Une las pilas de las dos ramas de una condición: donde difieren queda una selección.
static void unir(Sim *s, Pila *p, int cond, Pila *si, Pila *no) {
    // Las dos ramas deben haber consumido las mismas ranuras de entrada.
    int ent = MAX(si->ent, no->ent);
    for (Pila *q = si; q; q = q == si ? no : NULL)
        while (q->ent < ent && !s->error) {
            if (q->n >= MAX_PILA || q->ent >= s->max_ent) {
                s->error = 1;
                break;
            }
            memmove(q->v + 1, q->v, sizeof(int) * (size_t)q->n);
            q->v[0] = nodo(s->g, N_ENT, s->tipos[q->ent], q->ent, 0, 0, 0);
            q->ent++;
            q->n++;
        }
    if (s->error || si->n != no->n) {
        s->error = 1;
        return;
    }
    p->n = si->n;
    p->ent = ent;
    for (int i = 0; i < si->n; i++) {
        int a = si->v[i], b = no->v[i];
        if (a != b && s->g->v[a].tipo != s->g->v[b].tipo) {
            s->error = 1;
            return;
        }
        p->v[i] = a == b ? a : nodo(s->g, N_SEL, s->g->v[a].tipo, cond, a, b, 0);
    }
}

static int ejecutar(Sim *s, Pila *p, const Item *it, int n) {
    Grafo *g = s->g;
    const Lista *procs[2];
    int np = 0;
    for (int i = 0; i < n && !s->error; i++) {
        if (g->n > MAX_NODOS) return s->error = 1, 0;
        if (it[i].clase == 0) {
            meter(s, p, nodo(g, N_K, TY_NUM, 0, 0, 0, it[i].v));
            continue;
        }
        if (it[i].clase == 2) {
            if (np == 2) return s->error = 1, 0;
            procs[np++] = it[i].proc;
            continue;
        }
        int op = it[i].op;
        if ((op == P_IF) != (np == 1) || (op == P_IFELSE) != (np == 2)) return s->error = 1, 0;
        int a, b, m, j;
        switch (op) {
        case P_IF:
        case P_IFELSE: {
            int cond = sacar(s, p);
            if (s->error || g->v[cond].tipo != TY_BOOL) return s->error = 1, 0;
            Pila *si = xmalloc(sizeof(Pila)), *no = xmalloc(sizeof(Pila));
            *si = *p;
            *no = *p;
            ejecutar(s, si, procs[0]->v, procs[0]->n);
            if (op == P_IFELSE) ejecutar(s, no, procs[1]->v, procs[1]->n);
            if (!s->error) unir(s, p, cond, si, no);
            free(si);
            free(no);
            np = 0;
            break;
        }
        case P_COPY:
            if (!sacar_entero(s, p, &m) || m < 0 || !asegurar(s, p, m)) return s->error = 1, 0;
            for (j = 0; j < m; j++) meter(s, p, p->v[p->n - m]);
            break;
        case P_INDEX:
            if (!sacar_entero(s, p, &m) || m < 0 || !asegurar(s, p, m + 1)) return s->error = 1, 0;
            meter(s, p, p->v[p->n - 1 - m]);
            break;
        case P_ROLL: {
            if (!sacar_entero(s, p, &j) || !sacar_entero(s, p, &m) || m < 0 || !asegurar(s, p, m)) return s->error = 1, 0;
            if (m > 1) {
                int tmp[MAX_PILA], *base = p->v + p->n - m;
                j = ((j % m) + m) % m;
                for (int k = 0; k < m; k++) tmp[(k + j) % m] = base[k];
                memcpy(base, tmp, sizeof(int) * (size_t)m);
            }
            break;
        }
        case P_DUP:
            if (!asegurar(s, p, 1)) return 0;
            meter(s, p, p->v[p->n - 1]);
            break;
        case P_EXCH:
            if (!asegurar(s, p, 2)) return 0;
            a = p->v[p->n - 1];
            p->v[p->n - 1] = p->v[p->n - 2];
            p->v[p->n - 2] = a;
            break;
        case P_POP: sacar(s, p); break;
        case P_TRUE:
        case P_FALSE: meter(s, p, nodo(g, N_K, TY_BOOL, 0, 0, 0, op == P_TRUE)); break;
        case P_CVR: break;
        case P_ABS:
        case P_CEILING:
        case P_COS:
        case P_CVI:
        case P_FLOOR:
        case P_LN:
        case P_LOG:
        case P_NEG:
        case P_ROUND:
        case P_SIN:
        case P_SQRT:
        case P_TRUNCATE: {
            static const uint8_t uno[P_CUANTOS] = {[P_ABS] = N_ABS,     [P_CEILING] = N_CEIL, [P_COS] = N_COS,   [P_CVI] = N_TRUNC,
                                                   [P_FLOOR] = N_FLOOR, [P_LN] = N_LN,        [P_LOG] = N_LOG,   [P_NEG] = N_NEG,
                                                   [P_ROUND] = N_ROUND, [P_SIN] = N_SIN,      [P_SQRT] = N_SQRT, [P_TRUNCATE] = N_TRUNC};
            a = sacar(s, p);
            if (s->error || g->v[a].tipo != TY_NUM) return s->error = 1, 0;
            meter(s, p, nodo(g, uno[op], TY_NUM, a, 0, 0, 0));
            break;
        }
        case P_NOT:
            a = sacar(s, p);
            if (s->error) return 0;
            meter(s, p, nodo(g, g->v[a].tipo == TY_BOOL ? N_NOT : N_BNOT, g->v[a].tipo, a, 0, 0, 0));
            break;
        case P_AND:
        case P_OR:
        case P_XOR: {
            b = sacar(s, p);
            a = sacar(s, p);
            if (s->error || g->v[a].tipo != g->v[b].tipo) return s->error = 1, 0;
            int logico = g->v[a].tipo == TY_BOOL;
            int nop = op == P_AND ? (logico ? N_AND : N_BAND) : op == P_OR ? (logico ? N_OR : N_BOR) : (logico ? N_XOR : N_BXOR);
            meter(s, p, nodo(g, nop, g->v[a].tipo, a, b, 0, 0));
            break;
        }
        case P_EQ:
        case P_NE:
            b = sacar(s, p);
            a = sacar(s, p);
            if (s->error) return 0;
            meter(s, p, nodo(g, op == P_EQ ? N_EQ : N_NE, TY_BOOL, a, b, 0, 0));
            break;
        default: {
            static const uint8_t dos[P_CUANTOS] = {[P_ADD] = N_ADD, [P_ATAN] = N_ATAN, [P_DIV] = N_DIV, [P_EXP] = N_POW,
                                                   [P_IDIV] = N_IDIV, [P_MOD] = N_MOD, [P_MUL] = N_MUL, [P_SUB] = N_SUB,
                                                   [P_BITSHIFT] = N_SHIFT, [P_GE] = N_GE, [P_GT] = N_GT, [P_LE] = N_LE,
                                                   [P_LT] = N_LT};
            if (!dos[op]) return s->error = 1, 0;
            b = sacar(s, p);
            a = sacar(s, p);
            if (s->error || g->v[a].tipo != TY_NUM || g->v[b].tipo != TY_NUM) return s->error = 1, 0;
            int comparacion = op == P_GE || op == P_GT || op == P_LE || op == P_LT;
            meter(s, p, nodo(g, dos[op], comparacion ? TY_BOOL : TY_NUM, a, b, 0, 0));
        }
        }
    }
    if (np) s->error = 1;
    return !s->error;
}

// Dos bloques con distinta longitud o distintas maniobras de pila pueden calcular lo mismo.
// El primer condicional queda en el prefijo: fija los tipos de entrada y delimita el comienzo
// del siguiente bloque. Ejecutamos cada candidato sobre las mismas entradas simbólicas.
// nodo() asigna el mismo identificador a expresiones iguales, así que comparamos la pila
// de salida completa, incluidas ambas ramas. Una diferencia deja el resto en el sufijo.
static int repetir_condicionales(const Lista *l, const uint8_t *entradas, int nent,
                                int *ini, int *periodo, int *desde) {
    Grafo g = {0};
    Sim s = {&g, entradas, nent, 0};
    Pila p = {0};
    int salida[MAX_PILA], inicio = 0, veces = 0, largo = 0, fin = 0;
    uint8_t tipos[MAX_PILA];
    // Bloques ya dados por buenos: uno escrito igual que otro calcula lo mismo, sin ejecutarlo.
    enum { VISTOS = 64 };
    struct {
        int ini, n;
        uint64_t huella;
    } vistos[VISTOS];
    int nvistos = 0;
    for (int i = 0; i < l->n; i++) {
        if (l->v[i].clase != 1 || (l->v[i].op != P_IF && l->v[i].op != P_IFELSE)) continue;
        int n = i + 1 - fin;
        uint64_t hb = 11;
        for (int k = fin; k <= i; k++) hb = mezclar(hb, l->v[k].huella);
        if (inicio) {
            int visto = 0;
            for (int q = 0; q < nvistos && !visto; q++) {
                if (vistos[q].huella != hb || vistos[q].n != n) continue;
                visto = 1;
                for (int k = 0; k < n && visto; k++) visto = iguales(l->v + vistos[q].ini + k, l->v + fin + k);
            }
            if (visto) {
                veces++;
                fin = i + 1;
                continue;
            }
        }
        if (!ejecutar(&s, &p, l->v + fin, n)) break;
        if (!inicio) {
            inicio = i + 1;
            int profundidad = nent - p.ent + p.n;
            if (!profundidad || !asegurar(&s, &p, profundidad)) break;
            for (int j = 0; j < profundidad; j++) tipos[j] = g.v[p.v[profundidad - 1 - j]].tipo;
            s.tipos = tipos;
            s.max_ent = profundidad;
        } else {
            if (p.ent != p.n || !asegurar(&s, &p, s.max_ent)) break;
            size_t bytes = (size_t)p.n * sizeof(int);
            if (!veces) {
                largo = n;
                memcpy(salida, p.v, bytes);
            } else if (memcmp(salida, p.v, bytes)) break;
            veces++;
            if (nvistos < VISTOS) {
                vistos[nvistos].ini = fin;
                vistos[nvistos].n = n;
                vistos[nvistos++].huella = hb;
            }
        }
        fin = i + 1;
        p.n = p.ent = 0;
    }
    free(g.v);
    free(g.tabla);
    if (veces < 4 || fin - inicio <= *desde - *ini) return 0;
    *ini = inicio;
    *periodo = largo;
    *desde = fin;
    return veces;
}

// --------------------------------------------------------------------------------- programa lineal

typedef struct {
    uint8_t op;
    int d, a, b, c;
    double k;  // operando constante de las instrucciones compuestas
} Ins;

typedef struct {
    Ins *ins;
    int n, nreg, nent;
    int *reg_k;      // registros que contienen constantes
    double *val_k;
    int nk;
    int *sal, nsal;  // registro de cada salida
} Prog;

static void prog_liberar(Prog *p) {
    free(p->ins);
    free(p->reg_k);
    free(p->val_k);
    free(p->sal);
    memset(p, 0, sizeof *p);
}

// Convierte los nodos alcanzables desde las salidas en instrucciones sobre registros. Los nent primeros
// registros son las entradas. Con `propias`, cada salida recibe un registro que no es entrada, ni constante,
// ni compartido con otra salida (hace falta para intercambiar filas en el bucle).
static void programar(const Grafo *g, const int *salidas, int nsal, int nent, int propias, Prog *p) {
    int *reg = xmalloc(sizeof(int) * (size_t)(g->n + 1));
    uint8_t *vivo = xcalloc((size_t)g->n + 1, 1);
    for (int i = 0; i < nsal; i++) vivo[salidas[i]] = 1;
    for (int i = g->n - 1; i >= 0; i--) {
        if (!vivo[i]) continue;
        int ar = aridad(g->v[i].op);
        if (ar >= 1) vivo[g->v[i].a] = 1;
        if (ar >= 2) vivo[g->v[i].b] = 1;
        if (ar >= 3) vivo[g->v[i].c] = 1;
    }
    memset(p, 0, sizeof *p);
    p->nent = nent;
    p->nreg = nent;
    VEC(Ins) ins = {0};
    VEC(int) rk = {0};
    VEC(double) vk = {0};
    for (int i = 0; i < g->n; i++) {
        if (!vivo[i]) continue;
        const Nodo *x = g->v + i;
        if (x->op == N_ENT) {
            reg[i] = x->a;
        } else if (x->op == N_K) {
            reg[i] = p->nreg++;
            vec_push(rk, reg[i]);
            vec_push(vk, x->k);
        } else {
            reg[i] = p->nreg++;
            int ar = aridad(x->op);
            Ins in = {x->op, reg[i], reg[x->a], ar >= 2 ? reg[x->b] : 0, ar >= 3 ? reg[x->c] : 0, 0};
            vec_push(ins, in);
        }
    }
    p->sal = xmalloc(sizeof(int) * (size_t)(nsal + 1));
    p->nsal = nsal;
    for (int i = 0; i < nsal; i++) {
        int r = reg[salidas[i]], repetido = 0;
        for (int j = 0; j < i; j++) repetido |= p->sal[j] == r;
        int op = g->v[salidas[i]].op;
        if (propias && (op == N_ENT || op == N_K || repetido)) {
            Ins in = {N_MOV, p->nreg++, r, 0, 0, 0};
            vec_push(ins, in);
            r = in.d;
        }
        p->sal[i] = r;
    }
    p->ins = ins.v;
    p->n = (int)ins.n;
    p->reg_k = rk.v;
    p->val_k = vk.v;
    p->nk = (int)rk.n;
    free(reg);
    free(vivo);
}

// Reduce el número de pasadas sobre los carriles: las operaciones con un operando constante lo llevan dentro
// (sin fila propia) y los pares producto-suma, resta-suma y suma-comparación cuyo resultado intermedio no usa
// nadie más se hacen en una sola pasada. Cada operación se sigue redondeando por separado (sin FMA).
static void fundir(Prog *p, int extra) {
    int nr = p->nreg;
    double *kval = xcalloc((size_t)nr + 1, sizeof(double));
    uint8_t *esk = xcalloc((size_t)nr + 1, 1);
    int *usos = xcalloc((size_t)nr + 1, sizeof(int)), *prod = xmalloc(sizeof(int) * ((size_t)nr + 1));
    for (int i = 0; i < p->nk; i++) {
        esk[p->reg_k[i]] = 1;
        kval[p->reg_k[i]] = p->val_k[i];
    }
    for (int i = 0; i < p->n; i++) {
        Ins *in = p->ins + i;
        if ((in->op == N_ADD || in->op == N_MUL) && esk[in->a] && !esk[in->b]) {
            int t = in->a;
            in->a = in->b;
            in->b = t;
        }
        if (!esk[in->b] || esk[in->a]) continue;
        int op = in->op == N_ADD ? F_ADDK : in->op == N_SUB ? F_SUBK : in->op == N_MUL ? F_MULK : in->op == N_LT ? F_LTK :
                 in->op == N_LE ? F_LEK : in->op == N_GT ? F_GTK : in->op == N_GE ? F_GEK : 0;
        if (!op) continue;
        in->op = (uint8_t)op;
        in->k = kval[in->b];
        in->b = in->a;
    }
    memset(prod, -1, sizeof(int) * ((size_t)nr + 1));
    for (int i = 0; i < p->n; i++) {
        const Ins *in = p->ins + i;
        int unaria = in->op >= F_ADDK && in->op <= F_GEK;
        prod[in->d] = i;
        usos[in->a]++;
        if (!unaria && aridad(in->op) >= 2) usos[in->b]++;
        if (in->op == N_SEL) usos[in->c]++;
    }
    for (int i = 0; i < p->nsal; i++) usos[p->sal[i]] += 2;  // las salidas no son intermedios
    if (extra >= 0) usos[extra] += 2;
    uint8_t *muerta = xcalloc((size_t)p->n + 1, 1);
    for (int i = 0; i < p->n; i++) {
        Ins *in = p->ins + i;
        if (in->op == N_ADD) {
            for (int lado = 0; lado < 2; lado++) {
                int x = lado ? in->b : in->a, otro = lado ? in->a : in->b, j = prod[x];
                if (j < 0 || usos[x] != 1 || muerta[j] || x == otro) continue;
                const Ins *q = p->ins + j;
                if (q->op != N_MUL && q->op != F_MULK && q->op != N_SUB) continue;
                in->op = (uint8_t)(q->op == N_MUL ? F_MULADD : q->op == F_MULK ? F_MULKADD : F_SUBADD);
                in->a = q->a;
                in->b = q->b;
                in->c = otro;
                in->k = q->k;
                muerta[j] = 1;
                break;
            }
        } else if (in->op == F_LTK) {
            int j = prod[in->a];
            if (j >= 0 && usos[in->a] == 1 && !muerta[j] && p->ins[j].op == N_ADD) {
                in->op = F_ADDLTK;
                in->b = p->ins[j].b;
                in->a = p->ins[j].a;
                muerta[j] = 1;
            }
        }
    }
    // (a * b) * k + c, tras la fusión anterior.
    for (int i = 0; i < p->n; i++) {
        Ins *in = p->ins + i;
        int j = in->op == F_MULKADD ? prod[in->a] : -1;
        if (j >= 0 && usos[in->a] == 1 && !muerta[j] && p->ins[j].op == N_MUL) {
            in->op = F_MULMULKADD;
            in->b = p->ins[j].b;
            in->a = p->ins[j].a;
            muerta[j] = 1;
        }
    }
    int n = 0;
    for (int i = 0; i < p->n; i++)
        if (!muerta[i]) p->ins[n++] = p->ins[i];
    p->n = n;
    free(kval);
    free(esk);
    free(usos);
    free(prod);
    free(muerta);
}

// Núcleos: una operación sobre n carriles. Son bucles simples para que el compilador los vectorice.
#define UNARIO(nombre, expr) \
    static void nombre(double *restrict d, const double *restrict a, int n) { \
        for (int i = 0; i < n; i++) { \
            double x = a[i]; \
            d[i] = (expr); \
        } \
    }
#define BINARIO(nombre, expr) \
    static void nombre(double *restrict d, const double *a, const double *b, int n) { \
        for (int i = 0; i < n; i++) { \
            double x = a[i], y = b[i]; \
            d[i] = (expr); \
        } \
    }
#pragma STDC FP_CONTRACT OFF
UNARIO(k_mov, x)
UNARIO(k_neg, -x)
UNARIO(k_abs, fabs(x))
UNARIO(k_sqrt, sqrt(x))
UNARIO(k_floor, floor(x))
UNARIO(k_ceil, ceil(x))
UNARIO(k_round, floor(x + 0.5))
UNARIO(k_trunc, trunc(x))
UNARIO(k_not, x == 0 ? 1.0 : 0.0)
BINARIO(k_add, x + y)
BINARIO(k_sub, x - y)
BINARIO(k_mul, x * y)
BINARIO(k_div, x / y)
BINARIO(k_lt, x < y ? 1.0 : 0.0)
BINARIO(k_le, x <= y ? 1.0 : 0.0)
BINARIO(k_gt, x > y ? 1.0 : 0.0)
BINARIO(k_ge, x >= y ? 1.0 : 0.0)
BINARIO(k_eq, x == y ? 1.0 : 0.0)
BINARIO(k_ne, x != y ? 1.0 : 0.0)
BINARIO(k_and, ((x != 0) & (y != 0)) ? 1.0 : 0.0)
BINARIO(k_or, ((x != 0) | (y != 0)) ? 1.0 : 0.0)
BINARIO(k_xor, (x != 0) != (y != 0) ? 1.0 : 0.0)
static void k_sel(double *restrict d, const double *c, const double *a, const double *b, int n) {
    for (int i = 0; i < n; i++) d[i] = c[i] != 0 ? a[i] : b[i];
}
#define CON_K(nombre, expr) \
    static void nombre(double *restrict d, const double *a, double k, int n) { \
        for (int i = 0; i < n; i++) { \
            double x = a[i]; \
            d[i] = (expr); \
        } \
    }
CON_K(k_addk, x + k)
CON_K(k_subk, x - k)
CON_K(k_mulk, x * k)
CON_K(k_ltk, x < k ? 1.0 : 0.0)
CON_K(k_lek, x <= k ? 1.0 : 0.0)
CON_K(k_gtk, x > k ? 1.0 : 0.0)
CON_K(k_gek, x >= k ? 1.0 : 0.0)
static void k_muladd(double *restrict d, const double *a, const double *b, const double *c, int n) {
    for (int i = 0; i < n; i++) {
        double t = a[i] * b[i];
        d[i] = t + c[i];
    }
}
static void k_mulkadd(double *restrict d, const double *a, double k, const double *c, int n) {
    for (int i = 0; i < n; i++) {
        double t = a[i] * k;
        d[i] = t + c[i];
    }
}
static void k_mulmulkadd(double *restrict d, const double *a, const double *b, double k, const double *c, int n) {
    for (int i = 0; i < n; i++) {
        double t = a[i] * b[i];
        t *= k;
        d[i] = t + c[i];
    }
}
static void k_subadd(double *restrict d, const double *a, const double *b, const double *c, int n) {
    for (int i = 0; i < n; i++) {
        double t = a[i] - b[i];
        d[i] = t + c[i];
    }
}
static void k_addltk(double *restrict d, const double *a, const double *b, double k, int n) {
    for (int i = 0; i < n; i++) {
        double t = a[i] + b[i];
        d[i] = t < k ? 1.0 : 0.0;
    }
}

static void correr(const Prog *p, double *const *R, int n) {
    for (int k = 0; k < p->n; k++) {
        const Ins *in = p->ins + k;
        double *d = R[in->d];
        const double *a = R[in->a], *b = R[in->b];
        switch (in->op) {
        case N_MOV: k_mov(d, a, n); break;
        case N_NEG: k_neg(d, a, n); break;
        case N_ABS: k_abs(d, a, n); break;
        case N_SQRT: k_sqrt(d, a, n); break;
        case N_FLOOR: k_floor(d, a, n); break;
        case N_CEIL: k_ceil(d, a, n); break;
        case N_ROUND: k_round(d, a, n); break;
        case N_TRUNC: k_trunc(d, a, n); break;
        case N_NOT: k_not(d, a, n); break;
        case N_ADD: k_add(d, a, b, n); break;
        case N_SUB: k_sub(d, a, b, n); break;
        case N_MUL: k_mul(d, a, b, n); break;
        case N_DIV: k_div(d, a, b, n); break;
        case N_LT: k_lt(d, a, b, n); break;
        case N_LE: k_le(d, a, b, n); break;
        case N_GT: k_gt(d, a, b, n); break;
        case N_GE: k_ge(d, a, b, n); break;
        case N_EQ: k_eq(d, a, b, n); break;
        case N_NE: k_ne(d, a, b, n); break;
        case N_AND: k_and(d, a, b, n); break;
        case N_OR: k_or(d, a, b, n); break;
        case N_XOR: k_xor(d, a, b, n); break;
        case N_SEL: k_sel(d, a, b, R[in->c], n); break;
        case F_ADDK: k_addk(d, a, in->k, n); break;
        case F_SUBK: k_subk(d, a, in->k, n); break;
        case F_MULK: k_mulk(d, a, in->k, n); break;
        case F_LTK: k_ltk(d, a, in->k, n); break;
        case F_LEK: k_lek(d, a, in->k, n); break;
        case F_GTK: k_gtk(d, a, in->k, n); break;
        case F_GEK: k_gek(d, a, in->k, n); break;
        case F_MULADD: k_muladd(d, a, b, R[in->c], n); break;
        case F_MULKADD: k_mulkadd(d, a, in->k, R[in->c], n); break;
        case F_SUBADD: k_subadd(d, a, b, R[in->c], n); break;
        case F_MULMULKADD: k_mulmulkadd(d, a, b, in->k, R[in->c], n); break;
        case F_ADDLTK: k_addltk(d, a, b, in->k, n); break;
        default: {
            // Trascendentes y operaciones de enteros: una a una.
            int ar = aridad(in->op);
            const double *c = R[in->c];
            for (int i = 0; i < n; i++) d[i] = calcular(in->op, a[i], ar >= 2 ? b[i] : 0, ar >= 3 ? c[i] : 0);
        }
        }
    }
}

#include "funcion_jit.h"

// --------------------------------------------------------------------------------- función

// PASO_GUARDA: las vueltas en que se guarda estado para detectar ciclos son múltiplos de esto (potencia de dos).
enum { CARRILES = 256, MAX_ES = 32, EDAD_BRENT = 32, PASO_GUARDA = 16 };
enum { R_INVARIANTE, R_NUCLEO, R_INDUCCION };

struct Funcion {
    int m, nsal, nops;
    double dom[MAX_ES][2], ran[MAX_ES][2];
    int bucle;        // el programa es: previo, cuerpo repetido `rep` veces, final
    int rep;
    Prog previo, cuerpo, final;
    int D, K;         // profundidad de la pila al entrar en el bucle; ranuras (desde la cima) que toca el cuerpo
    int guarda;       // registro del cuerpo con la condición común a todas las ranuras que cambian, o -1
    uint8_t clase[MAX_PILA];  // de cada ranura que toca el cuerpo
    int nucleo, induccion;
    Jit jit;          // el cuerpo, en código máquina (si se pudo)
};

int funcion_entradas(const Funcion *f) { return f->m; }
int funcion_salidas(const Funcion *f) { return f->nsal; }
int funcion_repeticiones(const Funcion *f) { return f->bucle ? f->rep : 0; }
int funcion_operadores(const Funcion *f) { return f->nops; }
int funcion_nativa(const Funcion *f) { return f->jit.fn != NULL; }

void funcion_liberar(Funcion *f) {
    if (!f) return;
    prog_liberar(&f->previo);
    prog_liberar(&f->cuerpo);
    prog_liberar(&f->final);
    jit_liberar(&f->jit);
    free(f);
}

// ¿Depende el nodo de alguna de las ranuras de entrada marcadas en `mascara`? (memo por nodo)
static int depende(const Grafo *g, int id, const uint8_t *mascara, int8_t *memo) {
    if (memo[id] >= 0) return memo[id];
    const Nodo *x = g->v + id;
    int r = 0, ar = aridad(x->op);
    if (x->op == N_ENT)
        r = mascara[x->a];
    else {
        if (ar >= 1) r |= depende(g, x->a, mascara, memo);
        if (ar >= 2 && !r) r |= depende(g, x->b, mascara, memo);
        if (ar >= 3 && !r) r |= depende(g, x->c, mascara, memo);
    }
    return memo[id] = (int8_t)r;
}

// Compila el cuerpo del bucle y clasifica sus ranuras. Devuelve 0 si no sirve como bucle.
static int compilar_cuerpo(Funcion *f, const Item *it, int n, const uint8_t *tipos, int D) {
    Grafo g = {0};
    Sim s = {&g, tipos, D, 0};
    Pila *p = xcalloc(1, sizeof *p);
    int ok = ejecutar(&s, p, it, n) && p->n == p->ent && p->n > 0;
    int K = p->n;
    // Cada ranura debe conservar su tipo de una vuelta a otra.
    for (int k = 0; ok && k < K; k++) ok = g.v[p->v[K - 1 - k]].tipo == tipos[k];
    if (ok) {
        int *sal = xmalloc(sizeof(int) * (size_t)K);
        // Condición común: todas las ranuras que cambian son «si g, valor nuevo; si no, el de antes».
        int guarda = -1, comun = 1, cambian = 0;
        for (int k = 0; k < K; k++) {
            int id = p->v[K - 1 - k];
            const Nodo *x = g.v + id;
            sal[k] = id;
            if (x->op == N_ENT && x->a == k) continue;
            cambian++;
            if (x->op == N_SEL && g.v[x->c].op == N_ENT && g.v[x->c].a == k && (guarda < 0 || guarda == x->a))
                guarda = x->a;
            else
                comun = 0;
        }
        if (!cambian) ok = 0;
        if (!comun) guarda = -1;
        // Clasificación para el detector de ciclos. Una ranura de inducción es la que avanza a paso constante
        // y de la que no depende nada más; el resto de las que cambian forman el núcleo.
        uint8_t inductiva[MAX_PILA] = {0};
        for (int k = 0; k < K; k++) {
            const Nodo *x = g.v + sal[k];
            f->clase[k] = R_NUCLEO;
            if (x->op == N_ENT && x->a == k) {
                f->clase[k] = R_INVARIANTE;
                continue;
            }
            if (guarda >= 0) x = g.v + x->b;  // el valor nuevo
            if ((x->op == N_ADD || x->op == N_SUB) && g.v[x->a].op == N_ENT && g.v[x->a].a == k && g.v[x->b].op == N_K)
                inductiva[k] = 1;
            else if (x->op == N_ADD && g.v[x->b].op == N_ENT && g.v[x->b].a == k && g.v[x->a].op == N_K)
                inductiva[k] = 1;
        }
        int8_t *memo = xmalloc((size_t)g.n + 1);
        for (int cambio = 1; cambio;) {
            // Una candidata deja de serlo si la leen la condición o el valor nuevo de una ranura del núcleo.
            cambio = 0;
            memset(memo, -1, (size_t)g.n + 1);
            int leida = guarda >= 0 && depende(&g, guarda, inductiva, memo);
            for (int k = 0; k < K && !leida; k++)
                if (f->clase[k] == R_NUCLEO && !inductiva[k]) leida = depende(&g, sal[k], inductiva, memo);
            if (leida) {
                // Sin saber cuál, se renuncia a todas: el ciclo no se detectará, pero el resultado no cambia.
                for (int k = 0; k < K; k++) cambio |= inductiva[k], inductiva[k] = 0;
            }
        }
        free(memo);
        f->nucleo = f->induccion = 0;
        for (int k = 0; k < K; k++) {
            if (f->clase[k] == R_INVARIANTE) continue;
            if (inductiva[k]) {
                f->clase[k] = R_INDUCCION;
                f->induccion++;
            } else
                f->nucleo++;
        }
        // Salidas del programa: el valor nuevo de cada ranura (sin la selección, si hay condición común)
        // y, al final, la propia condición.
        int *fin = xmalloc(sizeof(int) * (size_t)(K + 1));
        for (int k = 0; k < K; k++) {
            const Nodo *x = g.v + sal[k];
            fin[k] = guarda >= 0 && f->clase[k] != R_INVARIANTE ? x->b : sal[k];
        }
        // Las invariantes no necesitan registro propio.
        Prog pr;
        VEC(int) lista = {0};
        for (int k = 0; k < K; k++)
            if (f->clase[k] != R_INVARIANTE) vec_push(lista, fin[k]);
        if (guarda >= 0) vec_push(lista, guarda);
        programar(&g, lista.v, (int)lista.n, K, 0, &pr);
        // Registros propios para las ranuras que cambian (no para la condición).
        int nreg = pr.nreg;
        VEC(Ins) extra = {0};
        int cuantas = (int)lista.n - (guarda >= 0);
        for (int i = 0; i < cuantas; i++) {
            int r = pr.sal[i], repetido = 0;
            for (int j = 0; j < i; j++) repetido |= pr.sal[j] == r;
            int op = g.v[lista.v[i]].op;
            if (op == N_ENT || op == N_K || repetido) {
                Ins in = {N_MOV, nreg++, r, 0, 0, 0};
                vec_push(extra, in);
                pr.sal[i] = in.d;
            }
        }
        if (extra.n) {
            pr.ins = xrealloc(pr.ins, sizeof(Ins) * (size_t)(pr.n + (int)extra.n));
            memcpy(pr.ins + pr.n, extra.v, sizeof(Ins) * extra.n);
            pr.n += (int)extra.n;
            pr.nreg = nreg;
        }
        free(extra.v);
        fundir(&pr, -1);
        f->cuerpo = pr;
        f->guarda = guarda >= 0 ? pr.sal[lista.n - 1] : -1;
        f->K = K;
        free(lista.v);
        free(fin);
        free(sal);
    }
    free(p);
    free(g.v);
    free(g.tabla);
    return ok;
}

Funcion *funcion_compilar(Doc *d, const Obj *o) {
    if (!es_flujo(o) || num(dic_get(d, o, "FunctionType"), -1) != 4) return NULL;
    Obj *dom = dic_get(d, o, "Domain"), *ran = dic_get(d, o, "Range");
    if (!es_lista(dom) || !es_lista(ran) || dom->lista.n < 2 || ran->lista.n < 2 || dom->lista.n % 2 || ran->lista.n % 2 ||
        dom->lista.n > 2 * MAX_ES || ran->lista.n > 2 * MAX_ES)
        return NULL;
    Funcion *f = xcalloc(1, sizeof *f);
    f->m = dom->lista.n / 2;
    f->nsal = ran->lista.n / 2;
    f->guarda = -1;
    double v[2 * MAX_ES];
    int ok = lista_nums(d, dom, v, 2 * f->m);
    for (int i = 0; ok && i < f->m; i++) f->dom[i][0] = v[2 * i], f->dom[i][1] = v[2 * i + 1];
    ok = ok && lista_nums(d, ran, v, 2 * f->nsal);
    for (int i = 0; ok && i < f->nsal; i++) f->ran[i][0] = v[2 * i], f->ran[i][1] = v[2 * i + 1];
    size_t n = 0;
    uint8_t *texto = ok ? flujo_datos(d, o, &n, (size_t)64 << 20) : NULL;
    Arena a = {0};
    Lista *prog = NULL;
    if (texto) {
        const uint8_t *p = texto, *fin = texto + n;
        while (p < fin && es_blanco(*p)) p++;
        if (p < fin && *p == '{') {
            p++;
            Tiradas *tiradas = xcalloc(1, sizeof *tiradas);
            prog = leer_lista(&a, tiradas, &p, fin, 0, &f->nops);
            free(tiradas);
        }
    }
    ok = prog != NULL;
    uint8_t tipos_ent[MAX_ES];
    memset(tipos_ent, TY_NUM, sizeof tipos_ent);
    Grafo g = {0};
    Pila *pila = xcalloc(1, sizeof *pila);
    int ini = 0, periodo = 0, veces = ok ? buscar_repeticion(prog, &ini, &periodo) : 0;
    // Si la repetición literal cubre poco del programa, buscar también bloques equivalentes.
    // En ese caso `periodo` mide solo la primera vuelta y `desde` marca el inicio del sufijo.
    int desde = ini + periodo * veces;
    if (ok && desde - ini < prog->n / 2) {
        int equivalentes = repetir_condicionales(prog, tipos_ent, f->m, &ini, &periodo, &desde);
        if (equivalentes) veces = equivalentes;
    }
    if (ok && veces) {
        // previo | cuerpo x veces | final
        Sim s = {&g, tipos_ent, f->m, 0};
        int bien = ejecutar(&s, pila, prog->v, ini) && pila->n <= MAX_PILA / 2;
        // Pila al entrar en el bucle: lo que queda de las entradas (por debajo) y lo que ha puesto el previo.
        int resto = f->m - pila->ent, D = resto + pila->n;
        int *sal = xmalloc(sizeof(int) * (size_t)(D + 1));
        uint8_t *tipos = xmalloc((size_t)D + 1);
        if (bien) {
            for (int j = 0; j < resto; j++) sal[j] = nodo(&g, N_ENT, TY_NUM, f->m - 1 - j, 0, 0, 0);
            for (int j = 0; j < pila->n; j++) sal[resto + j] = pila->v[j];
            for (int k = 0; k < D; k++) tipos[k] = g.v[sal[D - 1 - k]].tipo;
            bien = compilar_cuerpo(f, prog->v + ini, periodo, tipos, D);
        }
        if (bien) {
            programar(&g, sal, D, f->m, 0, &f->previo);
            fundir(&f->previo, -1);
            // El final parte de la pila tal como queda tras el bucle: D ranuras con los mismos tipos.
            Grafo g2 = {0};
            Sim s2 = {&g2, tipos, D, 0};
            Pila *p2 = xcalloc(1, sizeof *p2);
            bien = ejecutar(&s2, p2, prog->v + desde, prog->n - desde);
            // Las salidas son los últimos valores de la pila; si faltan, se toman de las ranuras de entrada.
            if (bien && p2->n < f->nsal) bien = asegurar(&s2, p2, f->nsal);
            for (int i = 0; bien && i < f->nsal; i++) bien = g2.v[p2->v[p2->n - f->nsal + i]].tipo == TY_NUM;
            if (bien) {
                programar(&g2, p2->v + p2->n - f->nsal, f->nsal, D, 0, &f->final);
                fundir(&f->final, -1);
            }
            free(p2);
            free(g2.v);
            free(g2.tabla);
        }
        if (bien) {
            f->bucle = 1;
            f->rep = veces;
            f->D = D;
#ifdef CON_JIT
            // Registro con el valor nuevo de la primera ranura del núcleo, que es la que vigila el detector de ciclos.
            int reg_nucleo = -1;
            for (int k = 0, c = 0; k < f->K && reg_nucleo < 0; k++) {
                if (f->clase[k] == R_INVARIANTE) continue;
                if (f->clase[k] == R_NUCLEO) reg_nucleo = f->cuerpo.sal[c];
                c++;
            }
            jit_compilar(&f->cuerpo, f->guarda, f->nucleo > 0 && f->nucleo <= 8 ? reg_nucleo : -1, &f->jit);
#endif
        } else {
            prog_liberar(&f->previo);
            prog_liberar(&f->cuerpo);
            prog_liberar(&f->final);
        }
        free(sal);
        free(tipos);
    }
    if (ok && !f->bucle) {
        // Sin bucle: el programa entero como una sola expresión.
        free(g.v);
        free(g.tabla);
        memset(&g, 0, sizeof g);
        memset(pila, 0, sizeof *pila);
        Sim s = {&g, tipos_ent, f->m, 0};
        ok = ejecutar(&s, pila, prog->v, prog->n) && pila->n >= f->nsal && g.n <= 4000;
        for (int i = 0; ok && i < f->nsal; i++) ok = g.v[pila->v[pila->n - f->nsal + i]].tipo == TY_NUM;
        if (ok) {
            programar(&g, pila->v + pila->n - f->nsal, f->nsal, f->m, 0, &f->previo);
            fundir(&f->previo, -1);
        }
    }
    free(pila);
    free(g.v);
    free(g.tabla);
    free(texto);
    arena_liberar(&a);
    if (!ok) {
        funcion_liberar(f);
        return NULL;
    }
    return f;
}

// --------------------------------------------------------------------------------- evaluación

// Filas de trabajo de un programa: un vector de CARRILES valores por registro.
typedef struct {
    double **R;
    double *mem;
} Filas;

static Filas filas_nuevas(const Prog *p) {
    Filas f;
    f.R = xmalloc(sizeof(double *) * (size_t)(p->nreg + 1));
    f.mem = xcalloc((size_t)(p->nreg + 1) * CARRILES, sizeof(double));
    for (int r = 0; r < p->nreg; r++) f.R[r] = f.mem + (size_t)r * CARRILES;
    for (int k = 0; k < p->nk; k++)
        for (int i = 0; i < CARRILES; i++) f.R[p->reg_k[k]][i] = p->val_k[k];
    return f;
}
static void filas_liberar(Filas *f) {
    free(f->R);
    free(f->mem);
}

static inline double recortar(double x, const double *lim) {
    // Un NaN se queda en el mínimo.
    return x > lim[0] ? (x < lim[1] ? x : lim[1]) : lim[0];
}

// Evaluador: una máquina con CARRILES puntos en marcha a la vez. Los puntos entran según van quedando carriles
// libres y salen cuando terminan, cada uno a su ritmo; entre una tanda de puntos y la siguiente los carriles
// siguen ocupados, de modo que solo se trabaja con pocos al final de todo.
struct Evaluador {
    const Funcion *f;
    FuncionSalida salida;
    void *ctx;
    Filas previo, cuerpo, final;
    double *mem;
    double **st;       // estado: st[j] es la ranura j de la pila contada desde el fondo
    double **guard;    // estado guardado por el detector de ciclos, por ranura que toca el cuerpo
    double **hecho;    // estados finales a la espera del programa final
    double **pend;     // estados iniciales que dejó el previo, aún sin carril
    double *sal[MAX_ES];
    uint32_t *enteros;
    uint32_t *fin_r, *punto_r, *guard_r, *ini_r;
    uint32_t *dest;    // punto de cada carril
    uint32_t *hdest;
    uint64_t *ev;      // sucesos de cada carril en la vuelta en curso
    int nh, na;        // estados terminados en espera y carriles en marcha
    uint32_t ronda;
    uint32_t prox;     // próxima vuelta en que hay que mirar los contadores de los carriles
    int nuevo[MAX_ES + 8], cambia[MAX_ES + 8], nc, nucleo[8], nn, brent;
};

// Termina los puntos acabados: programa final, recorte a /Range y entrega.
static void vaciar_hechos(Evaluador *m) {
    const Funcion *f = m->f;
    if (!m->nh) return;
    for (int j = 0; j < f->D; j++) memcpy(m->final.R[f->D - 1 - j], m->hecho[j], sizeof(double) * (size_t)m->nh);
    correr(&f->final, m->final.R, m->nh);
    for (int k = 0; k < f->nsal; k++) {
        const double *r = m->final.R[f->final.sal[k]];
        double *d = m->sal[k];
        for (int i = 0; i < m->nh; i++) d[i] = recortar(r[i], f->ran[k]);
    }
    m->salida(m->ctx, m->hdest, m->sal, m->nh);
    m->nh = 0;
}

Evaluador *evaluador_nuevo(const Funcion *f, FuncionSalida salida, void *ctx) {
    Evaluador *m = xcalloc(1, sizeof *m);
    int B = CARRILES;
    m->f = f;
    m->salida = salida;
    m->ctx = ctx;
    m->previo = filas_nuevas(&f->previo);
    if (!f->bucle) {
        m->mem = xmalloc(sizeof(double) * (size_t)B * (size_t)f->nsal);
        for (int k = 0; k < f->nsal; k++) m->sal[k] = m->mem + (size_t)k * B;
        return m;
    }
    int D = f->D, K = f->K;
    m->cuerpo = filas_nuevas(&f->cuerpo);
    m->final = filas_nuevas(&f->final);
    m->mem = xcalloc((size_t)B * (size_t)(2 * D + K + 1 + f->nsal), sizeof(double));
    m->st = xmalloc(sizeof(double *) * (size_t)(3 * D + K + 3));
    m->guard = m->st + D;
    m->hecho = m->guard + K + 1;
    m->pend = m->hecho + D + 1;
    for (int j = 0; j < D; j++) m->st[j] = m->mem + (size_t)j * B, m->hecho[j] = m->mem + (size_t)(D + j) * B;
    for (int k = 0; k < K; k++) m->guard[k] = m->mem + (size_t)(2 * D + k) * B;
    for (int k = 0; k < f->nsal; k++) m->sal[k] = m->mem + (size_t)(2 * D + K + 1 + k) * B;
    m->enteros = xcalloc((size_t)B * 6, sizeof(uint32_t));
    m->fin_r = m->enteros;
    m->punto_r = m->enteros + B;
    m->ini_r = m->enteros + 2 * B;
    m->dest = m->enteros + 3 * B;
    m->hdest = m->enteros + 4 * B;
    m->guard_r = m->enteros + 5 * B;
    m->ev = xmalloc(sizeof(uint64_t) * (size_t)B);
    m->prox = (uint32_t)-1;
    // Las ranuras que toca el cuerpo son sus registros de entrada: comparten fila con el estado.
    for (int k = 0; k < K; k++) m->cuerpo.R[k] = m->st[D - 1 - k];
    // Registro donde el cuerpo deja el valor nuevo de cada ranura que cambia.
    for (int k = 0; k < K; k++)
        if (f->clase[k] != R_INVARIANTE) {
            m->nuevo[m->nc] = f->cuerpo.sal[m->nc];
            m->cambia[m->nc++] = k;
            if (f->clase[k] == R_NUCLEO && m->nn < 8) m->nucleo[m->nn++] = k;
        }
    m->brent = f->nucleo > 0 && f->nucleo <= 8;
    return m;
}

// Una pasada del cuerpo por todos los carriles en marcha, y lo que haya que hacer con los que terminan.
static void ronda(Evaluador *m) {
    const Funcion *f = m->f;
    const int D = f->D, K = f->K, B = CARRILES, nc = m->nc, nn = m->nn, na = m->na;
    const int *nuevo = m->nuevo, *cambia = m->cambia, *nucleo = m->nucleo;
    const double nan = NAN;
    uint32_t ahora = ++m->ronda;
    uint64_t *restrict ev = m->ev;
    const int ng = (na + 15) / 16;
    if (f->jit.fn)
        f->jit.fn(m->cuerpo.R, (na + 1) / 2, ev, m->brent ? m->guard[nucleo[0]] : NULL);
    else
        correr(&f->cuerpo, m->cuerpo.R, na);
    // Intercambiar filas: lo nuevo pasa a ser el estado y lo anterior queda en el registro de salida.
    for (int c = 0; c < nc; c++) {
        int k = cambia[c];
        double *t = m->st[D - 1 - k];
        m->st[D - 1 - k] = m->cuerpo.R[nuevo[c]];
        m->cuerpo.R[nuevo[c]] = t;
        m->cuerpo.R[k] = m->st[D - 1 - k];
    }
    // Sucesos: 1 termina (punto fijo o se acabaron las vueltas), 2 ciclo detectado, 4 toca guardar estado,
    // 8 terminó por punto fijo. Los de los valores se miran en todas las vueltas; los de los contadores (se
    // acabaron las vueltas, toca guardar), solo en la vuelta en que le toca al primero de ellos. Los carriles
    // van en grupos de 16 y `grupos` lleva un bit por cada uno en el que ha pasado algo: suelen ser pocos.
    uint32_t grupos = 0;
    // Del núcleo solo se compara aquí la primera ranura; si coincide, el resto se mira al atender el suceso.
    const double *restrict nx = m->brent ? m->st[D - 1 - nucleo[0]] : NULL, *restrict ny = m->brent ? m->guard[nucleo[0]] : NULL;
    if (f->jit.fn && f->jit.sucesos) {
        // El código compilado ya ha dejado los sucesos de los valores en `ev`.
        for (int g = 0; g < ng; g++) {
            uint64_t alguno = 0;
            for (int i = 16 * g; i < 16 * g + 16; i++) alguno |= ev[i];
            grupos |= (uint32_t)(alguno != 0) << g;
        }
    } else if (f->guarda >= 0) {
        const double *restrict gd = m->cuerpo.R[f->guarda];
        // (Las filas tienen CARRILES valores: los grupos se recorren enteros y lo que sobra se descarta después.)
        for (int g = 0; g < ng; g++) {
            uint64_t alguno = 0;
#if defined(__aarch64__) && !defined(SIN_NEON)
            const uint64x2_t nueve = vdupq_n_u64(9), dos = vdupq_n_u64(2);
            uint64x2_t acc = vdupq_n_u64(0);
            for (int i = 16 * g; i < 16 * g + 16; i += 2) {
                uint64x2_t e = vandq_u64(vceqzq_f64(vld1q_f64(gd + i)), nueve);
                if (nx) e = vorrq_u64(e, vandq_u64(vceqq_f64(vld1q_f64(nx + i), vld1q_f64(ny + i)), dos));
                vst1q_u64(ev + i, e);
                acc = vorrq_u64(acc, e);
            }
            alguno = vgetq_lane_u64(acc, 0) | vgetq_lane_u64(acc, 1);
#else
            for (int i = 16 * g; i < 16 * g + 16; i++) {
                uint64_t e = (gd[i] == 0 ? 9u : 0u) | (nx && nx[i] == ny[i] ? 2u : 0u);
                ev[i] = e;
                alguno |= e;
            }
#endif
            grupos |= (uint32_t)(alguno != 0) << g;
        }
    } else {
        // Sin condición común: punto fijo si ninguna ranura ha cambiado.
        for (int i = 0; i < 16 * ng; i++) ev[i] = 1;
        for (int c = 0; c < nc; c++) {
            const double *restrict x = m->st[D - 1 - cambia[c]], *restrict y = m->cuerpo.R[nuevo[c]];
            for (int i = 0; i < 16 * ng; i++) ev[i] &= x[i] == y[i];
        }
        if (nx)
            for (int i = 0; i < 16 * ng; i++) ev[i] |= nx[i] == ny[i] ? 2u : 0u;
        for (int g = 0; g < ng; g++) {
            uint64_t alguno = 0;
            for (int i = 16 * g; i < 16 * g + 16; i++) alguno |= ev[i];
            grupos |= (uint32_t)(alguno != 0) << g;
        }
    }
    int toca_fin = ahora == m->prox, contadores = toca_fin || !(ahora & (PASO_GUARDA - 1));
    if (contadores) {
        const uint32_t *restrict fr = m->fin_r, *restrict pr = m->punto_r;
        for (int g = 0; g < ng; g++) {
            uint64_t alguno = 0;
            for (int i = 16 * g; i < 16 * g + 16; i++) {
                uint64_t e = (fr[i] == ahora ? 1u : 0u) | (pr[i] == ahora ? 4u : 0u);
                ev[i] |= e;
                alguno |= e;
            }
            grupos |= (uint32_t)(alguno != 0) << g;
        }
    }
    // De arriba abajo: al compactar se trae el último carril, que ya está atendido.
    while (grupos) {
        int g = 31 - __builtin_clz(grupos);
        grupos &= ~((uint32_t)1 << g);
        for (int i = MIN(m->na, 16 * g + 16) - 1; i >= 16 * g; i--) {
            unsigned e = (unsigned)ev[i];
            if (!e) continue;
            if (e & 2)
                for (int k = 1; k < nn; k++)
                    if (m->st[D - 1 - nucleo[k]][i] != m->guard[nucleo[k]][i]) e &= ~2u;
            int termina = e & 1;
            if (!termina && (e & 2)) {
                // El núcleo ha vuelto al estado guardado: el resto de las vueltas repiten este ciclo.
                uint32_t periodo = ahora - m->guard_r[i];
                uint32_t quedan = m->fin_r[i] - ahora, saltos = periodo ? quedan / periodo : 0;
                int exacto = saltos > 0;
                for (int k = 0; k < K && exacto; k++) {
                    if (f->clase[k] != R_INDUCCION) continue;
                    double valor = m->st[D - 1 - k][i], paso = valor - m->guard[k][i];
                    exacto = valor == floor(valor) && paso == floor(paso) && fabs(valor + paso * saltos) < 9e15;
                }
                if (exacto) {
                    for (int k = 0; k < K; k++)
                        if (f->clase[k] == R_INDUCCION) m->st[D - 1 - k][i] += (m->st[D - 1 - k][i] - m->guard[k][i]) * saltos;
                    m->fin_r[i] -= saltos * periodo;
                    termina = m->fin_r[i] == ahora;
                    // Si no termina ya, lo hará en una vuelta que puede no ser la que se esperaba.
                    if (!termina && !toca_fin && m->fin_r[i] - ahora - 1 < m->prox - ahora - 1) m->prox = m->fin_r[i];
                }
                // Ya no hace falta vigilar este carril.
                for (int k = 0; k < nn; k++) m->guard[nucleo[k]][i] = nan;
                m->punto_r[i] = ahora - 1;
            } else if (!termina && (e & 4)) {
                // Guardar el estado. La siguiente vez, cuando el punto tenga la mitad más de edad: bastante
                // espacio para que quepa un ciclo largo y poca espera desde que el estado deja de cambiar.
                // Siempre en una vuelta múltiplo de PASO_GUARDA, para que los carriles coincidan.
                for (int k = 0; k < K; k++) m->guard[k][i] = m->st[D - 1 - k][i];
                m->guard_r[i] = ahora;
                m->punto_r[i] = (ahora + (ahora - m->ini_r[i] + 1) / 2 + PASO_GUARDA - 1) & ~(uint32_t)(PASO_GUARDA - 1);
            }
            if (!termina) continue;
            // Estado final. Si terminó por punto fijo, la última pasada no cuenta: vale el estado anterior.
            for (int j = 0; j < D; j++) m->hecho[j][m->nh] = m->st[j][i];
            if (e & 8)
                for (int c = 0; c < nc; c++) m->hecho[D - 1 - cambia[c]][m->nh] = m->cuerpo.R[nuevo[c]][i];
            m->hdest[m->nh++] = m->dest[i];
            if (m->nh == B) vaciar_hechos(m);
            // Ocupar el hueco con el último carril activo.
            int u = --m->na;
            if (i != u) {
                for (int j = 0; j < D; j++) m->st[j][i] = m->st[j][u];
                for (int k = 0; k < K; k++) m->guard[k][i] = m->guard[k][u];
                m->fin_r[i] = m->fin_r[u];
                m->punto_r[i] = m->punto_r[u];
                m->guard_r[i] = m->guard_r[u];
                m->ini_r[i] = m->ini_r[u];
                m->dest[i] = m->dest[u];
            }
        }
    }
    // Próxima vuelta en que a algún carril se le acaban las vueltas. (Guardar estado toca siempre en vueltas
    // múltiplo de PASO_GUARDA, que se miran todas.)
    if (toca_fin) {
        uint32_t falta = UINT32_MAX;
        const uint32_t *restrict fr = m->fin_r;
        for (int i = 0; i < m->na; i++) falta = MIN(falta, fr[i] - ahora - 1);
        m->prox = falta == UINT32_MAX ? ahora - 1 : ahora + falta + 1;
    }
}

void evaluador_poner(Evaluador *m, const double *const *ent, const uint32_t *destino, size_t n) {
    const Funcion *f = m->f;
    const int B = CARRILES;
    if (!f->bucle) {
        for (size_t ini = 0; ini < n; ini += CARRILES) {
            int k = (int)MIN((size_t)CARRILES, n - ini);
            for (int e = 0; e < f->m; e++) {
                double *d = m->previo.R[f->m - 1 - e];
                const double *x = ent[e] + ini;
                for (int i = 0; i < k; i++) d[i] = recortar(x[i], f->dom[e]);
            }
            correr(&f->previo, m->previo.R, k);
            for (int s = 0; s < f->nsal; s++) {
                const double *x = m->previo.R[f->previo.sal[s]];
                double *d = m->sal[s];
                for (int i = 0; i < k; i++) d[i] = recortar(x[i], f->ran[s]);
            }
            m->salida(m->ctx, destino + ini, m->sal, k);
        }
        return;
    }
    const int D = f->D, nn = m->nn;
    const double nan = NAN;
    size_t sig = 0;      // siguiente punto por empezar
    int np = 0, ip = 0;  // estados iniciales ya calculados por el previo y cuántos se han repartido
    for (;;) {
        // Rellenar los carriles libres con puntos nuevos.
        while (m->na < B) {
            if (ip == np) {
                if (sig >= n) return;  // los carriles que quedan en marcha siguen con la tanda siguiente
                np = (int)MIN((size_t)B, n - sig);
                for (int e = 0; e < f->m; e++) {
                    // La entrada e es la ranura m - 1 - e contando desde la cima.
                    double *r = m->previo.R[f->m - 1 - e];
                    const double *x = ent[e] + sig;
                    for (int i = 0; i < np; i++) r[i] = recortar(x[i], f->dom[e]);
                }
                correr(&f->previo, m->previo.R, np);
                for (int j = 0; j < D; j++) m->pend[j] = m->previo.R[f->previo.sal[j]];
                ip = 0;
                sig += (size_t)np;
            }
            int na = m->na, cuantos = MIN(B - na, np - ip);
            for (int j = 0; j < D; j++) memcpy(m->st[j] + na, m->pend[j] + ip, sizeof(double) * (size_t)cuantos);
            for (int i = 0; i < cuantos; i++) {
                m->dest[na + i] = destino[sig - (size_t)np + (size_t)ip + (size_t)i];
                m->ini_r[na + i] = m->ronda;
                m->fin_r[na + i] = m->ronda + (uint32_t)f->rep;
                m->punto_r[na + i] = (m->ronda + EDAD_BRENT + PASO_GUARDA - 1) & ~(uint32_t)(PASO_GUARDA - 1);
                m->guard_r[na + i] = m->ronda;
                for (int k = 0; k < nn; k++) m->guard[m->nucleo[k]][na + i] = nan;
            }
            // A los carriles nuevos se les pueden acabar las vueltas antes que a los demás.
            if (cuantos && (uint32_t)f->rep - 1 < m->prox - m->ronda - 1) m->prox = m->ronda + (uint32_t)f->rep;
            ip += cuantos;
            m->na += cuantos;
        }
        ronda(m);
    }
}

void evaluador_terminar(Evaluador *m) {
    if (m->f->bucle) {
        while (m->na) ronda(m);
        vaciar_hechos(m);
        filas_liberar(&m->cuerpo);
        filas_liberar(&m->final);
        free(m->st);
        free(m->enteros);
        free(m->ev);
    }
    filas_liberar(&m->previo);
    free(m->mem);
    free(m);
}

// Entrega de `funcion_evaluar`: cada valor, a su sitio en las listas de quien llamó.
static void a_listas(void *ctx, const uint32_t *destino, double *const *sal, int n) {
    struct {
        double *const *sal;
        int nsal;
    } *l = ctx;
    for (int k = 0; k < l->nsal; k++)
        for (int i = 0; i < n; i++) l->sal[k][destino[i]] = sal[k][i];
}

void funcion_evaluar(const Funcion *f, const double *const *ent, double *const *sal, size_t n) {
    struct {
        double *const *sal;
        int nsal;
    } l = {sal, f->nsal};
    uint32_t *destino = xmalloc(sizeof(uint32_t) * (n + 1));
    for (size_t i = 0; i < n; i++) destino[i] = (uint32_t)i;
    Evaluador *m = evaluador_nuevo(f, a_listas, &l);
    evaluador_poner(m, ent, destino, n);
    evaluador_terminar(m);
    free(destino);
}
