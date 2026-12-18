// Analizador léxico de streams de contenido (ISO 32000-1, 7.8.2): operandos y operadores.
#pragma once
#include "pdf.h"

typedef enum { TK_FIN, TK_NUM, TK_NOMBRE, TK_CADENA, TK_HEX, TK_ABRE, TK_CIERRA, TK_DIC, TK_OP, TK_ERROR } TokClase;

typedef struct {
    const uint8_t *p, *fin;
} Cursor;

typedef struct {
    TokClase clase;
    double num;          // TK_NUM
    const uint8_t *txt;  // nombre sin la barra, interior de la cadena, o texto del operador, sin copiar
    uint32_t n;
} Token;

// Siguiente elemento. TK_FIN al acabarse la entrada; TK_ERROR si algo queda a medias (cadena o diccionario
// sin cerrar), con el cursor donde empezaba.
TokClase token(Cursor *c, Token *t);
// Tras el operador BI: salta el diccionario abreviado, ID, los datos y EI. Devuelve 0 si no encuentra el final.
int saltar_imagen_en_linea(Cursor *c);
// Compara un nombre (que puede llevar escapes #xx) con una cadena C.
int nombre_es(const Token *t, const char *s);
// Copia el nombre decodificado; devuelve 0 si no cabe.
int nombre_copiar(const Token *t, char *buf, size_t cap);
// Decodifica una cadena literal o hexadecimal en buf; devuelve su longitud (truncada a cap).
size_t cadena_decodificar(const Token *t, uint8_t *buf, size_t cap);
static inline int op_es(const Token *t, const char *s) {
    size_t n = strlen(s);
    return t->clase == TK_OP && t->n == n && !memcmp(t->txt, s, n);
}
