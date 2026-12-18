// Compilación a código máquina (ARM64) del cuerpo de un bucle. Lo incluye funcion.c.
//
// El intérprete recorre los carriles una vez por instrucción: cada valor intermedio va y vuelve de memoria.
// Aquí el cuerpo entero se convierte en un único bucle que lleva dos carriles por vuelta en registros NEON:
// lee las ranuras del estado, hace todas las operaciones y escribe solo los resultados que alguien mira
// después. Las operaciones son las mismas y en el mismo orden, cada una con su redondeo (nada de producto y
// suma fusionados), así que el resultado es idéntico bit a bit; por si acaso, el código recién generado se
// prueba contra el intérprete con valores al azar antes de darlo por bueno, y si no coincide no se usa.
//
// Solo se compilan cuerpos hechos de aritmética, comparaciones y selecciones. Con funciones trascendentes,
// operaciones de enteros o más valores vivos que registros hay, se queda con el intérprete; lo mismo en otras
// arquitecturas, con -DSIN_NEON o -DSIN_JIT, o si el sistema no deja reservar memoria ejecutable.
#if defined(__aarch64__) && !defined(SIN_NEON) && !defined(SIN_JIT)
#define CON_JIT 1
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#endif

// cuerpo(R, pares, ev, guardado): R, las filas de los registros; se procesan 2 * pares carriles. Si el cuerpo
// tiene condición común, deja en ev los sucesos de cada carril (9 si la condición no se cumple, 2 si la primera
// ranura del núcleo coincide con la guardada).
typedef void (*CuerpoJit)(double *const *R, long pares, uint64_t *ev, const double *guardado);

typedef struct {
    CuerpoJit fn;
    void *mem;
    size_t tam;
    int sucesos;  // el código rellena `ev`
} Jit;

enum { J_TMP0 = 30, J_TMP1 = 31, J_LIBRES = 22, J_FILAS = 14, J_MAX_K = 16 };

typedef struct {
    uint32_t cod[4096];
    int n;
} Emisor;

static inline void emitir(Emisor *e, uint32_t palabra) {
    if (e->n < (int)(sizeof e->cod / sizeof *e->cod)) e->cod[e->n] = palabra;
    e->n++;
}
// Operaciones NEON sobre dos dobles: d = n (op) m.
static inline void op3(Emisor *e, uint32_t base, int d, int n, int m) { emitir(e, base | (uint32_t)m << 16 | (uint32_t)n << 5 | (uint32_t)d); }
static inline void op2(Emisor *e, uint32_t base, int d, int n) { emitir(e, base | (uint32_t)n << 5 | (uint32_t)d); }
enum {
    A_FADD = 0x4E60D400, A_FSUB = 0x4EE0D400, A_FMUL = 0x6E60DC00, A_FDIV = 0x6E60FC00, A_FCMEQ = 0x4E60E400, A_FCMGE = 0x6E60E400,
    A_FCMGT = 0x6EE0E400, A_AND = 0x4E201C00, A_BIC = 0x4E601C00, A_ORR = 0x4EA01C00, A_EOR = 0x6E201C00, A_BSL = 0x6E601C00,
    A_FABS = 0x4EE0F800, A_FNEG = 0x6EE0F800, A_FSQRT = 0x6EE1F800, A_FRINTM = 0x4E619800, A_FRINTP = 0x4EE18800, A_FRINTZ = 0x4EE19800,
    A_FCMEQ0 = 0x4EE0D800,
    A_LDRQ_POST16 = 0x3CC10400,  // ldr qT, [xN], #16
    A_STRQ_POST16 = 0x3C810400,  // str qT, [xN], #16
    A_LDRX = 0xF9400000,         // ldr xT, [xN, #8 * imm]
    A_LDRQ_LIT = 0x9C000000,     // ldr qT, etiqueta
    A_SUBS_X1_1 = 0xF1000421, A_BNE = 0x54000001, A_CBZ_X1 = 0xB4000001, A_RET = 0xD65F03C0
};

// Operandos que lee cada instrucción: bit 0, a; bit 1, b; bit 2, c; bit 3, la constante k. -1 si no se compila.
static int jit_usos(int op) {
    switch (op) {
    case N_MOV: case N_NEG: case N_ABS: case N_SQRT: case N_FLOOR: case N_CEIL: case N_ROUND: case N_TRUNC: case N_NOT: return 1;
    case N_ADD: case N_SUB: case N_MUL: case N_DIV: case N_LT: case N_LE: case N_GT: case N_GE: case N_EQ: case N_NE:
    case N_AND: case N_OR: case N_XOR: return 3;
    case N_SEL: case F_MULADD: case F_SUBADD: return 7;
    case F_ADDK: case F_SUBK: case F_MULK: case F_LTK: case F_LEK: case F_GTK: case F_GEK: return 1 | 8;
    case F_MULKADD: return 1 | 4 | 8;
    case F_MULMULKADD: return 1 | 2 | 4 | 8;
    case F_ADDLTK: return 1 | 2 | 8;
    default: return -1;
    }
}

static void jit_liberar(Jit *j) {
    if (j->mem) munmap(j->mem, j->tam);
    memset(j, 0, sizeof *j);
}

// Genera el código del cuerpo `p`. reg_guarda: registro con la condición común, o -1. reg_nucleo: registro con
// el valor nuevo de la primera ranura del núcleo (para compararlo con el guardado), o -1.
static int jit_generar(const Prog *p, int reg_guarda, int reg_nucleo, Emisor *e, int *sucesos) {
    int nr = p->nreg, n = p->n;
    if (nr > 1024 || n > 600) return 0;
    // Clase de cada registro: entrada (se lee de su fila), constante, o resultado de una instrucción.
    enum { ENTRADA, CONSTANTE, CALCULADO };
    uint8_t clase[1024], sale[1024] = {0}, usado[1024] = {0};
    int ultimo[1024], fisico[1024], fila[1024];
    double valor_k[1024];
    for (int r = 0; r < nr; r++) {
        clase[r] = r < p->nent ? ENTRADA : CALCULADO;
        ultimo[r] = -1;
        fisico[r] = fila[r] = -1;
    }
    for (int k = 0; k < p->nk; k++) {
        clase[p->reg_k[k]] = CONSTANTE;
        valor_k[p->reg_k[k]] = p->val_k[k];
    }
    for (int i = 0; i < p->nsal; i++) sale[p->sal[i]] = 1;
    // Último uso de cada registro. Los que hacen falta para los sucesos viven hasta el final.
    int booleanas = 0, redondeos = 0;
    for (int i = 0; i < n; i++) {
        const Ins *in = p->ins + i;
        int u = jit_usos(in->op);
        if (u < 0) return 0;
        if (u & 1) ultimo[in->a] = i, usado[in->a] = 1;
        if (u & 2) ultimo[in->b] = i, usado[in->b] = 1;
        if (u & 4) ultimo[in->c] = i, usado[in->c] = 1;
        booleanas |= (in->op >= N_LT && in->op <= N_NOT) || (in->op >= F_LTK && in->op <= F_GEK) || in->op == F_ADDLTK;
        redondeos |= in->op == N_ROUND;
    }
    *sucesos = reg_guarda >= 0;
    if (*sucesos) {
        ultimo[reg_guarda] = n, usado[reg_guarda] = 1;
        if (reg_nucleo >= 0) ultimo[reg_nucleo] = n, usado[reg_nucleo] = 1;
    }
    // Constantes: las de los registros constantes que se usan, las de las instrucciones, y las propias.
    uint64_t lit[J_MAX_K][2];
    int nlit = 0, reg_lit[J_MAX_K];
#define LITERAL(bits, destino) \
    do { \
        uint64_t b_ = (bits); \
        int k_ = 0; \
        while (k_ < nlit && lit[k_][0] != b_) k_++; \
        if (k_ == nlit) { \
            if (nlit == J_MAX_K) return 0; \
            lit[nlit][0] = lit[nlit][1] = b_; \
            nlit++; \
        } \
        (destino) = k_; \
    } while (0)
    int k_ins[600], k_uno = -1, k_medio = -1, k_nueve = -1, k_dos = -1;
    uint64_t bits;
    for (int r = 0; r < nr; r++)
        if (clase[r] == CONSTANTE && usado[r]) {
            memcpy(&bits, &valor_k[r], 8);
            LITERAL(bits, fisico[r]);  // de momento, el índice del literal
        }
    for (int i = 0; i < n; i++) {
        k_ins[i] = -1;
        if (jit_usos(p->ins[i].op) & 8) {
            memcpy(&bits, &p->ins[i].k, 8);
            LITERAL(bits, k_ins[i]);
        }
    }
    double uno = 1.0, medio = 0.5;
    if (booleanas) {
        memcpy(&bits, &uno, 8);
        LITERAL(bits, k_uno);
    }
    if (redondeos) {
        memcpy(&bits, &medio, 8);
        LITERAL(bits, k_medio);
    }
    if (*sucesos) {
        LITERAL(9, k_nueve);
        if (reg_nucleo >= 0) LITERAL(2, k_dos);
    }
#undef LITERAL
    // Registros físicos: v0-v7 y v16-v29 (los v8-v15 hay que conservarlos; v30 y v31 son temporales).
    static const uint8_t orden[J_LIBRES] = {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};
    uint8_t libre[32] = {0};
    for (int i = 0; i < J_LIBRES; i++) libre[orden[i]] = 1;
    int nlibres = J_LIBRES;
#define TOMAR(destino) \
    do { \
        if (!nlibres) return 0; \
        int q_ = 0; \
        while (!libre[orden[q_]]) q_++; \
        libre[orden[q_]] = 0; \
        nlibres--; \
        (destino) = orden[q_]; \
    } while (0)
#define SOLTAR(f_) (libre[f_] = 1, nlibres++)
    for (int k = 0; k < nlit; k++) TOMAR(reg_lit[k]);
    for (int r = 0; r < nr; r++)
        if (clase[r] == CONSTANTE && usado[r]) fisico[r] = reg_lit[fisico[r]];
    // Filas que se leen o se escriben: sus punteros van en x4-x17.
    int nfilas = 0;
    for (int r = 0; r < nr; r++)
        if ((clase[r] == ENTRADA && usado[r]) || (clase[r] == CALCULADO && sale[r])) {
            if (nfilas == J_FILAS) return 0;
            fila[r] = 4 + nfilas++;
        }
    // --- Prólogo.
    for (int r = 0; r < nr; r++)
        if (fila[r] >= 0) emitir(e, A_LDRX | (uint32_t)r << 10 | 0 << 5 | (uint32_t)fila[r]);
    int carga_lit[J_MAX_K];
    for (int k = 0; k < nlit; k++) {
        carga_lit[k] = e->n;
        emitir(e, A_LDRQ_LIT | (uint32_t)reg_lit[k]);  // el desplazamiento se pone al final
    }
    int salto_vacio = e->n;
    emitir(e, A_CBZ_X1);
    // --- Bucle.
    int bucle = e->n;
    for (int r = 0; r < nr; r++)
        if (clase[r] == ENTRADA && usado[r]) {
            TOMAR(fisico[r]);
            emitir(e, A_LDRQ_POST16 | (uint32_t)fila[r] << 5 | (uint32_t)fisico[r]);
        }
    for (int i = 0; i < n; i++) {
        const Ins *in = p->ins + i;
        int u = jit_usos(in->op);
        int a = u & 1 ? fisico[in->a] : -1, b = u & 2 ? fisico[in->b] : -1, c = u & 4 ? fisico[in->c] : -1;
        int k = u & 8 ? reg_lit[k_ins[i]] : -1, uno_r = k_uno >= 0 ? reg_lit[k_uno] : -1;
        if ((u & 1 && a < 0) || (u & 2 && b < 0) || (u & 4 && c < 0)) return 0;
        // Los operandos que ya no se usan dejan su registro, que puede servir para el resultado.
        if (u & 1 && ultimo[in->a] == i && clase[in->a] != CONSTANTE) SOLTAR(a), ultimo[in->a] = -2;
        if (u & 2 && ultimo[in->b] == i && clase[in->b] != CONSTANTE) SOLTAR(b), ultimo[in->b] = -2;
        if (u & 4 && ultimo[in->c] == i && clase[in->c] != CONSTANTE) SOLTAR(c), ultimo[in->c] = -2;
        int d;
        TOMAR(d);
        fisico[in->d] = d;
        switch (in->op) {
        case N_MOV: op3(e, A_ORR, d, a, a); break;
        case N_ADD: op3(e, A_FADD, d, a, b); break;
        case N_SUB: op3(e, A_FSUB, d, a, b); break;
        case N_MUL: op3(e, A_FMUL, d, a, b); break;
        case N_DIV: op3(e, A_FDIV, d, a, b); break;
        case N_NEG: op2(e, A_FNEG, d, a); break;
        case N_ABS: op2(e, A_FABS, d, a); break;
        case N_SQRT: op2(e, A_FSQRT, d, a); break;
        case N_FLOOR: op2(e, A_FRINTM, d, a); break;
        case N_CEIL: op2(e, A_FRINTP, d, a); break;
        case N_TRUNC: op2(e, A_FRINTZ, d, a); break;
        case N_ROUND:
            op3(e, A_FADD, J_TMP0, a, reg_lit[k_medio]);
            op2(e, A_FRINTM, d, J_TMP0);
            break;
        // Comparaciones: la máscara (todo unos o todo ceros) se queda en 1.0 o 0.0.
        case N_LT: op3(e, A_FCMGT, J_TMP0, b, a), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case N_LE: op3(e, A_FCMGE, J_TMP0, b, a), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case N_GT: op3(e, A_FCMGT, J_TMP0, a, b), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case N_GE: op3(e, A_FCMGE, J_TMP0, a, b), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case N_EQ: op3(e, A_FCMEQ, J_TMP0, a, b), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case N_NE: op3(e, A_FCMEQ, J_TMP0, a, b), op3(e, A_BIC, d, uno_r, J_TMP0); break;
        case N_NOT: op2(e, A_FCMEQ0, J_TMP0, a), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case N_AND:
            op2(e, A_FCMEQ0, J_TMP0, a), op2(e, A_FCMEQ0, J_TMP1, b);
            op3(e, A_ORR, J_TMP0, J_TMP0, J_TMP1), op3(e, A_BIC, d, uno_r, J_TMP0);
            break;
        case N_OR:
            op2(e, A_FCMEQ0, J_TMP0, a), op2(e, A_FCMEQ0, J_TMP1, b);
            op3(e, A_AND, J_TMP0, J_TMP0, J_TMP1), op3(e, A_BIC, d, uno_r, J_TMP0);
            break;
        case N_XOR:
            op2(e, A_FCMEQ0, J_TMP0, a), op2(e, A_FCMEQ0, J_TMP1, b);
            op3(e, A_EOR, J_TMP0, J_TMP0, J_TMP1), op3(e, A_AND, d, J_TMP0, uno_r);
            break;
        case N_SEL:  // a != 0 ? b : c
            op2(e, A_FCMEQ0, J_TMP0, a), op3(e, A_BSL, J_TMP0, c, b), op3(e, A_ORR, d, J_TMP0, J_TMP0);
            break;
        case F_ADDK: op3(e, A_FADD, d, a, k); break;
        case F_SUBK: op3(e, A_FSUB, d, a, k); break;
        case F_MULK: op3(e, A_FMUL, d, a, k); break;
        case F_LTK: op3(e, A_FCMGT, J_TMP0, k, a), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case F_LEK: op3(e, A_FCMGE, J_TMP0, k, a), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case F_GTK: op3(e, A_FCMGT, J_TMP0, a, k), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case F_GEK: op3(e, A_FCMGE, J_TMP0, a, k), op3(e, A_AND, d, J_TMP0, uno_r); break;
        case F_MULADD: op3(e, A_FMUL, J_TMP0, a, b), op3(e, A_FADD, d, J_TMP0, c); break;
        case F_MULKADD: op3(e, A_FMUL, J_TMP0, a, k), op3(e, A_FADD, d, J_TMP0, c); break;
        case F_MULMULKADD:
            op3(e, A_FMUL, J_TMP0, a, b), op3(e, A_FMUL, J_TMP0, J_TMP0, k), op3(e, A_FADD, d, J_TMP0, c);
            break;
        case F_SUBADD: op3(e, A_FSUB, J_TMP0, a, b), op3(e, A_FADD, d, J_TMP0, c); break;
        case F_ADDLTK:
            op3(e, A_FADD, J_TMP0, a, b), op3(e, A_FCMGT, J_TMP0, k, J_TMP0), op3(e, A_AND, d, J_TMP0, uno_r);
            break;
        default: return 0;
        }
        if (sale[in->d]) emitir(e, A_STRQ_POST16 | (uint32_t)fila[in->d] << 5 | (uint32_t)d);
        if (ultimo[in->d] < 0) SOLTAR(d), fisico[in->d] = -1;  // nadie lo lee después
    }
    if (*sucesos) {
        if (fisico[reg_guarda] < 0 || (reg_nucleo >= 0 && fisico[reg_nucleo] < 0)) return 0;
        op2(e, A_FCMEQ0, J_TMP0, fisico[reg_guarda]);
        op3(e, A_AND, J_TMP0, J_TMP0, reg_lit[k_nueve]);
        if (reg_nucleo >= 0) {
            emitir(e, A_LDRQ_POST16 | 3 << 5 | J_TMP1);
            op3(e, A_FCMEQ, J_TMP1, fisico[reg_nucleo], J_TMP1);
            op3(e, A_AND, J_TMP1, J_TMP1, reg_lit[k_dos]);
            op3(e, A_ORR, J_TMP0, J_TMP0, J_TMP1);
        }
        emitir(e, A_STRQ_POST16 | 2 << 5 | J_TMP0);
    }
#undef TOMAR
#undef SOLTAR
    emitir(e, A_SUBS_X1_1);
    emitir(e, A_BNE | ((uint32_t)(bucle - e->n) & 0x7FFFF) << 5);
    e->cod[salto_vacio] |= ((uint32_t)(e->n - salto_vacio) & 0x7FFFF) << 5;
    emitir(e, A_RET);
    // --- Constantes, detrás del código.
    for (int k = 0; k < nlit; k++) {
        e->cod[carga_lit[k]] |= ((uint32_t)(e->n - carga_lit[k]) & 0x7FFFF) << 5;
        for (int w = 0; w < 2; w++) {
            emitir(e, (uint32_t)lit[k][w]);
            emitir(e, (uint32_t)(lit[k][w] >> 32));
        }
    }
    return e->n <= (int)(sizeof e->cod / sizeof *e->cod);
}

// Compara el código generado con el intérprete sobre valores al azar. 1 si dan exactamente lo mismo.
static int jit_probar(const Prog *p, const Jit *j, int reg_guarda, int reg_nucleo) {
    enum { N = 64 };
    int nr = p->nreg, ok = 1;
    double **ra = xmalloc(sizeof(double *) * (size_t)(nr + 1)), **rb = xmalloc(sizeof(double *) * (size_t)(nr + 1));
    double *ma = xcalloc((size_t)(nr + 1) * N, sizeof(double)), *mb = xcalloc((size_t)(nr + 1) * N, sizeof(double));
    double guardado[N];
    uint64_t ev[N] = {0}, s = 0x243F6A8885A308D3ull;
    static const double raros[] = {0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 4.0, 1e300, -1e300, 1e-300, INFINITY, -INFINITY, 3.0, 255.0, 0.25, 1e-9};
    for (int vuelta = 0; vuelta < 4 && ok; vuelta++) {
        for (int r = 0; r < nr; r++) {
            ra[r] = ma + (size_t)r * N;
            rb[r] = mb + (size_t)r * N;
            for (int i = 0; i < N; i++) {
                s = s * 6364136223846793005ull + 1442695040888963407ull;
                double v = ((double)(s >> 11) / 4503599627370496.0 - 1.0) * (vuelta == 3 ? 1e6 : 2.5);
                if (vuelta == 2 && (s >> 5) % 3 == 0) v = raros[(s >> 8) % (sizeof raros / sizeof *raros)];
                if (vuelta == 1) v = floor(v * 4);
                ra[r][i] = rb[r][i] = v;
            }
        }
        for (int k = 0; k < p->nk; k++)
            for (int i = 0; i < N; i++) ra[p->reg_k[k]][i] = rb[p->reg_k[k]][i] = p->val_k[k];
        for (int i = 0; i < N; i++) guardado[i] = i % 3 ? ra[0][i] * 1.5 : 0.75;
        correr(p, ra, N);
        // El valor guardado coincide con el nuevo en algunos carriles, para probar las dos ramas.
        if (reg_nucleo >= 0)
            for (int i = 0; i < N; i += 5) guardado[i] = ra[reg_nucleo][i];
        j->fn(rb, N / 2, ev, guardado);
        for (int i = 0; i < p->nsal && ok; i++) ok = !memcmp(ra[p->sal[i]], rb[p->sal[i]], sizeof(double) * N);
        for (int i = 0; i < N && ok && j->sucesos; i++) {
            uint64_t e = (ra[reg_guarda][i] == 0 ? 9u : 0u) | (reg_nucleo >= 0 && ra[reg_nucleo][i] == guardado[i] ? 2u : 0u);
            ok = ev[i] == e;
        }
    }
    free(ra);
    free(rb);
    free(ma);
    free(mb);
    return ok;
}

static void jit_compilar(const Prog *p, int reg_guarda, int reg_nucleo, Jit *j) {
    memset(j, 0, sizeof *j);
    if (getenv("QUIJOTE_SIN_JIT")) return;
    Emisor *e = xcalloc(1, sizeof *e);
    int sucesos = 0;
    if (jit_generar(p, reg_guarda, reg_nucleo, e, &sucesos)) {
        size_t bytes = (size_t)e->n * 4, pagina = (size_t)sysconf(_SC_PAGESIZE);
        j->tam = (bytes + pagina - 1) / pagina * pagina;
#ifdef __APPLE__
        void *mem = mmap(NULL, j->tam, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (mem != MAP_FAILED) {
            pthread_jit_write_protect_np(0);
            memcpy(mem, e->cod, bytes);
            pthread_jit_write_protect_np(1);
            sys_icache_invalidate(mem, bytes);
        }
#else
        void *mem = mmap(NULL, j->tam, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem != MAP_FAILED) {
            memcpy(mem, e->cod, bytes);
            if (mprotect(mem, j->tam, PROT_READ | PROT_EXEC)) {
                munmap(mem, j->tam);
                mem = MAP_FAILED;
            } else
                __builtin___clear_cache((char *)mem, (char *)mem + bytes);
        }
#endif
        if (mem != MAP_FAILED) {
            j->mem = mem;
            memcpy(&j->fn, &mem, sizeof mem);
            j->sucesos = sucesos;
            if (!jit_probar(p, j, reg_guarda, reg_nucleo)) jit_liberar(j);
        } else
            j->tam = 0;
    }
    free(e);
}
#else
typedef struct {
    void (*fn)(double *const *R, long pares, uint64_t *ev, const double *guardado);
    int sucesos;
} Jit;
static void jit_liberar(Jit *j) { (void)j; }
#endif
