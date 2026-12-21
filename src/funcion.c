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
    int param_pos;   // índice del token numérico sustituido por el parámetro (si param_slot > 0)
    int param_slot;  // > 0: ranura N_ENT usada para el parámetro variable de la vuelta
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
            if (s->param_slot > 0 && i == s->param_pos)
                meter(s, p, nodo(g, N_ENT, TY_NUM, s->param_slot, 0, 0, 0));
            else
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
// Si `desde_idx == 0`, el primer grupo de `paso_ifs` condicionales queda en el prefijo (fija los tipos
// y la profundidad de entrada); si `desde_idx > 0`, los tipos y profundidad ya vienen dados por la etapa
// anterior y el bucle empieza en `desde_idx`.
static int repetir_condicionales_en(const Lista *l, int desde_idx, const uint8_t *entradas, int nent, int paso_ifs,
                                    int *ini, int *periodo, int *desde) {
    Grafo g = {0};
    Sim s = {&g, entradas, nent, 0, 0, 0};
    Pila p = {0};
    int salida[MAX_PILA], inicio = desde_idx, veces = 0, largo = 0, fin = desde_idx, visto_pref = desde_idx > 0;
    uint8_t tipos[MAX_PILA];
    if (desde_idx > 0) memcpy(tipos, entradas, (size_t)nent);
    enum { VISTOS = 64 };
    struct {
        int ini, n;
        uint64_t huella;
    } vistos[VISTOS];
    int nvistos = 0, cuenta_if = 0;
    for (int i = desde_idx; i < l->n; i++) {
        if (l->v[i].clase != 1 || (l->v[i].op != P_IF && l->v[i].op != P_IFELSE)) continue;
        if (++cuenta_if < paso_ifs) continue;
        cuenta_if = 0;
        int n = i + 1 - fin;
        uint64_t hb = 11;
        for (int k = fin; k <= i; k++) hb = mezclar(hb, l->v[k].huella);
        if (visto_pref && veces) {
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
        if (!visto_pref) {
            visto_pref = 1;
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
    if (veces < 4) return 0;
    *ini = inicio;
    *periodo = largo;
    *desde = fin;
    return veces;
}

// Empareja estructuralmente dos grafos permitiendo una única constante que difiera (el parámetro por vuelta).
static int emparejar_param(const Grafo *g1, int id1, const Grafo *g2, int id2,
                           int *hay_p, double *p1, double *p2, int prof) {
    if (prof > 64) return 0;
    const Nodo *x = g1->v + id1, *y = g2->v + id2;
    if (x->op != y->op || x->tipo != y->tipo) return 0;
    if (x->op == N_ENT) return x->a == y->a;
    if (x->op == N_K) {
        if (x->k == y->k) return 1;
        if (!*hay_p) {
            *hay_p = 1;
            *p1 = x->k;
            *p2 = y->k;
            return 1;
        }
        return x->k == *p1 && y->k == *p2;
    }
    int ar = aridad(x->op);
    if (ar == 1) return emparejar_param(g1, x->a, g2, y->a, hay_p, p1, p2, prof + 1);
    if (ar == 2) {
        int hp = *hay_p; double a1 = *p1, a2 = *p2;
        if (emparejar_param(g1, x->a, g2, y->a, hay_p, p1, p2, prof + 1) &&
            emparejar_param(g1, x->b, g2, y->b, hay_p, p1, p2, prof + 1))
            return 1;
        if (x->op == N_ADD || x->op == N_MUL || x->op == N_EQ || x->op == N_NE) {
            *hay_p = hp; *p1 = a1; *p2 = a2;
            return emparejar_param(g1, x->a, g2, y->b, hay_p, p1, p2, prof + 1) &&
                   emparejar_param(g1, x->b, g2, y->a, hay_p, p1, p2, prof + 1);
        }
        return 0;
    }
    return emparejar_param(g1, x->a, g2, y->a, hay_p, p1, p2, prof + 1) &&
           emparejar_param(g1, x->b, g2, y->b, hay_p, p1, p2, prof + 1) &&
           emparejar_param(g1, x->c, g2, y->c, hay_p, p1, p2, prof + 1);
}

// Busca un bucle largo cuyas rondas son estructuralmente iguales salvo un único literal numérico que varía
// en cada vuelta (por ejemplo, claves por ronda de una red de Feistel).
static int buscar_bucle_param(const Lista *l, const uint8_t *entradas, int nent,
                              int *ini_out, int *fin_out, int *tpl_ini, int *tpl_n, int *tpl_ppos,
                              double **params_out) {
    if (l->n < 256) return 0;
    int cnt_mod = 0, cnt_idiv = 0;
    for (int i = 0; i < l->n; i++) {
        if (l->v[i].clase != 1) continue;
        if (l->v[i].op == P_MOD) cnt_mod++;
        else if (l->v[i].op == P_IDIV) cnt_idiv++;
    }
    int delim = cnt_mod >= 64 ? P_MOD : cnt_idiv >= 64 ? P_IDIV : -1;
    if (delim < 0) return 0;

    // Localizar los tres primeros delimitadores: [0..d0] fija los tipos de pila; (d0..d1] y (d1..d2] definen la plantilla.
    int d[3], nd = 0;
    for (int i = 0; i < l->n && nd < 3; i++)
        if (l->v[i].clase == 1 && l->v[i].op == delim) d[nd++] = i;
    if (nd < 3) return 0;

    Grafo gp = {0};
    Sim sp = {&gp, entradas, nent, 0, 0, 0};
    Pila pp = {0};
    if (!ejecutar(&sp, &pp, l->v, d[0] + 1)) { free(gp.v); free(gp.tabla); return 0; }
    int D = nent - pp.ent + pp.n;
    if (D <= 0 || D > 16 || !asegurar(&sp, &pp, D)) { free(gp.v); free(gp.tabla); return 0; }
    uint8_t tipos[MAX_PILA];
    for (int j = 0; j < D; j++) tipos[j] = gp.v[pp.v[D - 1 - j]].tipo;
    free(gp.v);
    free(gp.tabla);

    // Ejecutar ronda 1 y ronda 2 para encontrar la posición del parámetro variable.
    int r1_ini = d[0] + 1, r1_n = d[1] - d[0];
    int r2_ini = d[1] + 1, r2_n = d[2] - d[1];
    Grafo g1 = {0}, g2 = {0};
    Sim s1 = {&g1, tipos, D, 0, 0, 0}, s2 = {&g2, tipos, D, 0, 0, 0};
    Pila p1 = {0}, p2 = {0};
    int ok = ejecutar(&s1, &p1, l->v + r1_ini, r1_n) && p1.n == p1.ent && asegurar(&s1, &p1, D) &&
             ejecutar(&s2, &p2, l->v + r2_ini, r2_n) && p2.n == p2.ent && asegurar(&s2, &p2, D);
    int hay_p = 0;
    double v1 = 0, v2 = 0;
    for (int j = 0; ok && j < D; j++)
        ok = emparejar_param(&g1, p1.v[j], &g2, p2.v[j], &hay_p, &v1, &v2, 0);
    free(g1.v); free(g1.tabla);
    free(g2.v); free(g2.tabla);
    if (!ok || !hay_p) return 0;

    // Encontrar qué token de la ronda 1 aporta `v1` y construir el grafo canónico de plantilla con N_ENT(D).
    int ppos1 = -1;
    for (int k = 0; k < r1_n; k++)
        if (l->v[r1_ini + k].clase == 0 && l->v[r1_ini + k].v == v1) { ppos1 = k; break; }
    if (ppos1 < 0) return 0;

    Grafo gt = {0};
    uint8_t tipos_p[MAX_PILA];
    memcpy(tipos_p, tipos, (size_t)D);
    tipos_p[D] = TY_NUM;
    Sim st = {&gt, tipos_p, D, 0, ppos1, D};
    Pila pt = {0};
    if (!ejecutar(&st, &pt, l->v + r1_ini, r1_n) || pt.n != pt.ent || !asegurar(&st, &pt, D)) {
        free(gt.v); free(gt.tabla);
        return 0;
    }
    int sal_tpl[16];
    memcpy(sal_tpl, pt.v, sizeof(int) * (size_t)D);

    // Recorrer todas las rondas desde r1_ini usando caché de formas ya comprobadas.
    enum { VISTOS_P = 64 };
    struct {
        int ini, n, ppos;
        uint64_t huella;
    } vp[VISTOS_P];
    int nvp = 0;
    VEC(double) params = {0};
    int cur = r1_ini, fin = r1_ini;
    for (int i = r1_ini; i < l->n; i++) {
        if (l->v[i].clase != 1 || l->v[i].op != delim) continue;
        int n = i + 1 - cur;
        // Huella estructural: los números se comodinan con un valor fijo.
        uint64_t hs = 17;
        for (int k = 0; k < n; k++) {
            const Item *it = l->v + cur + k;
            hs = mezclar(hs, it->clase == 0 ? 0x55AA55AAull : it->huella);
        }
        int enc = 0;
        for (int q = 0; q < nvp && !enc; q++) {
            if (vp[q].huella != hs || vp[q].n != n) continue;
            int eq = 1;
            for (int k = 0; k < n && eq; k++) {
                if (k == vp[q].ppos) eq = l->v[cur + k].clase == 0;
                else eq = iguales(l->v + vp[q].ini + k, l->v + cur + k);
            }
            if (eq) {
                vec_push(params, l->v[cur + vp[q].ppos].v);
                enc = 1;
            }
        }
        if (!enc) {
            // Forma nueva (por ejemplo, otra plantilla de Pluma): probar cada token numérico contra la plantilla.
            int ppos = -1;
            for (int cand = 0; cand < n && ppos < 0; cand++) {
                if (l->v[cur + cand].clase != 0) continue;
                int gn_antes = gt.n;
                Sim sc = {&gt, tipos_p, D, 0, cand, D};
                Pila pc = {0};
                if (ejecutar(&sc, &pc, l->v + cur, n) && pc.n == pc.ent && asegurar(&sc, &pc, D) &&
                    !memcmp(pc.v, sal_tpl, sizeof(int) * (size_t)D)) {
                    ppos = cand;
                }
                (void)gn_antes;
            }
            if (ppos < 0) break;
            vec_push(params, l->v[cur + ppos].v);
            if (nvp < VISTOS_P) {
                vp[nvp].ini = cur;
                vp[nvp].n = n;
                vp[nvp].ppos = ppos;
                vp[nvp++].huella = hs;
            }
        }
        fin = i + 1;
        cur = fin;
    }
    free(gt.v);
    free(gt.tabla);
    if (params.n < 64) {
        free(params.v);
        return 0;
    }
    *ini_out = r1_ini;
    *fin_out = fin;
    *tpl_ini = r1_ini;
    *tpl_n = r1_n;
    *tpl_ppos = ppos1;
    *params_out = params.v;
    return (int)params.n;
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
enum { CARRILES = 256, MAX_ES = 32, EDAD_BRENT = 32, PASO_GUARDA = 16, MAX_BUCLES = 4 };
enum { R_INVARIANTE, R_NUCLEO, R_INDUCCION };

typedef struct {
    int rep, K;
    int guarda;               // registro del cuerpo con la condición común, o -1
    uint8_t clase[MAX_PILA];  // de cada ranura que toca el cuerpo
    int nucleo, induccion;
    Prog cuerpo;
    Jit jit;                  // código máquina NEON (si es bucle uniforme y se pudo)
    // Bucle parametrizado (una constante distinta por vuelta):
    int nparams;              // 0 o 1
    int param_reg;            // registro de entrada en `cuerpo` donde va params[vuelta]
    double *params;           // rep valores
    int32_t *iparams;         // los mismos como enteros si todos son enteros acotados
    JitParam jit_param;       // código máquina entero 4x (si aplica y pasa la comprobación)
} Bucle;

struct Funcion {
    int m, nsal, nops;
    double dom[MAX_ES][2], ran[MAX_ES][2];
    int nbucles;              // 0: solo previo; > 0: previo, bucles[0..nbucles-1], final
    int D;                    // profundidad de la pila al entrar en los bucles
    Prog previo, final;
    Bucle bucles[MAX_BUCLES];
};

int funcion_entradas(const Funcion *f) { return f->m; }
int funcion_salidas(const Funcion *f) { return f->nsal; }
int funcion_repeticiones(const Funcion *f) {
    int t = 0;
    for (int i = 0; i < f->nbucles; i++) t += f->bucles[i].rep;
    return t;
}
int funcion_operadores(const Funcion *f) { return f->nops; }
int funcion_nativa(const Funcion *f) {
    for (int i = 0; i < f->nbucles; i++)
        if (f->bucles[i].jit.fn || f->bucles[i].jit_param.fn) return 1;
    return 0;
}

static void bucle_liberar(Bucle *b) {
    prog_liberar(&b->cuerpo);
    jit_liberar(&b->jit);
    jit_param_liberar(&b->jit_param);
    free(b->params);
    free(b->iparams);
    memset(b, 0, sizeof *b);
}

void funcion_liberar(Funcion *f) {
    if (!f) return;
    prog_liberar(&f->previo);
    for (int i = 0; i < f->nbucles; i++) bucle_liberar(f->bucles + i);
    prog_liberar(&f->final);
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

// Compila el cuerpo de un bucle uniforme y clasifica sus ranuras. Devuelve 0 si no sirve como bucle.
static int compilar_cuerpo(Bucle *b, const Item *it, int n, const uint8_t *tipos, int D) {
    Grafo g = {0};
    Sim s = {&g, tipos, D, 0, 0, 0};
    Pila *p = xcalloc(1, sizeof *p);
    int ok = ejecutar(&s, p, it, n) && p->n == p->ent && p->n > 0;
    int K = p->n;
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
        // Clasificación para el detector de ciclos. Una ranura de inducción avanza a paso constante
        // (directamente o bajo un condicional `sel(c, k + K, k)`) y ninguna ranura del núcleo depende de ella.
        uint8_t inductiva[MAX_PILA] = {0};
        for (int k = 0; k < K; k++) {
            const Nodo *x = g.v + sal[k];
            b->clase[k] = R_NUCLEO;
            if (x->op == N_ENT && x->a == k) {
                b->clase[k] = R_INVARIANTE;
                continue;
            }
            if (guarda >= 0) x = g.v + x->b;
            else if (x->op == N_SEL && g.v[x->c].op == N_ENT && g.v[x->c].a == k) x = g.v + x->b;
            if ((x->op == N_ADD || x->op == N_SUB) && g.v[x->a].op == N_ENT && g.v[x->a].a == k && g.v[x->b].op == N_K)
                inductiva[k] = 1;
            else if (x->op == N_ADD && g.v[x->b].op == N_ENT && g.v[x->b].a == k && g.v[x->a].op == N_K)
                inductiva[k] = 1;
        }
        int8_t *memo = xmalloc((size_t)g.n + 1);
        for (int cambio = 1; cambio;) {
            cambio = 0;
            memset(memo, -1, (size_t)g.n + 1);
            int leida = guarda >= 0 && depende(&g, guarda, inductiva, memo);
            for (int k = 0; k < K && !leida; k++)
                if (b->clase[k] == R_NUCLEO && !inductiva[k]) leida = depende(&g, sal[k], inductiva, memo);
            if (leida) {
                for (int k = 0; k < K; k++) cambio |= inductiva[k], inductiva[k] = 0;
            }
        }
        free(memo);
        b->nucleo = b->induccion = 0;
        for (int k = 0; k < K; k++) {
            if (b->clase[k] == R_INVARIANTE) continue;
            if (inductiva[k]) {
                b->clase[k] = R_INDUCCION;
                b->induccion++;
            } else
                b->nucleo++;
        }
        int *fin = xmalloc(sizeof(int) * (size_t)(K + 1));
        for (int k = 0; k < K; k++) {
            const Nodo *x = g.v + sal[k];
            fin[k] = guarda >= 0 && b->clase[k] != R_INVARIANTE ? x->b : sal[k];
        }
        Prog pr;
        VEC(int) lista = {0};
        for (int k = 0; k < K; k++)
            if (b->clase[k] != R_INVARIANTE) vec_push(lista, fin[k]);
        if (guarda >= 0) vec_push(lista, guarda);
        programar(&g, lista.v, (int)lista.n, K, 0, &pr);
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
        b->cuerpo = pr;
        b->guarda = guarda >= 0 ? pr.sal[lista.n - 1] : -1;
        b->K = K;
        free(lista.v);
        free(fin);
        free(sal);
    }
    free(p);
    free(g.v);
    free(g.tabla);
    return ok;
}

// Compila el cuerpo de un bucle parametrizado (una constante variable por vuelta en la ranura K).
static int compilar_cuerpo_param(Bucle *b, const Item *it, int n, int ppos, const uint8_t *tipos, int D) {
    Grafo g = {0};
    uint8_t tp[MAX_PILA];
    memcpy(tp, tipos, (size_t)D);
    tp[D] = TY_NUM;
    Sim s = {&g, tp, D, 0, ppos, D};
    Pila *p = xcalloc(1, sizeof *p);
    int ok = ejecutar(&s, p, it, n) && p->n == p->ent && asegurar(&s, p, D);
    for (int k = 0; ok && k < D; k++) ok = g.v[p->v[D - 1 - k]].tipo == tipos[k];
    if (ok) {
        int sal[16];
        for (int k = 0; k < D; k++) sal[k] = p->v[D - 1 - k];
        Prog pr;
        programar(&g, sal, D, D + 1, 1, &pr);
        fundir(&pr, -1);
        b->cuerpo = pr;
        b->guarda = -1;
        b->K = D;
        b->nparams = 1;
        b->param_reg = D;
        for (int k = 0; k < D; k++) b->clase[k] = R_NUCLEO;
        b->nucleo = D;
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

    // 1) Buscar bucles uniformes (uno o varios consecutivos, p. ej. fase sin trampas seguida de fase con trampas).
    int ini = 0, periodo = 0, veces = ok ? buscar_repeticion(prog, &ini, &periodo) : 0;
    int desde = ini + periodo * veces;
    if (ok && desde - ini < prog->n / 2) {
        int i1 = 0, p1 = 0, d1 = 0, v1 = repetir_condicionales_en(prog, 0, tipos_ent, f->m, 1, &i1, &p1, &d1);
        int i2 = 0, p2 = 0, d2 = 0, v2 = repetir_condicionales_en(prog, 0, tipos_ent, f->m, 2, &i2, &p2, &d2);
        // Preferir el bucle que empiece antes si cubre un tramo relevante (p. ej. fase 1 antes de fase 2).
        if (v1 && d1 - i1 > desde - ini && (!v2 || i1 <= i2)) {
            veces = v1; ini = i1; periodo = p1; desde = d1;
        } else if (v2 && d2 - i2 > desde - ini) {
            veces = v2; ini = i2; periodo = p2; desde = d2;
        }
    }
    if (ok && veces) {
        Sim s = {&g, tipos_ent, f->m, 0, 0, 0};
        int bien = ejecutar(&s, pila, prog->v, ini) && pila->n <= MAX_PILA / 2;
        int resto = f->m - pila->ent, D = resto + pila->n;
        int *sal = xmalloc(sizeof(int) * (size_t)(D + 1));
        uint8_t *tipos = xmalloc((size_t)D + 1);
        int nb = 0;
        if (bien) {
            for (int j = 0; j < resto; j++) sal[j] = nodo(&g, N_ENT, TY_NUM, f->m - 1 - j, 0, 0, 0);
            for (int j = 0; j < pila->n; j++) sal[resto + j] = pila->v[j];
            for (int k = 0; k < D; k++) tipos[k] = g.v[sal[D - 1 - k]].tipo;
            f->bucles[0].guarda = -1;
            bien = compilar_cuerpo(f->bucles + 0, prog->v + ini, periodo, tipos, D);
            if (bien) {
                f->bucles[0].rep = veces;
                nb = 1;
            }
        }
        // Encadenar bucles consecutivos si queda mucho programa tras `desde` (p. ej. segundo tramo con otro paso).
        int pos = desde;
        while (bien && nb < MAX_BUCLES && prog->n - pos > 64) {
            int bi = pos, bp = 0, bd = pos, bv = 0;
            for (int paso = 2; paso >= 1; paso--) {
                int ci = 0, cp = 0, cd = 0;
                int cv = repetir_condicionales_en(prog, pos, tipos, D, paso, &ci, &cp, &cd);
                if (cv && ci == pos && cd - ci > bd - bi) {
                    bv = cv; bi = ci; bp = cp; bd = cd;
                }
            }
            if (!bv) break;
            f->bucles[nb].guarda = -1;
            if (!compilar_cuerpo(f->bucles + nb, prog->v + bi, bp, tipos, D)) break;
            f->bucles[nb].rep = bv;
            nb++;
            pos = bd;
        }
        if (bien) {
            programar(&g, sal, D, f->m, 0, &f->previo);
            fundir(&f->previo, -1);
            Grafo g2 = {0};
            Sim s2 = {&g2, tipos, D, 0, 0, 0};
            Pila *p2 = xcalloc(1, sizeof *p2);
            bien = ejecutar(&s2, p2, prog->v + pos, prog->n - pos);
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
            f->nbucles = nb;
            f->D = D;
#ifdef CON_JIT
            for (int bi = 0; bi < nb; bi++) {
                Bucle *b = f->bucles + bi;
                int reg_nucleo = -1;
                for (int k = 0, c = 0; k < b->K && reg_nucleo < 0; k++) {
                    if (b->clase[k] == R_INVARIANTE) continue;
                    if (b->clase[k] == R_NUCLEO) reg_nucleo = b->cuerpo.sal[c];
                    c++;
                }
                jit_compilar(&b->cuerpo, b->guarda, b->nucleo > 0 && b->nucleo <= 8 ? reg_nucleo : -1, &b->jit);
            }
#endif
        } else {
            prog_liberar(&f->previo);
            for (int bi = 0; bi < nb; bi++) bucle_liberar(f->bucles + bi);
            prog_liberar(&f->final);
        }
        free(sal);
        free(tipos);
    }

    // 2) Si no hubo bucle uniforme, probar bucle parametrizado (mismo cuerpo con una constante distinta por vuelta).
    if (ok && !f->nbucles && prog->n >= 256) {
        int p_ini = 0, p_fin = 0, tpl_ini = 0, tpl_n = 0, tpl_ppos = 0;
        double *params = NULL;
        int p_rep = buscar_bucle_param(prog, tipos_ent, f->m, &p_ini, &p_fin, &tpl_ini, &tpl_n, &tpl_ppos, &params);
        if (p_rep) {
            free(g.v); free(g.tabla);
            memset(&g, 0, sizeof g);
            memset(pila, 0, sizeof *pila);
            Sim s = {&g, tipos_ent, f->m, 0, 0, 0};
            int bien = ejecutar(&s, pila, prog->v, p_ini) && pila->n <= 16;
            int resto = f->m - pila->ent, D = resto + pila->n;
            int sal[32];
            uint8_t tipos[32];
            if (bien && D > 0 && D <= 16) {
                for (int j = 0; j < resto; j++) sal[j] = nodo(&g, N_ENT, TY_NUM, f->m - 1 - j, 0, 0, 0);
                for (int j = 0; j < pila->n; j++) sal[resto + j] = pila->v[j];
                for (int k = 0; k < D; k++) tipos[k] = g.v[sal[D - 1 - k]].tipo;
                bien = compilar_cuerpo_param(f->bucles + 0, prog->v + tpl_ini, tpl_n, tpl_ppos, tipos, D);
            } else
                bien = 0;
            if (bien) {
                programar(&g, sal, D, f->m, 0, &f->previo);
                fundir(&f->previo, -1);
                Grafo g2 = {0};
                Sim s2 = {&g2, tipos, D, 0, 0, 0};
                Pila *p2 = xcalloc(1, sizeof *p2);
                bien = ejecutar(&s2, p2, prog->v + p_fin, prog->n - p_fin);
                if (bien && p2->n < f->nsal) bien = asegurar(&s2, p2, f->nsal);
                for (int i = 0; bien && i < f->nsal; i++) bien = g2.v[p2->v[p2->n - f->nsal + i]].tipo == TY_NUM;
                if (bien) {
                    programar(&g2, p2->v + p2->n - f->nsal, f->nsal, D, 0, &f->final);
                    fundir(&f->final, -1);
                }
                free(p2); free(g2.v); free(g2.tabla);
            }
            if (bien) {
                Bucle *b = f->bucles + 0;
                b->rep = p_rep;
                b->params = params;
                int todos_ent = 1;
                for (int r = 0; r < p_rep && todos_ent; r++)
                    todos_ent = isfinite(params[r]) && params[r] == floor(params[r]) && params[r] >= 0 && params[r] <= 16777215.0;
                if (todos_ent) {
                    b->iparams = xmalloc(sizeof(int32_t) * (size_t)p_rep);
                    for (int r = 0; r < p_rep; r++) b->iparams[r] = (int32_t)params[r];
#ifdef CON_JIT
                    jit_param_compilar(&b->cuerpo, b->K, b->param_reg, b->iparams, p_rep, &b->jit_param);
#endif
                }
                f->nbucles = 1;
                f->D = D;
            } else {
                free(params);
                prog_liberar(&f->previo);
                bucle_liberar(f->bucles + 0);
                prog_liberar(&f->final);
            }
        }
    }

    if (ok && !f->nbucles) {
        // Sin bucle: el programa entero como una sola expresión.
        free(g.v);
        free(g.tabla);
        memset(&g, 0, sizeof g);
        memset(pila, 0, sizeof *pila);
        Sim s = {&g, tipos_ent, f->m, 0, 0, 0};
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

typedef struct {
    const Bucle *b;
    Filas cuerpo;
    double *mem;
    double **st;
    double **guard;
    uint32_t *enteros;
    uint32_t *fin_r, *punto_r, *guard_r, *ini_r, *dest;
    uint64_t *ev;
    int na;
    uint32_t ronda, prox;
    uint32_t edad_brent, paso_guarda;
    int nuevo[MAX_ES + 8], cambia[MAX_ES + 8], nc, nucleo[8], nn, brent;
} Etapa;

// Evaluador: una máquina con CARRILES puntos en marcha por etapa.
struct Evaluador {
    const Funcion *f;
    FuncionSalida salida;
    void *ctx;
    Filas previo, final;
    double *mem;
    double **hecho;
    double **pend;
    double *sal[MAX_ES];
    uint32_t *hdest;
    int nh;
    Etapa etapas[MAX_BUCLES];
};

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

static void etapa_iniciar(Etapa *et, const Bucle *b, int D, int idx) {
    int B = CARRILES, K = b->K;
    et->b = b;
    et->cuerpo = filas_nuevas(&b->cuerpo);
    if (b->nparams) return;
    et->mem = xcalloc((size_t)B * (size_t)(D + K + 1), sizeof(double));
    et->st = xmalloc(sizeof(double *) * (size_t)(D + K + 1));
    et->guard = et->st + D;
    for (int j = 0; j < D; j++) et->st[j] = et->mem + (size_t)j * B;
    for (int k = 0; k < K; k++) et->guard[k] = et->mem + (size_t)(D + k) * B;
    et->enteros = xcalloc((size_t)B * 5, sizeof(uint32_t));
    et->fin_r = et->enteros;
    et->punto_r = et->enteros + B;
    et->ini_r = et->enteros + 2 * B;
    et->dest = et->enteros + 3 * B;
    et->guard_r = et->enteros + 4 * B;
    et->ev = xmalloc(sizeof(uint64_t) * (size_t)B);
    et->prox = (uint32_t)-1;
    // En la segunda etapa (o siguientes), los puntos ya suelen llegar cerca de su órbita: vigilar antes.
    et->edad_brent = idx == 0 ? EDAD_BRENT : 2;
    et->paso_guarda = idx == 0 ? PASO_GUARDA : 2;
    for (int k = 0; k < K; k++) et->cuerpo.R[k] = et->st[D - 1 - k];
    for (int k = 0; k < K; k++)
        if (b->clase[k] != R_INVARIANTE) {
            et->nuevo[et->nc] = b->cuerpo.sal[et->nc];
            et->cambia[et->nc++] = k;
            if (b->clase[k] == R_NUCLEO && et->nn < 8) et->nucleo[et->nn++] = k;
        }
    et->brent = b->nucleo > 0 && b->nucleo <= 8;
}

static void etapa_liberar(Etapa *et) {
    filas_liberar(&et->cuerpo);
    free(et->mem);
    free(et->st);
    free(et->enteros);
    free(et->ev);
}

Evaluador *evaluador_nuevo(const Funcion *f, FuncionSalida salida, void *ctx) {
    Evaluador *m = xcalloc(1, sizeof *m);
    int B = CARRILES;
    m->f = f;
    m->salida = salida;
    m->ctx = ctx;
    m->previo = filas_nuevas(&f->previo);
    if (!f->nbucles) {
        m->mem = xmalloc(sizeof(double) * (size_t)B * (size_t)f->nsal);
        for (int k = 0; k < f->nsal; k++) m->sal[k] = m->mem + (size_t)k * B;
        return m;
    }
    int D = f->D;
    m->final = filas_nuevas(&f->final);
    m->mem = xcalloc((size_t)B * (size_t)(D + f->nsal), sizeof(double));
    m->hecho = xmalloc(sizeof(double *) * (size_t)(2 * D + 2));
    m->pend = m->hecho + D + 1;
    for (int j = 0; j < D; j++) m->hecho[j] = m->mem + (size_t)j * B;
    for (int k = 0; k < f->nsal; k++) m->sal[k] = m->mem + (size_t)(D + k) * B;
    m->hdest = xmalloc(sizeof(uint32_t) * (size_t)B);
    for (int i = 0; i < f->nbucles; i++) etapa_iniciar(m->etapas + i, f->bucles + i, D, i);
    return m;
}

static void ronda_etapa(Evaluador *m, int idx);

static void etapa_meter_uno(Evaluador *m, int idx, const double *vals, uint32_t dst) {
    Etapa *et = m->etapas + idx;
    const Bucle *b = et->b;
    const int D = m->f->D;
    while (et->na == CARRILES) ronda_etapa(m, idx);
    int slot = et->na++;
    for (int j = 0; j < D; j++) et->st[j][slot] = vals[j];
    et->dest[slot] = dst;
    et->ini_r[slot] = et->ronda;
    et->fin_r[slot] = et->ronda + (uint32_t)b->rep;
    uint32_t pg = et->paso_guarda;
    et->punto_r[slot] = (et->ronda + et->edad_brent + pg - 1) & ~(pg - 1);
    et->guard_r[slot] = et->ronda;
    const double nan = NAN;
    for (int k = 0; k < et->nn; k++) et->guard[et->nucleo[k]][slot] = nan;
    if ((uint32_t)b->rep - 1 < et->prox - et->ronda - 1) et->prox = et->ronda + (uint32_t)b->rep;
}

static void ronda_etapa(Evaluador *m, int idx) {
    const Funcion *f = m->f;
    Etapa *et = m->etapas + idx;
    const Bucle *b = et->b;
    const int D = f->D, K = b->K, B = CARRILES, nc = et->nc, nn = et->nn, na = et->na;
    const int *nuevo = et->nuevo, *cambia = et->cambia, *nucleo = et->nucleo;
    const double nan = NAN;
    uint32_t ahora = ++et->ronda;
    uint64_t *restrict ev = et->ev;
    const int ng = (na + 15) / 16;
    if (b->jit.fn)
        b->jit.fn(et->cuerpo.R, (na + 1) / 2, ev, et->brent ? et->guard[nucleo[0]] : NULL);
    else
        correr(&b->cuerpo, et->cuerpo.R, na);
    for (int c = 0; c < nc; c++) {
        int k = cambia[c];
        double *t = et->st[D - 1 - k];
        et->st[D - 1 - k] = et->cuerpo.R[nuevo[c]];
        et->cuerpo.R[nuevo[c]] = t;
        et->cuerpo.R[k] = et->st[D - 1 - k];
    }
    uint32_t grupos = 0;
    const double *restrict nx = et->brent ? et->st[D - 1 - nucleo[0]] : NULL, *restrict ny = et->brent ? et->guard[nucleo[0]] : NULL;
    if (b->jit.fn && b->jit.sucesos) {
        for (int g = 0; g < ng; g++) {
            uint64_t alguno = 0;
            for (int i = 16 * g; i < 16 * g + 16; i++) alguno |= ev[i];
            grupos |= (uint32_t)(alguno != 0) << g;
        }
    } else if (b->guarda >= 0) {
        const double *restrict gd = et->cuerpo.R[b->guarda];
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
        for (int i = 0; i < 16 * ng; i++) ev[i] = 1;
        for (int c = 0; c < nc; c++) {
            const double *restrict x = et->st[D - 1 - cambia[c]], *restrict y = et->cuerpo.R[nuevo[c]];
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
    int toca_fin = ahora == et->prox, contadores = toca_fin || !(ahora & (et->paso_guarda - 1));
    if (contadores) {
        const uint32_t *restrict fr = et->fin_r, *restrict pr = et->punto_r;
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
    while (grupos) {
        int g = 31 - __builtin_clz(grupos);
        grupos &= ~((uint32_t)1 << g);
        for (int i = MIN(et->na, 16 * g + 16) - 1; i >= 16 * g; i--) {
            unsigned e = (unsigned)ev[i];
            if (!e) continue;
            if (e & 2)
                for (int k = 1; k < nn; k++)
                    if (et->st[D - 1 - nucleo[k]][i] != et->guard[nucleo[k]][i]) e &= ~2u;
            int termina = e & 1;
            if (!termina && (e & 2)) {
                uint32_t periodo = ahora - et->guard_r[i];
                uint32_t quedan = et->fin_r[i] - ahora, saltos = periodo ? quedan / periodo : 0;
                int exacto = saltos > 0;
                for (int k = 0; k < K && exacto; k++) {
                    if (b->clase[k] != R_INDUCCION) continue;
                    double valor = et->st[D - 1 - k][i], paso = valor - et->guard[k][i];
                    exacto = valor == floor(valor) && paso == floor(paso) && fabs(valor + paso * saltos) < 9e15;
                }
                if (exacto) {
                    for (int k = 0; k < K; k++)
                        if (b->clase[k] == R_INDUCCION) et->st[D - 1 - k][i] += (et->st[D - 1 - k][i] - et->guard[k][i]) * saltos;
                    et->fin_r[i] -= saltos * periodo;
                    termina = et->fin_r[i] == ahora;
                    if (!termina && !toca_fin && et->fin_r[i] - ahora - 1 < et->prox - ahora - 1) et->prox = et->fin_r[i];
                }
                for (int k = 0; k < nn; k++) et->guard[nucleo[k]][i] = nan;
                et->punto_r[i] = ahora - 1;
            } else if (!termina && (e & 4)) {
                for (int k = 0; k < K; k++) et->guard[k][i] = et->st[D - 1 - k][i];
                et->guard_r[i] = ahora;
                uint32_t pg = et->paso_guarda;
                et->punto_r[i] = (ahora + (ahora - et->ini_r[i] + 1) / 2 + pg - 1) & ~(pg - 1);
            }
            if (!termina) continue;
            double fin_st[MAX_ES + 16];
            for (int j = 0; j < D; j++) fin_st[j] = et->st[j][i];
            if (e & 8)
                for (int c = 0; c < nc; c++) fin_st[D - 1 - cambia[c]] = et->cuerpo.R[nuevo[c]][i];
            uint32_t dst = et->dest[i];
            int u = --et->na;
            if (i != u) {
                for (int j = 0; j < D; j++) et->st[j][i] = et->st[j][u];
                for (int k = 0; k < K; k++) et->guard[k][i] = et->guard[k][u];
                et->fin_r[i] = et->fin_r[u];
                et->punto_r[i] = et->punto_r[u];
                et->guard_r[i] = et->guard_r[u];
                et->ini_r[i] = et->ini_r[u];
                et->dest[i] = et->dest[u];
            }
            if (idx + 1 < f->nbucles) {
                etapa_meter_uno(m, idx + 1, fin_st, dst);
            } else {
                for (int j = 0; j < D; j++) m->hecho[j][m->nh] = fin_st[j];
                m->hdest[m->nh++] = dst;
                if (m->nh == B) vaciar_hechos(m);
            }
        }
    }
    if (toca_fin) {
        uint32_t falta = UINT32_MAX;
        const uint32_t *restrict fr = et->fin_r;
        for (int i = 0; i < et->na; i++) falta = MIN(falta, fr[i] - ahora - 1);
        et->prox = falta == UINT32_MAX ? ahora - 1 : ahora + falta + 1;
    }
}

void evaluador_poner(Evaluador *m, const double *const *ent, const uint32_t *destino, size_t n) {
    const Funcion *f = m->f;
    const int B = CARRILES;
    if (!f->nbucles) {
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
    // Bucle parametrizado (una constante distinta por vuelta): todos los carriles recorren las mismas `rep` vueltas.
    if (f->nbucles == 1 && f->bucles[0].nparams) {
        const Bucle *b = f->bucles + 0;
        Etapa *et = m->etapas + 0;
        const int D = f->D, K = b->K;
        for (size_t ini = 0; ini < n; ini += CARRILES) {
            int np = (int)MIN((size_t)CARRILES, n - ini);
            for (int e = 0; e < f->m; e++) {
                double *r = m->previo.R[f->m - 1 - e];
                const double *x = ent[e] + ini;
                for (int i = 0; i < np; i++) r[i] = recortar(x[i], f->dom[e]);
            }
            correr(&f->previo, m->previo.R, np);
            int usar_jit = b->jit_param.fn != NULL && b->iparams != NULL;
            if (usar_jit) {
                for (int k = 0; k < K && usar_jit; k++) {
                    const double *src = m->previo.R[f->previo.sal[D - 1 - k]];
                    for (int i = 0; i < np; i++) {
                        double v = src[i];
                        if (!(v >= 0 && v <= 16777215.0 && v == floor(v))) { usar_jit = 0; break; }
                    }
                }
            }
            if (usar_jit) {
                int n16 = ((np + 31) / 32) * 2;
                int32_t buf[CARRILES * 2];
                for (int i = 0; i < np; i++) {
                    int v = i / 4, lane = i % 4;
                    for (int k = 0; k < K; k++)
                        buf[(v * K + k) * 4 + lane] = (int32_t)m->previo.R[f->previo.sal[D - 1 - k]][i];
                }
                for (int i = np; i < n16 * 16; i++) {
                    int v = i / 4, lane = i % 4;
                    for (int k = 0; k < K; k++) buf[(v * K + k) * 4 + lane] = 0;
                }
                b->jit_param.fn(buf, b->iparams, b->rep, n16);
                for (int j = 0; j < D; j++) {
                    int k = D - 1 - j;
                    if (k < K) {
                        for (int i = 0; i < np; i++) {
                            int v = i / 4, lane = i % 4;
                            m->final.R[k][i] = (double)buf[(v * K + k) * 4 + lane];
                        }
                    } else
                        memcpy(m->final.R[k], m->previo.R[f->previo.sal[j]], sizeof(double) * (size_t)np);
                }
            } else {
                for (int k = 0; k < K; k++)
                    memcpy(et->cuerpo.R[k], m->previo.R[f->previo.sal[D - 1 - k]], sizeof(double) * (size_t)np);
                for (int r = 0; r < b->rep; r++) {
                    double pv = b->params[r];
                    double *pr = et->cuerpo.R[b->param_reg];
                    for (int i = 0; i < np; i++) pr[i] = pv;
                    correr(&b->cuerpo, et->cuerpo.R, np);
                    for (int k = 0; k < K; k++) {
                        double *t = et->cuerpo.R[k];
                        et->cuerpo.R[k] = et->cuerpo.R[b->cuerpo.sal[k]];
                        et->cuerpo.R[b->cuerpo.sal[k]] = t;
                    }
                }
                for (int j = 0; j < D; j++) {
                    int k = D - 1 - j;
                    if (k < K) memcpy(m->final.R[k], et->cuerpo.R[k], sizeof(double) * (size_t)np);
                    else memcpy(m->final.R[k], m->previo.R[f->previo.sal[j]], sizeof(double) * (size_t)np);
                }
            }
            correr(&f->final, m->final.R, np);
            for (int s = 0; s < f->nsal; s++) {
                const double *x = m->final.R[f->final.sal[s]];
                double *d = m->sal[s];
                for (int i = 0; i < np; i++) d[i] = recortar(x[i], f->ran[s]);
            }
            m->salida(m->ctx, destino + ini, m->sal, np);
        }
        return;
    }

    Etapa *et0 = m->etapas + 0;
    const Bucle *b0 = et0->b;
    const int D = f->D, nn = et0->nn;
    const double nan = NAN;
    size_t sig = 0;
    int np = 0, ip = 0;
    for (;;) {
        while (et0->na < B) {
            if (ip == np) {
                if (sig >= n) return;
                np = (int)MIN((size_t)B, n - sig);
                for (int e = 0; e < f->m; e++) {
                    double *r = m->previo.R[f->m - 1 - e];
                    const double *x = ent[e] + sig;
                    for (int i = 0; i < np; i++) r[i] = recortar(x[i], f->dom[e]);
                }
                correr(&f->previo, m->previo.R, np);
                for (int j = 0; j < D; j++) m->pend[j] = m->previo.R[f->previo.sal[j]];
                ip = 0;
                sig += (size_t)np;
            }
            int na = et0->na, cuantos = MIN(B - na, np - ip);
            for (int j = 0; j < D; j++) memcpy(et0->st[j] + na, m->pend[j] + ip, sizeof(double) * (size_t)cuantos);
            uint32_t pg = et0->paso_guarda;
            for (int i = 0; i < cuantos; i++) {
                et0->dest[na + i] = destino[sig - (size_t)np + (size_t)ip + (size_t)i];
                et0->ini_r[na + i] = et0->ronda;
                et0->fin_r[na + i] = et0->ronda + (uint32_t)b0->rep;
                et0->punto_r[na + i] = (et0->ronda + et0->edad_brent + pg - 1) & ~(pg - 1);
                et0->guard_r[na + i] = et0->ronda;
                for (int k = 0; k < nn; k++) et0->guard[et0->nucleo[k]][na + i] = nan;
            }
            if (cuantos && (uint32_t)b0->rep - 1 < et0->prox - et0->ronda - 1) et0->prox = et0->ronda + (uint32_t)b0->rep;
            ip += cuantos;
            et0->na += cuantos;
        }
        ronda_etapa(m, 0);
    }
}

void evaluador_terminar(Evaluador *m) {
    if (m->f->nbucles) {
        if (!m->f->bucles[0].nparams) {
            for (int i = 0; i < m->f->nbucles; i++)
                while (m->etapas[i].na) ronda_etapa(m, i);
            vaciar_hechos(m);
        }
        for (int i = 0; i < m->f->nbucles; i++) etapa_liberar(m->etapas + i);
        filas_liberar(&m->final);
        free(m->hecho);
        free(m->hdest);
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
