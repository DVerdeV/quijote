// Quijote: interfaces entre módulos.
//
//   quijote.c   protocolo de la arena y elección de ruta para cada página
//   objetos.c, fichero.c, arbol.c   lector propio de la estructura del PDF
//   inflar.c    Deflate propio, con decodificación especulativa en paralelo
//   contenido.c analizador de streams de contenido
//   motor.c     ruta vectorial: intérprete propio para contenido vectorial masivo o por debajo del píxel
//   imagen.c    reducción en streaming de imágenes enormes
//   funcion.c   funciones PDF; las de tipo 4 (PostScript) se compilan y se evalúan por lotes
//   sombra.c    sombreados de función (tipo 1) y mallas de Gouraud (tipos 4 y 5)
//   patron.c    patrones de mosaico anidados, por muestreo en doble precisión
//   puente.c    MuPDF como intérprete general sobre un documento reducido a la página, con los recursos
//               pesados sustituidos por texturas que calculan los módulos anteriores
//   compone.c   compositor de texturas con el modelo de transparencia de PDF, para los formularios en cascada
//               que solo colocan otros formularios
#pragma once
#include "pdf.h"

// Imagen RGB de 8 bits sin relleno entre filas.
typedef struct {
    int w, h;
    uint8_t *rgb;
} Imagen;

// Textura de 8 bits: n = 3 (RGB) o n = 4 (RGBA con el color premultiplicado, como los fz_pixmap con alfa).
typedef struct {
    int w, h, n;
    uint8_t *px;
} Textura;

// Geometría de una página, calculada como lo hace MuPDF (pdf_page_transform y fz_round_rect).
typedef struct {
    double caja[4];   // caja visible (CropBox recortada a MediaBox), en espacio de usuario
    int rotar;
    double unidad;    // /UserUnit
    double wpt, hpt;  // tamaño en puntos con el giro y la unidad aplicados
    float escala;     // píxeles por punto
    int w, h;         // píxeles
    Mat ctm;          // espacio de usuario -> píxeles (y hacia abajo)
} Geo;
int geometria(Doc *d, const Pagina *p, int lado, Geo *g);

// Cuatro esquinas en orden de recorrido, sin exigir vértice inicial ni sentido.
// Devuelve el signo del giro o cero si el contorno no es un rectángulo alineado.
static inline int giro_rectangulo(const double *p, int n) {
    if (n == 5 && p[8] == p[0] && p[9] == p[1]) n--;
    if (n != 4 || p[0] == p[4] || p[1] == p[5]) return 0;
    int signo = (p[4] > p[0]) == (p[5] > p[1]) ? 1 : -1;
    if (p[1] == p[3] && p[2] == p[4] && p[5] == p[7] && p[6] == p[0]) return signo;
    if (p[0] == p[2] && p[3] == p[5] && p[4] == p[6] && p[7] == p[1]) return -signo;
    return 0;
}

// --- imagen.c
// ¿Es una imagen que se puede reducir leyéndola por lotes? (Flate o sin filtro, 8 bits, gris o RGB, sin máscaras.)
int imagen_admitida(Doc *d, const Obj *img);
// Reduce la imagen a w x h píxeles promediando áreas. La textura es RGB.
int imagen_reducir(Doc *d, const Obj *img, int w, int h, Textura *t);

// --- sombra.c
// 0: no es de los que se dibujan aquí. 2: siempre (mallas grandes, funciones PostScript largas o con un bloque
// repetido). 1: función PostScript corta, que MuPDF dibuja bien por su cuenta; solo se toma cuando se están
// componiendo texturas de formularios en cascada, donde importa el coste y no la igualdad con MuPDF.
int sombra_admitida(Doc *d, const Obj *sh);
// Dibuja el sombreado en la ventana [x0, x0+w) x [y0, y0+h) del dispositivo. `ctm` lleva el espacio del
// sombreado a píxeles. La textura es RGBA: transparente donde el sombreado no pinta.
int sombra_dibujar(Doc *d, const Obj *sh, Mat ctm, int x0, int y0, int w, int h, Textura *t);

// Luminosidad (0 a 255, un byte por píxel) de un sombreado axial o radial sobre negro, en los w x h píxeles a
// los que lleva `ctm`: sirve de máscara suave sin pasar por MuPDF. 0 si el sombreado no es de esos.
int sombra_luminosidad(Doc *d, const Obj *sh, Mat ctm, int w, int h, uint8_t *px);

// --- patron.c
int patron_admitido(Doc *d, const Obj *pat);
// Dibuja el patrón de mosaico en una ventana del dispositivo. `base` lleva el espacio por defecto del
// contenido que usa el patrón a píxeles. La textura es RGBA.
int patron_dibujar(Doc *d, const Obj *pat, Mat base, int x0, int y0, int w, int h, Textura *t);
// Sueltan lo que guardan entre páginas (celdas de patrones, funciones compiladas), antes de cerrar el documento.
void patron_cerrar(void);
void sombra_cerrar(void);

// --- compone.c
enum {
    MEZCLA_NORMAL, MEZCLA_MULTIPLY, MEZCLA_SCREEN, MEZCLA_OVERLAY, MEZCLA_DARKEN, MEZCLA_LIGHTEN,
    MEZCLA_COLORDODGE, MEZCLA_COLORBURN, MEZCLA_HARDLIGHT, MEZCLA_SOFTLIGHT, MEZCLA_DIFFERENCE, MEZCLA_EXCLUSION,
    MEZCLA_HUE, MEZCLA_SATURATION, MEZCLA_COLOR, MEZCLA_LUMINOSITY
};
// Modo de mezcla por su nombre PDF, o -1 si no es ninguno de los de la norma.
int modo_mezcla(const char *nombre);
// Una textura RGBA premultiplicada que se compone sobre un lienzo del mismo formato.
typedef struct {
    const uint8_t *px;
    int w, h;
    ptrdiff_t paso;          // bytes por fila
    double m[6];             // del lienzo a la textura, las dos en píxeles continuos (centros en +0,5)
    int modo;                // MEZCLA_*
    float alfa;              // opacidad constante
    const uint8_t *mascara;  // máscara suave, un byte por píxel del lienzo (filas seguidas), o NULL
} Capa;
// Compone las n capas, en orden, sobre el lienzo de w x h (11.3.6 de ISO 32000-1), con todos los núcleos si
// es grande.
void componer(uint8_t *dst, int w, int h, ptrdiff_t paso, const Capa *capas, int n);
// Reduce una máscara de sw x sh a dw x dh promediando áreas.
void reducir_mascara(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh);

// --- puente.c
typedef struct Puente Puente;

// Fuente simple (un byte por carácter, escritura horizontal) tal como la carga MuPDF: métricas y contornos.
typedef struct {
    float avance[256];   // en fracciones de em
    float tinta[256];    // área de tinta del glifo, en em cuadrados
    float caja[256][4];  // caja de tinta, en em
    int cont[257];       // contornos del glifo c: del cont[c] al cont[c + 1] - 1
    int *ini;            // primer vértice de cada contorno (y uno más al final)
    float *pts;          // vértices (x, y) en em, con las curvas ya aplanadas
} Fuente;
// NULL si la fuente es compuesta, de tipo 3, vertical o no se puede cargar. No es segura entre hilos.
const Fuente *puente_fuente(Puente *p, Obj *fuente);

// --- motor.c
// Intenta dibujar la página entera con el intérprete vectorial. Devuelve 1 si lo hizo (imagen en `out`),
// 0 si la página no es para él (contenido corriente, o con operadores que no cubre).
int motor_dibujar(Doc *d, Puente *puente, const Pagina *p, const Geo *g, Imagen *out);
void motor_cerrar(void);

Puente *puente_nuevo(Doc *d, const char *ruta);
void puente_liberar(Puente *p);
// Dibuja la página con MuPDF y los recursos pesados sustituidos. 0 si falla (motivo en err).
int puente_dibujar(Puente *p, const Pagina *pg, int lado, Imagen *out, double *wpt, double *hpt, char *err, size_t nerr);
// MuPDF sin más, sobre el fichero original: para lo que el lector propio no entiende.
int puente_abrir_mupdf(Puente *p, int *paginas, char *err, size_t nerr);
int puente_dibujar_mupdf(Puente *p, int n, int lado, Imagen *out, double *wpt, double *hpt, char *err, size_t nerr);
const char *puente_version(void);
