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

// --------------------------------------------------------------------------------- JIT NEON 16x (4x int32x4) para bucles parametrizados

// Ejecuta `rep` vueltas de un bucle parametrizado sobre `n16` grupos de 16 carriles (4 vectores int32x4).
// `st` contiene n16 * 4 * K vectores de 4 int32_t (orden: por cada grupo de 16, los 4 vectores de K ranuras).
typedef void (*ParamJit)(int32_t *st, const int32_t *params, long rep, long n16);

typedef struct {
    ParamJit fn;
    void *mem;
    size_t tam;
    int K;
} JitParam;

static void jit_param_liberar(JitParam *j) {
    if (j->mem) munmap(j->mem, j->tam);
    memset(j, 0, sizeof *j);
}

static void emitir_mov_w(Emisor *e, int reg, uint32_t v) {
    emitir(e, 0x52800000u | ((v & 0xFFFFu) << 5) | (uint32_t)reg);
    uint32_t hi = (v >> 16) & 0xFFFFu;
    if (hi) emitir(e, 0x72A00000u | (hi << 5) | (uint32_t)reg);
}

// Detecta la forma general de Feistel cuadrático: K == 2, sal[1] == 0 (intercambio),
// sal[0] = (slot1 + slot0*slot0 + param) mod p (con p constante positiva <= 65536).
// Cuando encaja, genera un bucle desenrollado 2 rondas (ping-pong sobre x e y) de 8 vectores = 32 carriles
// sin ninguna instrucción mov (5 ops NEON por 4 píxeles y 8 cadenas independientes).
static int jit_param_generar_feistel(const Prog *p, int K, int param_reg, Emisor *e) {
    if (K != 2 || p->nsal != 2 || p->n > 6 || p->nreg > 64) return 0;
    // Verificar qué registro corresponde a cada entrada (0 = y, 1 = x, param_reg = k).
    // Tras `programar` + `fundir`, la salida 1 puede ser `0` o `N_MOV(0)`.
    int r_y = 0, r_x = 1;
    int s1 = p->sal[1], s0 = p->sal[0];
    // Rastrear alias de N_MOV.
    int alias[64];
    for (int r = 0; r < p->nreg; r++) alias[r] = r;
    int32_t kval[64] = {0};
    uint8_t esk[64] = {0};
    for (int i = 0; i < p->nk; i++) {
        double v = p->val_k[i];
        if (isfinite(v) && v == floor(v) && v >= 2 && v <= 65536) {
            esk[p->reg_k[i]] = 1;
            kval[p->reg_k[i]] = (int32_t)v;
        }
    }
    const Ins *prod[64] = {0};
    for (int i = 0; i < p->n; i++) {
        const Ins *in = p->ins + i;
        if (in->op == N_MOV) alias[in->d] = alias[in->a];
        else prod[in->d] = in;
    }
    if (alias[s1] != r_y) return 0;
    const Ins *im = prod[alias[s0]];
    if (!im || im->op != N_MOD || !esk[alias[im->b]]) return 0;
    int32_t dv = kval[alias[im->b]];
    // El dividendo de N_MOD debe ser la suma de {y*y, x, param_reg} en cualquier orden/asociación.
    // Desplegar el árbol de sumas/F_MULADD en sus términos aditivos.
    int tiene_x = 0, tiene_k = 0, tiene_y2 = 0, ok = 1;
    int cola[16], ncola = 0;
    cola[ncola++] = alias[im->a];
    while (ncola > 0 && ok) {
        int r = cola[--ncola];
        if (r == r_x) { tiene_x++; continue; }
        if (r == param_reg) { tiene_k++; continue; }
        const Ins *q = prod[r];
        if (!q) { ok = 0; break; }
        if (q->op == N_ADD) {
            if (ncola + 2 > 16) { ok = 0; break; }
            cola[ncola++] = alias[q->a];
            cola[ncola++] = alias[q->b];
        } else if (q->op == N_MUL && alias[q->a] == r_y && alias[q->b] == r_y) {
            tiene_y2++;
        } else if (q->op == F_MULADD && alias[q->a] == r_y && alias[q->b] == r_y) {
            tiene_y2++;
            if (ncola + 1 > 16) { ok = 0; break; }
            cola[ncola++] = alias[q->c];
        } else {
            ok = 0;
        }
    }
    if (!ok || tiene_x != 1 || tiene_k != 1 || tiene_y2 != 1) return 0;

    int sh = 31 - __builtin_clz((uint32_t)(dv - 1));
    uint64_t mag = (((uint64_t)1 << (31 + sh)) + (uint64_t)dv - 1) / (uint64_t)dv;
    if (mag >= (1ull << 31)) return 0;

    // Prólogo: guardar d8..d15 (64 bytes).
    emitir(e, 0x6DBC27E8u);
    emitir(e, 0x6D012FEAu);
    emitir(e, 0x6D0237ECu);
    emitir(e, 0x6D033FEEu);

    // Nota: n16 viene en x3 (cada unidad son 16 carriles = 4 vectores 4s).
    // Procesamos pares de 16 (32 carriles = 8 vectores 4s) cuando x3 >= 2, y el resto de 16 si x3 es impar.
    // Como CARRILES = 256 (múltiplo de 32), el bucle de 32 cubre todo; para n16 impar (pruebas), exigimos n16 % 2 == 0
    // usando x3 >>= 1 (y el llamante redondea a 32 carriles!).
    int cbz_n = e->n; emitir(e, 0);
    int cbz_rep = e->n; emitir(e, 0);

    // v26 = dv, v27 = mag.
    emitir_mov_w(e, 7, (uint32_t)dv);
    emitir(e, 0x4E040C00u | (7u << 5) | 26u);
    emitir_mov_w(e, 7, (uint32_t)mag);
    emitir(e, 0x4E040C00u | (7u << 5) | 27u);

    // x3 = n32 = n16 >> 1 (si n16 == 1, cbz sale — por eso el llamante y la prueba pasan n16 par).
    emitir(e, 0xD341FC63u);  // lsr x3, x3, #1
    int cbz_n32 = e->n; emitir(e, 0);

    // Bucle exterior: 32 carriles = 8 vectores de (y, x).
    // Disposición en memoria (cada vector c = 0..7): st[c*2 + 0] = y_c, st[c*2 + 1] = x_c.
    int etq_grupo = e->n;
    for (int c = 0; c < 8; c++) {
        emitir(e, 0x3DC00000u | ((uint32_t)(c * 2 + 0) << 10) | (0u << 5) | (uint32_t)c);         // ldr q{c}, [x0, #...] (y)
        emitir(e, 0x3DC00000u | ((uint32_t)(c * 2 + 1) << 10) | (0u << 5) | (uint32_t)(8 + c));   // ldr q{8+c}, [x0, #...] (x)
    }
    emitir(e, 0xAA0103E6u);  // mov x6, x1 (params)
    emitir(e, 0xD341FC45u);  // lsr x5, x2, #1 (pares de rondas = rep / 2)
    int cbz_pares = e->n; emitir(e, 0);

    // Bucle interior desenrollado 2 rondas: ping-pong sin ningún mov!
    int etq_vuelta = e->n;
    // Ronda par: x = (x + k0 + y*y) mod p
    emitir(e, 0x4DDFC8D8u);  // ld1r {v24.4s}, [x6], #4
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA08400u | (24u << 16) | ((uint32_t)(8 + c) << 5) | (uint32_t)(8 + c));
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA09400u | ((uint32_t)c << 16) | ((uint32_t)c << 5) | (uint32_t)(8 + c));
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA0B400u | (27u << 16) | ((uint32_t)(8 + c) << 5) | (uint32_t)(16 + c));
    if (sh > 0)
        for (int c = 0; c < 8; c++) emitir(e, 0x4F000400u | ((uint32_t)(64 - sh) << 16) | ((uint32_t)(16 + c) << 5) | (uint32_t)(16 + c));
    for (int c = 0; c < 8; c++) emitir(e, 0x6EA09400u | (26u << 16) | ((uint32_t)(16 + c) << 5) | (uint32_t)(8 + c));

    // Ronda impar: y = (y + k1 + x*x) mod p
    emitir(e, 0x4DDFC8D9u);  // ld1r {v25.4s}, [x6], #4
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA08400u | (25u << 16) | ((uint32_t)c << 5) | (uint32_t)c);
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA09400u | ((uint32_t)(8 + c) << 16) | ((uint32_t)(8 + c) << 5) | (uint32_t)c);
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA0B400u | (27u << 16) | ((uint32_t)c << 5) | (uint32_t)(16 + c));
    if (sh > 0)
        for (int c = 0; c < 8; c++) emitir(e, 0x4F000400u | ((uint32_t)(64 - sh) << 16) | ((uint32_t)(16 + c) << 5) | (uint32_t)(16 + c));
    for (int c = 0; c < 8; c++) emitir(e, 0x6EA09400u | (26u << 16) | ((uint32_t)(16 + c) << 5) | (uint32_t)c);

    emitir(e, 0xF10004A5u);  // subs x5, x5, #1
    emitir(e, 0x54000001u | (((uint32_t)(etq_vuelta - e->n) & 0x7FFFFu) << 5));

    int tras_pares = e->n;
    e->cod[cbz_pares] = 0xB4000000u | (((uint32_t)(tras_pares - cbz_pares) & 0x7FFFFu) << 5) | 5u;

    // Si rep es impar: una última ronda con intercambio final (y_out = x_new, x_out = y_old).
    int tbz_impar = e->n; emitir(e, 0);
    emitir(e, 0x4DDFC8D8u);  // ld1r {v24.4s}, [x6], #4
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA08400u | (24u << 16) | ((uint32_t)(8 + c) << 5) | (uint32_t)(8 + c));
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA09400u | ((uint32_t)c << 16) | ((uint32_t)c << 5) | (uint32_t)(8 + c));
    for (int c = 0; c < 8; c++) emitir(e, 0x4EA0B400u | (27u << 16) | ((uint32_t)(8 + c) << 5) | (uint32_t)(16 + c));
    if (sh > 0)
        for (int c = 0; c < 8; c++) emitir(e, 0x4F000400u | ((uint32_t)(64 - sh) << 16) | ((uint32_t)(16 + c) << 5) | (uint32_t)(16 + c));
    for (int c = 0; c < 8; c++) emitir(e, 0x6EA09400u | (26u << 16) | ((uint32_t)(16 + c) << 5) | (uint32_t)(8 + c));
    // Intercambiar v{c} <-> v{8+c} usando v{16+c}.
    for (int c = 0; c < 8; c++) {
        emitir(e, 0x4EA01C00u | ((uint32_t)c << 16) | ((uint32_t)c << 5) | (uint32_t)(16 + c));
        emitir(e, 0x4EA01C00u | ((uint32_t)(8 + c) << 16) | ((uint32_t)(8 + c) << 5) | (uint32_t)c);
        emitir(e, 0x4EA01C00u | ((uint32_t)(16 + c) << 16) | ((uint32_t)(16 + c) << 5) | (uint32_t)(8 + c));
    }

    int guardar = e->n;
    e->cod[tbz_impar] = 0x36000002u | (((uint32_t)(guardar - tbz_impar) & 0x3FFFu) << 5);  // tbz w2, #0, guardar

    for (int c = 0; c < 8; c++) {
        emitir(e, 0x3D800000u | ((uint32_t)(c * 2 + 0) << 10) | (0u << 5) | (uint32_t)c);
        emitir(e, 0x3D800000u | ((uint32_t)(c * 2 + 1) << 10) | (0u << 5) | (uint32_t)(8 + c));
    }
    emitir(e, 0x91040000u);  // add x0, x0, #256 (16 vectores x 16 bytes)
    emitir(e, 0xF1000463u);  // subs x3, x3, #1
    emitir(e, 0x54000001u | (((uint32_t)(etq_grupo - e->n) & 0x7FFFFu) << 5));

    int epilogo = e->n;
    e->cod[cbz_n] = 0xB4000000u | (((uint32_t)(epilogo - cbz_n) & 0x7FFFFu) << 5) | 3u;
    e->cod[cbz_rep] = 0xB4000000u | (((uint32_t)(epilogo - cbz_rep) & 0x7FFFFu) << 5) | 2u;
    e->cod[cbz_n32] = 0xB4000000u | (((uint32_t)(epilogo - cbz_n32) & 0x7FFFFu) << 5) | 3u;

    emitir(e, 0x6D433FEEu);
    emitir(e, 0x6D4237ECu);
    emitir(e, 0x6D412FEAu);
    emitir(e, 0x6CC427E8u);
    emitir(e, A_RET);
    return e->n <= (int)(sizeof e->cod / sizeof *e->cod);
}

static int jit_param_generar(const Prog *p, int K, int param_reg, Emisor *e) {
    if (jit_param_generar_feistel(p, K, param_reg, e)) return 1;
    e->n = 0;
    // Admite bucles de K <= 2 ranuras y 1 parámetro por vuelta con aritmética entera y módulo/división
    // por constante positiva (2 <= p <= 65536), ejecutando 16 carriles a la vez en 4 vectores NEON 4s.
    if (K < 1 || K > 2 || p->nsal != K || p->n > 64 || p->nreg > 128) return 0;
    uint8_t esk[128] = {0};
    int32_t kval[128] = {0};
    for (int i = 0; i < p->nk; i++) {
        double v = p->val_k[i];
        if (!isfinite(v) || v != floor(v) || fabs(v) > 1e9) return 0;
        esk[p->reg_k[i]] = 1;
        kval[p->reg_k[i]] = (int32_t)v;
    }
    int32_t divs[2] = {0, 0}, magics[2] = {0, 0};
    int shifts[2] = {0, 0}, ndivs = 0;
    int32_t consts[2] = {0, 0};
    int nconsts = 0;
    for (int i = 0; i < p->n; i++) {
        const Ins *in = p->ins + i;
        switch (in->op) {
        case N_MOV: case N_ADD: case N_SUB: case N_MUL: case F_MULADD: case F_SUBADD: break;
        case F_ADDK: case F_SUBK: case F_MULK: case F_MULKADD: {
            if (!isfinite(in->k) || in->k != floor(in->k) || fabs(in->k) > 1e9) return 0;
            int32_t kv = (int32_t)in->k;
            int idx = -1;
            for (int c = 0; c < nconsts; c++) if (consts[c] == kv) idx = c;
            if (idx < 0) { if (nconsts >= 2) return 0; consts[nconsts++] = kv; }
            break;
        }
        case N_MOD: case N_IDIV: {
            if (!esk[in->b] || kval[in->b] < 2 || kval[in->b] > 65536) return 0;
            int32_t dv = kval[in->b];
            int idx = -1;
            for (int c = 0; c < ndivs; c++) if (divs[c] == dv) idx = c;
            if (idx < 0) {
                if (ndivs >= 2) return 0;
                int sh = 31 - __builtin_clz((uint32_t)(dv - 1));  // 2^sh < dv <= 2^(sh+1)
                uint64_t mag = (((uint64_t)1 << (31 + sh)) + (uint64_t)dv - 1) / (uint64_t)dv;
                if (mag >= (1ull << 31)) return 0;
                divs[ndivs] = dv;
                magics[ndivs] = (int32_t)mag;
                shifts[ndivs] = sh;
                ndivs++;
            }
            break;
        }
        default: return 0;
        }
    }
    if (ndivs * 2 + nconsts > 4) return 0;

    int ultimo[128];
    for (int r = 0; r < p->nreg; r++) ultimo[r] = -1;
    for (int i = 0; i < p->n; i++) {
        const Ins *in = p->ins + i;
        ultimo[in->a] = i;
        if (in->op == N_ADD || in->op == N_SUB || in->op == N_MUL || in->op == F_MULADD || in->op == F_SUBADD)
            ultimo[in->b] = i;
        if (in->op == F_MULADD || in->op == F_SUBADD || in->op == F_MULKADD)
            ultimo[in->c] = i;
    }
    for (int s = 0; s < K; s++) ultimo[p->sal[s]] = p->n;

    int slot_r[128];
    for (int r = 0; r < p->nreg; r++) slot_r[r] = -1;
    for (int s = 0; s < K; s++) slot_r[s] = s;
    slot_r[param_reg] = 10;  // v15
    int div_vreg[2], mag_vreg[2], const_vreg[4], ncv = 0;
    for (int d = 0; d < ndivs; d++) {
        div_vreg[d] = 28 + ncv++;
        mag_vreg[d] = 28 + ncv++;
    }
    for (int c = 0; c < nconsts; c++) const_vreg[c] = 28 + ncv++;
    for (int i = 0; i < p->n; i++) {
        const Ins *in = p->ins + i;
        int ops[3] = {
            in->a,
            (in->op == N_ADD || in->op == N_SUB || in->op == N_MUL || in->op == F_MULADD || in->op == F_SUBADD) ? in->b : -1,
            (in->op == F_MULADD || in->op == F_SUBADD || in->op == F_MULKADD) ? in->c : -1
        };
        for (int u = 0; u < 3; u++) {
            int r = ops[u];
            if (r >= 0 && esk[r] && slot_r[r] < 0) {
                int found = -1;
                for (int c = 0; c < nconsts; c++) if (consts[c] == kval[r]) found = c;
                if (found < 0) {
                    if (ncv >= 4 || nconsts >= 2) return 0;
                    consts[nconsts] = kval[r];
                    const_vreg[nconsts] = 28 + ncv++;
                    found = nconsts++;
                }
                slot_r[r] = 30 + found;
            }
        }
    }

    int temp_dueno[2] = {-1, -1};
    int ins_dst_slot[64];
    for (int i = 0; i < p->n; i++) {
        const Ins *in = p->ins + i;
        if (slot_r[in->a] < 0) return 0;
        if ((in->op == N_ADD || in->op == N_SUB || in->op == N_MUL || in->op == F_MULADD || in->op == F_SUBADD) && slot_r[in->b] < 0) return 0;
        if ((in->op == F_MULADD || in->op == F_SUBADD || in->op == F_MULKADD) && slot_r[in->c] < 0) return 0;
        int elegido = -1;
        for (int t = 0; t < 2; t++)
            if (temp_dueno[t] < 0 || ultimo[temp_dueno[t]] < i) { elegido = t; break; }
        if (elegido < 0) {
            for (int t = 0; t < 2; t++)
                if (temp_dueno[t] >= 0 && ultimo[temp_dueno[t]] == i) { elegido = t; break; }
            if (elegido < 0) return 0;
        }
        temp_dueno[elegido] = in->d;
        slot_r[in->d] = 20 + elegido;
        ins_dst_slot[i] = elegido;
    }

    // Prólogo: guardar d8..d15 (64 bytes, aunque solo usamos v0..v7 y v14..v31).
    emitir(e, 0x6DBC27E8u);  // stp d8, d9, [sp, #-64]!
    emitir(e, 0x6D012FEAu);  // stp d10, d11, [sp, #16]
    emitir(e, 0x6D0237ECu);  // stp d12, d13, [sp, #32]
    emitir(e, 0x6D033FEEu);  // stp d14, d15, [sp, #48]

    int cbz_n16 = e->n; emitir(e, 0);
    int cbz_rep = e->n; emitir(e, 0);

    // Difundir divisores y constantes en v28..v31.
    for (int d = 0; d < ndivs; d++) {
        emitir_mov_w(e, 7, (uint32_t)divs[d]);
        emitir(e, 0x4E040C00u | (7u << 5) | (uint32_t)div_vreg[d]);
        emitir_mov_w(e, 7, (uint32_t)magics[d]);
        emitir(e, 0x4E040C00u | (7u << 5) | (uint32_t)mag_vreg[d]);
    }
    for (int c = 0; c < nconsts; c++) {
        emitir_mov_w(e, 7, (uint32_t)consts[c]);
        emitir(e, 0x4E040C00u | (7u << 5) | (uint32_t)const_vreg[c]);
    }

    static const int T0[4] = {16, 17, 18, 19};
    static const int T1[4] = {20, 21, 22, 23};
    static const int Q[4]  = {24, 25, 26, 27};

    // Bucle exterior: por cada grupo de 16 carriles (4 vectores 4s).
    int etq_grupo = e->n;
    for (int c = 0; c < 4; c++)
        for (int s = 0; s < K; s++)
            emitir(e, 0x3DC00000u | ((uint32_t)(c * K + s) << 10) | (0u << 5) | (uint32_t)(2 * c + s));
    emitir(e, 0xAA0103E6u);  // mov x6, x1 (params)
    emitir(e, 0xAA0203E5u);  // mov x5, x2 (rep)

    // Bucle interior: una vuelta para 16 carriles en paralelo.
    int etq_vuelta = e->n;
    emitir(e, 0x4DDFC8CFu);  // ld1r {v15.4s}, [x6], #4

    for (int i = 0; i < p->n; i++) {
        const Ins *in = p->ins + i;
        int dslot = ins_dst_slot[i];
        int sa = slot_r[in->a], sb = slot_r[in->b], sc = slot_r[in->c];
        for (int c = 0; c < 4; c++) {
            int rd = dslot == 0 ? T0[c] : T1[c];
            int ra = sa < K ? 2 * c + sa : sa == 10 ? 15 : sa == 20 ? T0[c] : sa == 21 ? T1[c] : const_vreg[sa - 30];
            int rb = sb < K ? 2 * c + sb : sb == 10 ? 15 : sb == 20 ? T0[c] : sb == 21 ? T1[c] : const_vreg[sb - 30];
            int rc = sc < K ? 2 * c + sc : sc == 10 ? 15 : sc == 20 ? T0[c] : sc == 21 ? T1[c] : const_vreg[sc - 30];
            switch (in->op) {
            case N_MOV:
                if (rd != ra) emitir(e, 0x4EA01C00u | ((uint32_t)ra << 16) | ((uint32_t)ra << 5) | (uint32_t)rd);
                break;
            case N_ADD: emitir(e, 0x4EA08400u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5) | (uint32_t)rd); break;
            case N_SUB: emitir(e, 0x6EA08400u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5) | (uint32_t)rd); break;
            case N_MUL: emitir(e, 0x4EA09C00u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5) | (uint32_t)rd); break;
            case F_MULADD:
                if (rd == ra || rd == rb) {
                    // Evitar pisar ra/rb si coincide con rd: usar Q[c] como acumulador temporal.
                    emitir(e, 0x4EA01C00u | ((uint32_t)rc << 16) | ((uint32_t)rc << 5) | (uint32_t)Q[c]);
                    emitir(e, 0x4EA09400u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5) | (uint32_t)Q[c]);
                    emitir(e, 0x4EA01C00u | ((uint32_t)Q[c] << 16) | ((uint32_t)Q[c] << 5) | (uint32_t)rd);
                } else {
                    if (rd != rc) emitir(e, 0x4EA01C00u | ((uint32_t)rc << 16) | ((uint32_t)rc << 5) | (uint32_t)rd);
                    emitir(e, 0x4EA09400u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5) | (uint32_t)rd);
                }
                break;
            case F_SUBADD:
                emitir(e, 0x6EA08400u | ((uint32_t)rb << 16) | ((uint32_t)ra << 5) | (uint32_t)Q[c]);
                emitir(e, 0x4EA08400u | ((uint32_t)rc << 16) | ((uint32_t)Q[c] << 5) | (uint32_t)rd);
                break;
            case F_ADDK: case F_SUBK: case F_MULK: case F_MULKADD: {
                int kidx = 0;
                for (int k = 0; k < nconsts; k++) if (consts[k] == (int32_t)in->k) kidx = k;
                int rk = const_vreg[kidx];
                if (in->op == F_MULKADD) {
                    if (rd == ra) {
                        emitir(e, 0x4EA01C00u | ((uint32_t)rc << 16) | ((uint32_t)rc << 5) | (uint32_t)Q[c]);
                        emitir(e, 0x4EA09400u | ((uint32_t)rk << 16) | ((uint32_t)ra << 5) | (uint32_t)Q[c]);
                        emitir(e, 0x4EA01C00u | ((uint32_t)Q[c] << 16) | ((uint32_t)Q[c] << 5) | (uint32_t)rd);
                    } else {
                        if (rd != rc) emitir(e, 0x4EA01C00u | ((uint32_t)rc << 16) | ((uint32_t)rc << 5) | (uint32_t)rd);
                        emitir(e, 0x4EA09400u | ((uint32_t)rk << 16) | ((uint32_t)ra << 5) | (uint32_t)rd);
                    }
                } else {
                    uint32_t base = in->op == F_ADDK ? 0x4EA08400u : in->op == F_SUBK ? 0x6EA08400u : 0x4EA09C00u;
                    emitir(e, base | ((uint32_t)rk << 16) | ((uint32_t)ra << 5) | (uint32_t)rd);
                }
                break;
            }
            case N_MOD: case N_IDIV: {
                int didx = 0;
                for (int d = 0; d < ndivs; d++) if (divs[d] == kval[in->b]) didx = d;
                int rdiv = div_vreg[didx], rmag = mag_vreg[didx], sh = shifts[didx];
                int rq = Q[c];
                // rq = sqdmulh(ra, rmag) >> sh; si N_MOD: rd = ra - rq * rdiv
                emitir(e, 0x4EA0B400u | ((uint32_t)rmag << 16) | ((uint32_t)ra << 5) | (uint32_t)rq);
                if (sh > 0) emitir(e, 0x4F000400u | ((uint32_t)(64 - sh) << 16) | ((uint32_t)rq << 5) | (uint32_t)rq);
                if (in->op == N_MOD) {
                    if (rd != ra) emitir(e, 0x4EA01C00u | ((uint32_t)ra << 16) | ((uint32_t)ra << 5) | (uint32_t)rd);
                    emitir(e, 0x6EA09400u | ((uint32_t)rdiv << 16) | ((uint32_t)rq << 5) | (uint32_t)rd);
                } else {
                    emitir(e, 0x4EA01C00u | ((uint32_t)rq << 16) | ((uint32_t)rq << 5) | (uint32_t)rd);
                }
                break;
            }
            }
        }
    }
    // Actualizar estado v[2*c + s].
    for (int c = 0; c < 4; c++) {
        int dst_src[2];
        for (int s = 0; s < K; s++) {
            int ss = slot_r[p->sal[s]];
            dst_src[s] = ss < K ? 2 * c + ss : ss == 10 ? 15 : ss == 20 ? T0[c] : ss == 21 ? T1[c] : const_vreg[ss - 30];
        }
        if (K == 2 && dst_src[0] == 2 * c + 1 && dst_src[1] == 2 * c + 0) {
            emitir(e, 0x4EA01C00u | ((uint32_t)(2 * c) << 16) | ((uint32_t)(2 * c) << 5) | 14u);
            emitir(e, 0x4EA01C00u | ((uint32_t)(2 * c + 1) << 16) | ((uint32_t)(2 * c + 1) << 5) | (uint32_t)(2 * c));
            emitir(e, 0x4EA01C00u | (14u << 16) | (14u << 5) | (uint32_t)(2 * c + 1));
        } else if (K == 2 && dst_src[1] == 2 * c + 0) {
            if (dst_src[1] != 2 * c + 1)
                emitir(e, 0x4EA01C00u | ((uint32_t)dst_src[1] << 16) | ((uint32_t)dst_src[1] << 5) | (uint32_t)(2 * c + 1));
            if (dst_src[0] != 2 * c + 0)
                emitir(e, 0x4EA01C00u | ((uint32_t)dst_src[0] << 16) | ((uint32_t)dst_src[0] << 5) | (uint32_t)(2 * c));
        } else {
            for (int s = 0; s < K; s++)
                if (dst_src[s] != 2 * c + s)
                    emitir(e, 0x4EA01C00u | ((uint32_t)dst_src[s] << 16) | ((uint32_t)dst_src[s] << 5) | (uint32_t)(2 * c + s));
        }
    }

    emitir(e, 0xF10004A5u);  // subs x5, x5, #1
    emitir(e, 0x54000001u | (((uint32_t)(etq_vuelta - e->n) & 0x7FFFFu) << 5));

    // Guardar los 4 vectores de vuelta en st y avanzar x0 += 4 * K * 16.
    for (int c = 0; c < 4; c++)
        for (int s = 0; s < K; s++)
            emitir(e, 0x3D800000u | ((uint32_t)(c * K + s) << 10) | (0u << 5) | (uint32_t)(2 * c + s));
    emitir(e, 0x91000000u | ((uint32_t)(4 * K * 16) << 10) | (0u << 5) | 0u);  // add x0, x0, #(64*K)
    emitir(e, 0xF1000463u);  // subs x3, x3, #1
    emitir(e, 0x54000001u | (((uint32_t)(etq_grupo - e->n) & 0x7FFFFu) << 5));

    int epilogo = e->n;
    e->cod[cbz_n16] = 0xB4000000u | (((uint32_t)(epilogo - cbz_n16) & 0x7FFFFu) << 5) | 3u;
    e->cod[cbz_rep] = 0xB4000000u | (((uint32_t)(epilogo - cbz_rep) & 0x7FFFFu) << 5) | 2u;

    emitir(e, 0x6D433FEEu);  // ldp d14, d15, [sp, #48]
    emitir(e, 0x6D4237ECu);  // ldp d12, d13, [sp, #32]
    emitir(e, 0x6D412FEAu);  // ldp d10, d11, [sp, #16]
    emitir(e, 0x6CC427E8u);  // ldp d8, d9, [sp], #64
    emitir(e, A_RET);
    return e->n <= (int)(sizeof e->cod / sizeof *e->cod);
}

static int jit_param_probar(const Prog *p, const JitParam *j, int K, int param_reg, const int32_t *params, int rep) {
    enum { N = 32 };
    int rondas = rep < 64 ? rep : 64;
    int nr = p->nreg;
    double **ra = xmalloc(sizeof(double *) * (size_t)(nr + 1));
    double *ma = xcalloc((size_t)(nr + 1) * N, sizeof(double));
    for (int r = 0; r < nr; r++) ra[r] = ma + (size_t)r * N;
    for (int k = 0; k < p->nk; k++)
        for (int i = 0; i < N; i++) ra[p->reg_k[k]][i] = p->val_k[k];
    // Disposición: por cada grupo de 4 carriles v, K vectores contiguos de 4 int32_t.
    int32_t st[N * 2];
    uint64_t s = 0x13579BDF2468ACE0ull;
    for (int i = 0; i < N; i++) {
        int v = i / 4, lane = i % 4;
        for (int sl = 0; sl < K; sl++) {
            s = s * 6364136223846793005ull + 1442695040888963407ull;
            int32_t val = (int32_t)((s >> 16) % 1000);
            ra[sl][i] = (double)val;
            st[(v * K + sl) * 4 + lane] = val;
        }
    }
    for (int r = 0; r < rondas; r++) {
        for (int i = 0; i < N; i++) ra[param_reg][i] = (double)params[r];
        correr(p, ra, N);
        double tmp[2][N];
        for (int sl = 0; sl < K; sl++) memcpy(tmp[sl], ra[p->sal[sl]], sizeof(double) * N);
        for (int sl = 0; sl < K; sl++) memcpy(ra[sl], tmp[sl], sizeof(double) * N);
    }
    j->fn(st, params, rondas, N / 16);
    int ok = 1;
    for (int i = 0; i < N && ok; i++) {
        int v = i / 4, lane = i % 4;
        for (int sl = 0; sl < K && ok; sl++)
            ok = (double)st[(v * K + sl) * 4 + lane] == ra[sl][i];
    }
    free(ra);
    free(ma);
    return ok;
}

static void jit_param_compilar(const Prog *p, int K, int param_reg, const int32_t *params, int rep, JitParam *j) {
    memset(j, 0, sizeof *j);
    if (getenv("QUIJOTE_SIN_JIT")) return;
    Emisor *e = xcalloc(1, sizeof *e);
    if (jit_param_generar(p, K, param_reg, e)) {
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
            j->K = K;
            if (!jit_param_probar(p, j, K, param_reg, params, rep)) jit_param_liberar(j);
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
typedef struct {
    void (*fn)(int32_t *st, const int32_t *params, long rep, long n16);
    int K;
} JitParam;
static void jit_param_liberar(JitParam *j) { (void)j; }
#endif
