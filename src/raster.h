// Rasterizadores de la ruta vectorial sobre un lienzo RGB en coma flotante (fondo blanco, sin alfa).
//
// Todos pintan «encima» con una opacidad por píxel igual al área cubierta, sin engordar nada: un trazo de una
// centésima de píxel oscurece una centésima. Cada función recibe la franja de filas [fila0, fila1) que puede
// tocar, para poder repartir el lienzo entre hilos sin que se pisen.
#pragma once
#include "base.h"

typedef struct {
    int w, h;
    float *px;    // 3 valores por píxel, de 0 a 1 (premultiplicados si alfa != NULL)
    int base;     // fila del lienzo que corresponde a la primera de `px` (0 salvo en las tiras sueltas)
    float *alfa;  // opcional: 1 valor por píxel para componer sobre fondo transparente (formularios cacheados)
} Lienzo;

// Rectángulo alineado con los ejes, con cobertura exacta en los bordes.
void pintar_caja(Lienzo *l, int fila0, int fila1, double x0, double y0, double x1, double y1, const float *rgb, float alfa);

// Segmentos más finos que un píxel cuyo ancho varía linealmente de w0 a w1: cada uno deja en los píxeles que
// cruza el área del tramo que les corresponde. Sirve para trazos finos y para agujas (triángulos finísimos).
// Se hace en dos tiempos, pensando en muchos seguidos del mismo color: cada uno suma su «espesor óptico» (-ln de
// lo que deja pasar) en un plano de un solo canal, y al final se revela el plano entero de una vez. Da lo mismo
// que pintarlos uno tras otro, con un tercio de las escrituras.
// `plano` tiene w valores por fila y empieza en la fila `base`; solo se tocan las filas [fila0, fila1).
// `caja` (x mínimo, x máximo, fila mínima, fila máxima) va creciendo con lo depositado.
// `largo` es la longitud del segmento (quien llama ya la tiene, y se pide una vez por cada franja que cruza).
void acumular_fino(float *plano, int w, int base, int fila0, int fila1, double x0, double y0, double x1, double y1, double w0,
                   double w1, double largo, float alfa, int *caja);
void revelar_fino(Lienzo *l, float *plano, int base, const int *caja, const float *rgb);

// Polígonos con cobertura exacta por acumulación de áreas con signo. `ini` tiene ncont + 1 índices de vértice.
// regla: 0 número de vueltas distinto de cero, 1 par-impar.
void pintar_poligonos(Lienzo *l, int fila0, int fila1, const float *pts, const int *ini, int ncont, int regla, const float *rgb,
                      float alfa);

// Cuadrilátero convexo muestreado en el centro de cada píxel (sin suavizado de bordes): es como se pintan los
// trazos anchos cuyo patrón de guiones se ha sustituido por su tono medio, para que dos franjas contiguas no
// dejen una costura.
void pintar_banda(Lienzo *l, int fila0, int fila1, const double *q, const float *rgb, float alfa);

// Textura RGBA premultiplicada (o RGB) de 8 bits colocada en (x0, y0), compuesta encima.
void pintar_textura_en(Lienzo *l, int fila0, int fila1, const uint8_t *px, int tw, int th, int n, int x0, int y0, float alfa);
// Atajo cuando la textura coincide con el lienzo entero.
void pintar_textura(Lienzo *l, int fila0, int fila1, const uint8_t *px, int n, float alfa);

// n valores de 0 a 1 pasados a bytes, con redondeo.
void a_bytes(const float *p, uint8_t *q, size_t n);
