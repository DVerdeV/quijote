// Quijote: API pública en C11.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { QJT_MAX_LADO = 16384 };

typedef struct qjt_doc qjt_doc;

// Imagen RGB de 8 bits sin relleno entre filas (propiedad del documento hasta el siguiente render o qjt_close).
typedef struct {
    const uint8_t *rgb;
    int w, h;
    double wpt, hpt;
} qjt_page;

// Escribe la cadena de versión (por ejemplo "2 + MuPDF 1.28.7") en buf y devuelve buf.
const char *qjt_version(char *buf, size_t n);

// Activa o desactiva la traza de diagnóstico por stderr.
void qjt_set_trace(int activo);

// Abre un PDF. Devuelve NULL si ni el lector propio ni MuPDF pueden abrirlo (motivo en err).
// Si tiene éxito y paginas != NULL, escribe el número de páginas.
qjt_doc *qjt_open(const char *ruta, int *paginas, char *err, size_t nerr);

// Número de páginas del documento abierto.
int qjt_page_count(const qjt_doc *doc);

// Dibuja la página (índice base 0) encajando su lado mayor en `lado` píxeles (1..QJT_MAX_LADO).
// Si `guardar_cache` es distinto de cero, la vista se conserva en una caché pequeña (hasta 16 MiB)
// para acelerar vueltas a la misma página dentro de la sesión.
// Devuelve 1 si tuvo éxito (resultado en `out`), 0 si falló (motivo en `err`).
int qjt_render_page(qjt_doc *doc, int indice, int lado, int guardar_cache, qjt_page *out, char *err, size_t nerr);

// Libera el documento y las cachés asociadas.
void qjt_close(qjt_doc *doc);

#ifdef __cplusplus
}
#endif
