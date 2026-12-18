// Lector de la estructura de un PDF: objetos, tabla xref (clásica y en stream), object streams y árbol de páginas.
//
// Es independiente de MuPDF. Los números se leen en doble precisión, los diccionarios se consultan por clave
// (el orden y el formato con que se escribieron no importan) y los streams grandes nunca se cargan enteros.
// Lo que no entiende (cifrado, xref rota, filtros raros en la propia estructura) lo deja a MuPDF.
#pragma once
#include "base.h"

typedef enum { T_NULO, T_BOOL, T_ENT, T_REAL, T_NOMBRE, T_CADENA, T_LISTA, T_DIC, T_REF } Tipo;

typedef struct Obj Obj;
typedef struct {
    const char *clave;
    Obj *valor;
} Par;
struct Obj {
    uint8_t tipo;
    union {
        int b;
        int64_t i;
        double r;
        const char *nombre;
        struct {
            const uint8_t *p;
            size_t n;
        } cad;
        struct {
            Obj **v;
            int n;
        } lista;
        struct {
            Par *v;
            int n;
            int num;        // número de objeto si es un objeto indirecto (0 si va incrustado)
            int64_t flujo;  // posición en el fichero de los datos del stream, o -1
        } dic;
        struct {
            int num, gen;
        } ref;
    };
};

// --- Analizador de objetos (objetos.c). Trabaja sobre memoria; lo creado vive en la arena.
typedef struct {
    const uint8_t *p, *fin;
    Arena *a;
    int prof;
} Lex;
Obj *leer_objeto(Lex *lx);  // NULL si hay un error de sintaxis o se acaba la entrada
void saltar_blancos(Lex *lx);
int es_blanco(int c);
int es_delimitador(int c);
// Número PDF en *pp (ya situado en su primer carácter). Devuelve 0 si no lo es.
int leer_numero(const uint8_t **pp, const uint8_t *fin, double *r, int *entero);

// --- Documento (fichero.c)
typedef struct Doc Doc;
Doc *doc_abrir(const char *ruta, char *error, size_t tam);
void doc_cerrar(Doc *d);
int doc_fd(Doc *d);
int doc_cargas(Doc *d);  // object streams decodificados hasta ahora
int64_t doc_tam(Doc *d);
int doc_num_objetos(Doc *d);
Obj *doc_trailer(Doc *d);
// Objeto indirecto ya analizado (se guarda en caché), o NULL. No es seguro entre hilos.
Obj *doc_objeto(Doc *d, int num);
// Igual, sin caché y en una arena del llamante: se puede usar desde varios hilos.
Obj *doc_objeto_en(Doc *d, int num, Arena *a);
// Tipo de entrada de la xref: 0 libre o inexistente, 1 en el fichero, 2 dentro de un object stream.
int doc_xref(Doc *d, int num, int64_t *a, int *b);
// Avisa de que se va a consultar pronto la entrada de `num` (la trae a la caché).
void doc_xref_avisar(Doc *d, int num);

Obj *resolver(Doc *d, Obj *o);                        // sigue las referencias; nunca devuelve T_REF
Obj *dic_crudo(const Obj *dic, const char *clave);    // sin resolver; NULL si no está
Obj *dic_get(Doc *d, const Obj *dic, const char *clave);
Obj *lista_get(Doc *d, const Obj *lista, int i);
static inline int es_dic(const Obj *o) { return o && o->tipo == T_DIC; }
static inline int es_lista(const Obj *o) { return o && o->tipo == T_LISTA; }
static inline int es_num(const Obj *o) { return o && (o->tipo == T_ENT || o->tipo == T_REAL); }
static inline int es_flujo(const Obj *o) { return o && o->tipo == T_DIC && o->dic.flujo >= 0; }
static inline double num(const Obj *o, double def) {
    return !o ? def : o->tipo == T_ENT ? (double)o->i : o->tipo == T_REAL ? o->r : def;
}
static inline int es_nombre(const Obj *o, const char *s) { return o && o->tipo == T_NOMBRE && !strcmp(o->nombre, s); }
// Lee n números de una lista. Devuelve 0 si no es una lista de exactamente n números.
int lista_nums(Doc *d, const Obj *lista, double *v, int n);

// --- Streams
enum { FILTRO_NINGUNO, FILTRO_FLATE, FILTRO_OTRO };
// Posición y longitud de los datos sin decodificar, y qué hace falta para decodificarlos.
// FILTRO_FLATE solo si es un único FlateDecode sin predictor.
int flujo_info(Doc *d, const Obj *s, int64_t *pos, int64_t *len);
// Datos decodificados en un búfer nuevo (con INFLAR_RELLENO bytes a cero detrás). Admite Flate (también con
// predictores PNG y TIFF), ASCIIHex y ASCII85. NULL si usa otro filtro, hay un error o pasa de `max`.
uint8_t *flujo_datos(Doc *d, const Obj *s, size_t *n, size_t max);
// Bytes tal cual están en el fichero.
uint8_t *flujo_crudo(Doc *d, const Obj *s, size_t *n, size_t max);

// --- Árbol de páginas (arbol.c)
typedef struct {
    Obj *pagina;               // diccionario de la página
    Obj *mediabox, *cropbox;   // heredados si hace falta (pueden ser NULL)
    Obj *recursos;
    int rotar;
    double unidad;             // /UserUnit
} Pagina;
int doc_paginas(Doc *d);  // /Count de la raíz; -1 si el árbol no se entiende
// Página n (desde 0) con sus atributos heredados. 0 si no la encuentra.
int doc_pagina(Doc *d, int n, Pagina *p);
