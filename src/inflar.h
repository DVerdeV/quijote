// Descompresor Deflate propio: rápido, reanudable y con decodificación especulativa en paralelo.
//
// Un flujo Deflate es secuencial, pero sus bloques empiezan en posiciones de bit reconocibles. `flujo_tuberia`
// reparte la entrada en zonas, busca en cada una el primer bloque dinámico válido y las decodifica a la vez. Como
// una zona no conoce los 32 KiB anteriores, escribe símbolos de 16 bits en los que una referencia a esa ventana
// desconocida queda como marcador (0x8000 + posición); en cuanto la ventana propia ya no contiene marcadores
// pasa a bytes. Un único «cosedor» recorre el flujo en orden: comprueba que cada tramo empezó exactamente donde
// terminó lo anterior, le da su ventana y lo entrega; lo que no encaje (un comienzo en falso, bloques fijos o
// almacenados, una zona que comprime tanto que no cabe) lo decodifica él mismo desde el último punto bueno.
//
// Todo va en cadena, sin esperas entre etapas: mientras unos hilos decodifican por delante, otros resuelven los
// marcadores de lo ya cosido y se lo pasan a quien usa los datos, y solo las dos etapas que lo exigen (coser y
// `orden`) van de una en una.
#pragma once
#include "base.h"

// Una pasada, de memoria a memoria. `zlib`: el flujo lleva la cabecera de dos bytes de zlib.
// Devuelve los bytes escritos, -1 si los datos son inválidos o -2 si no caben (hace falta sitio para la
// salida y INFLAR_COLA + 1 bytes más). La entrada debe tener INFLAR_RELLENO bytes legibles tras src + n.
enum { INFLAR_RELLENO = 32, INFLAR_COLA = 400 };
ptrdiff_t inflar_bloque(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int zlib);

// Igual, a un búfer nuevo que crece hasta `max` bytes. NULL si hay error. `pista` es el tamaño que se espera
// (0 si no se sabe). Con `rellena`, la entrada ya tiene INFLAR_RELLENO bytes a cero detrás y no se copia.
uint8_t *inflar_malloc(const uint8_t *src, size_t n, int zlib, size_t max, size_t *len);
uint8_t *inflar_rellena(const uint8_t *src, size_t n, int zlib, size_t max, size_t pista, size_t *len);

// Parte consecutiva del flujo decodificado.
typedef struct {
    const uint8_t *datos;
    size_t n;
    uint64_t pos;  // posición del primer byte dentro del flujo decodificado
    int ranura;    // identifica la parte (de 0 a FLUJO_RANURAS - 1) desde `mapa` hasta que vuelve `orden`
    int hilo;      // hilo que ejecuta la llamada (de 0 a hilos - 1), para quien quiera memoria privada
} Parte;
enum { FLUJO_RANURAS = 64 };

typedef struct {
    int fd;            // fichero abierto para lectura (pread, sin estado compartido)
    int64_t pos, len;  // bytes del flujo en el fichero
    int flate;         // 1: zlib/Deflate; 0: sin filtro
    size_t trozo;      // bytes de entrada por zona (0: valor por defecto)
    int hilos;         // 0: según los núcleos; 1: todo en serie y sin especular
    // Etapa en paralelo: se llama desde cualquier hilo, a la vez para partes distintas y sin orden.
    //   a_trozos = 0: una llamada por parte, con todos sus bytes seguidos; siguen ahí hasta que vuelve `orden`.
    //   a_trozos = 1: varias llamadas por parte, con trozos pequeños y consecutivos que solo valen durante la
    //                 llamada (los marcadores se resuelven sobre una memoria que cabe en la caché). Es para
    //                 quien solo quiere reducir los datos (sumarlos, por ejemplo) y no conservarlos.
    void (*mapa)(void *ctx, const Parte *p);
    int a_trozos;
    // Etapa en serie: una llamada por parte, en el orden del flujo y cuando su `mapa` ha terminado.
    // Devuelve distinto de cero para cortar. Con a_trozos, `datos` es NULL.
    int (*orden)(void *ctx, const Parte *p);
    void *ctx;
} FlujoCfg;

// Recorre el flujo entero. 0 si llegó al final; -1 si los datos están corruptos; el valor de `orden` si pidió
// parar. Mientras dura, `paralelo` (base.h) reparte entre los hilos de la tubería si se llama desde `orden`.
int flujo_tuberia(const FlujoCfg *cfg);

// Estadísticas de la última llamada (para el informe y las pruebas).
typedef struct {
    int partes, tramos_ok, tramos_descartados, seguidas;  // seguidas: partes que decodificó el cosedor
    uint64_t bytes16, bytes8;
    // Segundos sumados entre todos los hilos: leer la entrada y buscar bloques, decodificar a ciegas, coser
    // (con lo que decodifica el cosedor), resolver y `mapa`, `orden`, y esperando sin nada que hacer.
    double t_leer, t_decodificar, t_coser, t_mapa, t_orden, t_espera;
} FlujoEstad;
extern FlujoEstad flujo_estad;
