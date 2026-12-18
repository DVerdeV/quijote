// Funciones PDF de tipo 4 (calculadora PostScript, ISO 32000-1, 7.10.5) compiladas para evaluarse por lotes.
//
// El programa se ejecuta simbólicamente una vez: cada operador de pila (dup, exch, roll...) se resuelve al
// compilar y los if/ifelse se convierten en selecciones, así que queda un grafo de expresiones puras sin pila.
// Ese grafo se evalúa para cientos de puntos a la vez, operación por operación, sobre vectores.
//
// Reenrollado de bucles: el lenguaje no tiene bucles, de modo que una iteración se escribe repitiendo el mismo
// bloque N veces. Si el programa contiene un bloque repetido, se compila una sola vez y se ejecuta como bucle:
//   - si una pasada deja la pila como estaba, todas las siguientes también, y se termina ahí (es lo que pasa
//     cuando el bloque es «condición { cuerpo } if» y la condición deja de cumplirse);
//   - si el estado se repite (órbita periódica, detectada con el método de Brent), el resto de las vueltas
//     recorren el mismo ciclo y se saltan de golpe; los contadores que avanzan a paso fijo se adelantan
//     lo que corresponde.
// Los dos atajos dan exactamente el mismo resultado que ejecutar las N repeticiones.
#pragma once
#include "pdf.h"

typedef struct Funcion Funcion;

// NULL si no es una función de tipo 4 o usa algo que no se puede compilar (tipos mezclados, pila que
// depende de los datos...): en ese caso se queda con ella MuPDF.
Funcion *funcion_compilar(Doc *d, const Obj *f);
void funcion_liberar(Funcion *f);
int funcion_entradas(const Funcion *f);
int funcion_salidas(const Funcion *f);
// Repeticiones del bloque reenrollado (0 si el programa no tiene ninguno) y operadores del programa.
int funcion_repeticiones(const Funcion *f);
int funcion_operadores(const Funcion *f);
// ¿El bloque reenrollado se ha compilado a código nativo? (Solo en ARM64; QUIJOTE_SIN_JIT=1 lo impide.)
int funcion_nativa(const Funcion *f);

// Evalúa n puntos. ent[k] apunta a los n valores de la entrada k; sal[k], a donde van los de la salida k.
// Las entradas se recortan a /Domain y las salidas a /Range. Se puede llamar desde varios hilos a la vez.
void funcion_evaluar(const Funcion *f, const double *const *ent, double *const *sal, size_t n);

// Lo mismo por tandas, para quien tiene muchos puntos que evaluar: los resultados no salen en orden ni al
// acabar cada tanda, sino cuando termina cada punto (uno puede necesitar miles de vueltas y su vecino ninguna),
// y se entregan por grupos con el `destino` que se dio a cada uno. Cada hilo usa su propio evaluador.
typedef void (*FuncionSalida)(void *ctx, const uint32_t *destino, double *const *sal, int n);
typedef struct Evaluador Evaluador;
Evaluador *evaluador_nuevo(const Funcion *f, FuncionSalida salida, void *ctx);
void evaluador_poner(Evaluador *e, const double *const *ent, const uint32_t *destino, size_t n);
void evaluador_terminar(Evaluador *e);  // acaba los puntos que queden en marcha y libera el evaluador
