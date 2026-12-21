// Quijote: implementación de la API pública y elección de ruta por página.
//
// Cada página sigue la primera ruta que la admita:
//   1. motor.c: contenido vectorial masivo o por debajo del píxel, con intérprete y rasterizador propios;
//   2. puente.c: MuPDF sobre una copia mínima de la página, con los recursos pesados convertidos en texturas;
//   3. MuPDF tal cual sobre el fichero original, si el lector propio no entiende el documento.
#include "quijote_api.h"
#include "quijote.h"

enum { VISTAS = 2 };

int geometria(Doc *d, const Pagina *p, int lado, Geo *g) {
    // Mismos pasos y misma precisión (float) que pdf_page_obj_transform_box, para coincidir en los píxeles.
    double v[4];
    float mb[4] = {0, 0, 0, 0}, caja[4];
    if (lista_nums(d, p->mediabox, v, 4)) {
        mb[0] = (float)fmin(v[0], v[2]);
        mb[1] = (float)fmin(v[1], v[3]);
        mb[2] = (float)fmax(v[0], v[2]);
        mb[3] = (float)fmax(v[1], v[3]);
    }
    memcpy(caja, mb, sizeof caja);
    if (lista_nums(d, p->cropbox, v, 4)) {
        caja[0] = fmaxf(mb[0], (float)fmin(v[0], v[2]));
        caja[1] = fmaxf(mb[1], (float)fmin(v[1], v[3]));
        caja[2] = fminf(mb[2], (float)fmax(v[0], v[2]));
        caja[3] = fminf(mb[3], (float)fmax(v[1], v[3]));
    }
    if (!(caja[2] > caja[0] && caja[3] > caja[1])) {
        caja[0] = caja[1] = 0;
        caja[2] = 612;
        caja[3] = 792;
    }
    if (caja[2] - caja[0] < 1 || caja[3] - caja[1] < 1) {
        caja[0] = caja[1] = 0;
        caja[2] = caja[3] = 1;
    }
    int rot = p->rotar;
    if (rot < 0) rot = 360 - ((-rot) % 360);
    if (rot >= 360) rot %= 360;
    rot = 90 * ((rot + 45) / 90);
    if (rot >= 360) rot = 0;
    float uu = (float)p->unidad;
    if (!(uu > 0) || !isfinite(uu)) uu = 1;
    // Usuario -> página: giro, escala por la unidad con el eje y hacia abajo, y origen arriba a la izquierda.
    static const double giro[4][4] = {{1, 0, 0, 1}, {0, -1, 1, 0}, {-1, 0, 0, -1}, {0, 1, -1, 0}};
    const double *r = giro[rot / 90];
    Mat m = mat_mul((Mat){r[0], r[1], r[2], r[3], 0, 0}, (Mat){uu, 0, 0, -uu, 0, 0});
    double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
    for (int k = 0; k < 4; k++) {
        double x, y;
        mat_pt(m, caja[k & 1 ? 2 : 0], caja[k & 2 ? 3 : 1], &x, &y);
        x0 = fmin(x0, x);
        y0 = fmin(y0, y);
        x1 = fmax(x1, x);
        y1 = fmax(y1, y);
    }
    m.e -= x0;
    m.f -= y0;
    float w = (float)(x1 - x0), h = (float)(y1 - y0);
    if (!(w > 0 && h > 0) || !isfinite(w) || !isfinite(h)) return 0;
    for (int k = 0; k < 4; k++) g->caja[k] = caja[k];
    g->rotar = rot;
    g->unidad = uu;
    g->wpt = w;
    g->hpt = h;
    g->escala = (float)(lado / (double)(w > h ? w : h));
    g->w = (int)ceilf(w * g->escala - 0.001f);
    g->h = (int)ceilf(h * g->escala - 0.001f);
    if (g->w < 1) g->w = 1;
    if (g->h < 1) g->h = 1;
    // La matriz propia, con la escala exacta (la de precisión simple desplaza los píxeles del borde
    // derecho unas cienmilésimas, que en un patrón anidado decenas de veces ya cambia alguna muestra).
    double exacta = lado / (double)(w > h ? w : h);
    g->ctm = mat_mul(m, (Mat){exacta, 0, 0, exacta, 0, 0});
    return 1;
}

typedef struct {
    int indice;
    int lado;
    double wpt, hpt;
    Imagen im;
} Vista;

struct qjt_doc {
    Doc *d;
    Puente *puente;
    int paginas;
    int solo_mupdf;
    Vista vistas[VISTAS];
    uint8_t *ultima;
};

const char *qjt_version(char *buf, size_t n) {
    if (!buf || !n) return "";
    snprintf(buf, n, "3 + MuPDF %s", puente_version());
    return buf;
}

void qjt_set_trace(int activo) {
    traza_activa = activo != 0;
}

qjt_doc *qjt_open(const char *ruta, int *paginas, char *err, size_t nerr) {
    char tmp[512] = "";
    char *ebuf = err && nerr ? err : tmp;
    size_t elen = err && nerr ? nerr : sizeof tmp;
    ebuf[0] = '\0';

    Doc *d = doc_abrir(ruta, ebuf, elen);
    int npag = d ? doc_paginas(d) : -1;
    Puente *puente = puente_nuevo(d, ruta);
    int solo_mupdf = 0;
    if (npag < 0) {
        // El lector propio no entiende el documento: que lo intente MuPDF, que sabe reparar.
        traza("lector propio: %s; se usa MuPDF", d ? "árbol de páginas ilegible" : ebuf);
        solo_mupdf = 1;
        if (!puente_abrir_mupdf(puente, &npag, ebuf, elen)) {
            puente_liberar(puente);
            doc_cerrar(d);
            return NULL;
        }
    }
    qjt_doc *doc = xcalloc(1, sizeof *doc);
    doc->d = d;
    doc->puente = puente;
    doc->paginas = npag;
    doc->solo_mupdf = solo_mupdf;
    for (int k = 0; k < VISTAS; k++) doc->vistas[k].indice = -1;
    if (paginas) *paginas = npag;
    return doc;
}

int qjt_page_count(const qjt_doc *doc) {
    return doc ? doc->paginas : 0;
}

int qjt_render_page(qjt_doc *doc, int indice, int lado, int guardar_cache, qjt_page *out, char *err, size_t nerr) {
    char tmp[512] = "";
    char *ebuf = err && nerr ? err : tmp;
    size_t elen = err && nerr ? nerr : sizeof tmp;
    ebuf[0] = '\0';

    if (!doc || !out || indice < 0 || indice >= doc->paginas) {
        snprintf(ebuf, elen, "la página no existe");
        return 0;
    }
    if (lado <= 0 || lado > QJT_MAX_LADO) {
        snprintf(ebuf, elen, "el lado debe estar entre 1 y %d", QJT_MAX_LADO);
        return 0;
    }

    free(doc->ultima);
    doc->ultima = NULL;

    for (int k = 0; k < VISTAS; k++) {
        if (doc->vistas[k].indice == indice && doc->vistas[k].lado == lado) {
            out->rgb = doc->vistas[k].im.rgb;
            out->w = doc->vistas[k].im.w;
            out->h = doc->vistas[k].im.h;
            out->wpt = doc->vistas[k].wpt;
            out->hpt = doc->vistas[k].hpt;
            return 1;
        }
    }

    Imagen im = {0};
    double wpt = 0, hpt = 0;
    int ok = 0;
    Pagina pg;
    if (!doc->solo_mupdf && doc_pagina(doc->d, indice, &pg)) {
        Geo g;
        if (geometria(doc->d, &pg, lado, &g) && motor_dibujar(doc->d, doc->puente, &pg, &g, &im)) {
            wpt = g.wpt;
            hpt = g.hpt;
            ok = 1;
        } else
            ok = puente_dibujar(doc->puente, &pg, lado, &im, &wpt, &hpt, ebuf, elen);
        if (!ok) traza("página %d: %s; se usa MuPDF sobre el fichero original", indice + 1, ebuf);
    }
    if (!ok) ok = puente_dibujar_mupdf(doc->puente, indice, lado, &im, &wpt, &hpt, ebuf, elen);
    if (!ok) return 0;

    out->rgb = im.rgb;
    out->w = im.w;
    out->h = im.h;
    out->wpt = wpt;
    out->hpt = hpt;

    if (guardar_cache && (size_t)im.w * (size_t)im.h * 3 <= 16u * 1024 * 1024) {
        free(doc->vistas[VISTAS - 1].im.rgb);
        memmove(doc->vistas + 1, doc->vistas, sizeof(Vista) * (VISTAS - 1));
        doc->vistas[0] = (Vista){indice, lado, wpt, hpt, im};
    } else {
        doc->ultima = im.rgb;
    }
    return 1;
}

void qjt_close(qjt_doc *doc) {
    if (!doc) return;
    free(doc->ultima);
    for (int k = 0; k < VISTAS; k++) free(doc->vistas[k].im.rgb);
    puente_liberar(doc->puente);
    motor_cerrar();
    patron_cerrar();
    sombra_cerrar();
    doc_cerrar(doc->d);
    free(doc);
}
