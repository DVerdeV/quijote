// Interfaz de línea de comandos independiente de Quijote (exporta páginas a PPM).
#include "quijote_api.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int guardar_ppm(const qjt_page *p, const char *prefijo, int n) {
    char ruta[4096];
    if (snprintf(ruta, sizeof ruta, "%s_p%d.ppm", prefijo, n) >= (int)sizeof ruta) return 0;
    FILE *f = fopen(ruta, "wb");
    if (!f) return 0;
    size_t bytes = (size_t)p->w * (size_t)p->h * 3;
    int ok = fprintf(f, "P6\n%d %d\n255\n", p->w, p->h) > 0 && fwrite(p->rgb, 1, bytes, f) == bytes;
    return !fclose(f) && ok;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "uso: %s FICHERO LADO_PX PREFIJO PAGINA [PAGINA...]\n", argv[0]);
        return 2;
    }
    const char *ruta = argv[1], *prefijo = argv[3];
    long lado = strtol(argv[2], NULL, 10);
    if (lado <= 0 || lado > QJT_MAX_LADO) {
        fprintf(stderr, "quijote: el lado debe estar entre 1 y %d\n", QJT_MAX_LADO);
        return 2;
    }
    qjt_set_trace(getenv("QUIJOTE_TRAZA") != NULL);

    char err[512] = "";
    int paginas = 0;
    qjt_doc *doc = qjt_open(ruta, &paginas, err, sizeof err);
    if (!doc) {
        fprintf(stderr, "quijote: no se pudo abrir %s: %s\n", ruta, err);
        return 1;
    }

    int errores = 0;
    for (int i = 4; i < argc; i++) {
        long pedida = strtol(argv[i], NULL, 10);
        int n = pedida > 0 && pedida <= INT_MAX ? (int)pedida : 0;
        if (n < 1 || n > paginas) {
            fprintf(stderr, "quijote: la página %ld no existe (total: %d)\n", pedida, paginas);
            errores++;
            continue;
        }
        qjt_page pg;
        if (!qjt_render_page(doc, n - 1, (int)lado, i + 1 < argc, &pg, err, sizeof err)) {
            fprintf(stderr, "quijote: página %d: %s\n", n, err);
            errores++;
            continue;
        }
        if (!guardar_ppm(&pg, prefijo, n)) {
            fprintf(stderr, "quijote: no se pudo escribir %s_p%d.ppm\n", prefijo, n);
            errores++;
        }
    }
    qjt_close(doc);
    return errores != 0;
}
