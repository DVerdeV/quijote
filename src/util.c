// Utilidades comunes: arena de memoria, traza y número de núcleos.
#include "base.h"
#include <stdarg.h>
#include <unistd.h>

int traza_activa;

void traza(const char *fmt, ...) {
    if (!traza_activa) return;
    va_list ap;
    va_start(ap, fmt);
    fputs("quijote: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

int (*paralelo_gancho)(size_t n, void *datos, void (*tarea)(void *, size_t));

void paralelo(size_t n, void *datos, void (*tarea)(void *, size_t)) {
    if (n > 1) {
        int (*gancho)(size_t, void *, void (*)(void *, size_t)) = paralelo_gancho;
        if (gancho) {
            // Dentro de una tubería: o las reparte ella o van en serie (sus hilos ya son todos los que hay).
            if (gancho(n, datos, tarea)) return;
        } else {
#ifdef __APPLE__
            dispatch_apply_f(n, DISPATCH_APPLY_AUTO, datos, tarea);
            return;
#endif
        }
    }
    for (size_t i = 0; i < n; ++i) tarea(datos, i);
}

int nucleos(void) {
#ifdef __APPLE__
    static int n;
    if (!n) {
        long v = sysconf(_SC_NPROCESSORS_ONLN);
        n = v > 0 ? (int)v : 1;
    }
    return n;
#else
    return 1;
#endif
}

struct Bloque {
    Bloque *ant;
    size_t cap;
    char datos[];
};

void *arena_pedir(Arena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!a->actual || a->usado + n > a->cap) {
        size_t cap = MAX(n, (size_t)64 * 1024);
        Bloque *b = xmalloc(sizeof *b + cap);
        b->ant = a->actual;
        b->cap = cap;
        a->actual = b;
        a->usado = 0;
        a->cap = cap;
    }
    void *p = a->actual->datos + a->usado;
    a->usado += n;
    return p;
}

void arena_vaciar(Arena *a) {
    while (a->actual && a->actual->ant) {
        Bloque *b = a->actual;
        a->actual = b->ant;
        free(b);
    }
    a->usado = 0;
    a->cap = a->actual ? a->actual->cap : 0;
}

void arena_liberar(Arena *a) {
    while (a->actual) {
        Bloque *b = a->actual;
        a->actual = b->ant;
        free(b);
    }
    a->usado = a->cap = 0;
}
