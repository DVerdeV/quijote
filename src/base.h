// Quijote: utilidades comunes (memoria, paralelismo, reloj).
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __APPLE__
#include <dispatch/dispatch.h>
#endif

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define PROBABLE(x) __builtin_expect(!!(x), 1)
#define RARO(x) __builtin_expect(!!(x), 0)

// Reparte n tareas independientes entre los núcleos. Sin GCD, en serie.
void paralelo(size_t n, void *datos, void (*tarea)(void *, size_t));
// Mientras hay una tubería en marcha (inflar.c) sus hilos ya ocupan los núcleos: `paralelo` les pasa las
// tareas por aquí. Devuelve 0 si no puede repartirlas.
extern int (*paralelo_gancho)(size_t n, void *datos, void (*tarea)(void *, size_t));

// Número de núcleos disponibles (1 sin GCD: `paralelo` va en serie).
int nucleos(void);

static inline double reloj(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

// Traza opcional por stderr con QUIJOTE_TRAZA=1: tiempos de cada fase y motivo de cada desvío a MuPDF.
extern int traza_activa;
void traza(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static inline void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "quijote: sin memoria (%zu bytes)\n", n);
        abort();
    }
    return p;
}
static inline void *xcalloc(size_t n, size_t tam) {
    void *p = calloc(n ? n : 1, tam ? tam : 1);
    if (!p) {
        fprintf(stderr, "quijote: sin memoria (%zu x %zu bytes)\n", n, tam);
        abort();
    }
    return p;
}
static inline void *xrealloc(void *p, size_t n) {
    p = realloc(p, n ? n : 1);
    if (!p) {
        fprintf(stderr, "quijote: sin memoria (%zu bytes)\n", n);
        abort();
    }
    return p;
}

// Arena: reservas pequeñas que se liberan todas a la vez.
typedef struct Bloque Bloque;
typedef struct {
    Bloque *actual;
    size_t usado, cap;
} Arena;
void *arena_pedir(Arena *a, size_t n);
void arena_vaciar(Arena *a);  // conserva el primer bloque para reutilizarlo
void arena_liberar(Arena *a);

// Vector creciente genérico.
#define VEC(T) \
    struct { \
        T *v; \
        size_t n, cap; \
    }
#define vec_hueco(vec, extra) \
    do { \
        if ((vec).n + (extra) > (vec).cap) { \
            (vec).cap = MAX((vec).cap * 2, (vec).n + (extra) + 16); \
            (vec).v = xrealloc((vec).v, (vec).cap * sizeof *(vec).v); \
        } \
    } while (0)
#define vec_push(vec, x) \
    do { \
        vec_hueco(vec, 1); \
        (vec).v[(vec).n++] = (x); \
    } while (0)

// Matriz afín PDF [a b c d e f] en doble precisión: (x, y) -> (a x + c y + e, b x + d y + f).
typedef struct {
    double a, b, c, d, e, f;
} Mat;
static const Mat MAT_ID = {1, 0, 0, 1, 0, 0};
// Primero m, luego n (como `m n` en fz_concat).
static inline Mat mat_mul(Mat m, Mat n) {
    return (Mat){m.a * n.a + m.b * n.c,       m.a * n.b + m.b * n.d,       m.c * n.a + m.d * n.c,
                 m.c * n.b + m.d * n.d,       m.e * n.a + m.f * n.c + n.e, m.e * n.b + m.f * n.d + n.f};
}
static inline int mat_inv(Mat m, Mat *inv) {
    double det = m.a * m.d - m.b * m.c;
    if (!(fabs(det) > 0) || !isfinite(det)) return 0;
    double r = 1 / det;
    inv->a = m.d * r;
    inv->b = -m.b * r;
    inv->c = -m.c * r;
    inv->d = m.a * r;
    inv->e = -(m.e * inv->a + m.f * inv->c);
    inv->f = -(m.e * inv->b + m.f * inv->d);
    return 1;
}
static inline void mat_pt(Mat m, double x, double y, double *ox, double *oy) {
    *ox = m.a * x + m.c * y + m.e;
    *oy = m.b * x + m.d * y + m.f;
}
// Factor de escala medio (raíz del determinante).
static inline double mat_escala(Mat m) { return sqrt(fabs(m.a * m.d - m.b * m.c)); }
