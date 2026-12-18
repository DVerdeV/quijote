// Analizador léxico de streams de contenido.
#include "contenido.h"

// Clase del primer carácter de cada elemento.
enum { C_REG, C_BLANCO, C_NUM, C_BARRA, C_PAREN, C_MENOR, C_ABRE, C_CIERRA, C_COMENT, C_OTRO };
static uint8_t clase[256];
static uint8_t regular[256];  // carácter que puede formar parte de un nombre u operador

__attribute__((constructor)) static void preparar(void) {
    for (int c = 0; c < 256; c++) {
        clase[c] = C_REG;
        regular[c] = 1;
    }
    const char *blancos = " \n\r\t\f", *delim = "()<>[]{}/%";
    clase[0] = C_BLANCO;
    regular[0] = 0;
    for (const char *p = blancos; *p; p++) {
        clase[(uint8_t)*p] = C_BLANCO;
        regular[(uint8_t)*p] = 0;
    }
    for (const char *p = delim; *p; p++) {
        clase[(uint8_t)*p] = C_OTRO;
        regular[(uint8_t)*p] = 0;
    }
    for (int c = '0'; c <= '9'; c++) clase[c] = C_NUM;
    clase['+'] = clase['-'] = clase['.'] = C_NUM;
    clase['/'] = C_BARRA;
    clase['('] = C_PAREN;
    clase['<'] = C_MENOR;
    clase['['] = C_ABRE;
    clase[']'] = C_CIERRA;
    clase['%'] = C_COMENT;
}

TokClase token(Cursor *c, Token *t) {
    const uint8_t *p = c->p, *fin = c->fin;
    for (;;) {
        while (p < fin && clase[*p] == C_BLANCO) p++;
        if (p >= fin) {
            c->p = p;
            return t->clase = TK_FIN;
        }
        if (clase[*p] != C_COMENT) break;
        while (p < fin && *p != '\n' && *p != '\r') p++;
    }
    const uint8_t *ini = p;
    switch (clase[*p]) {
    case C_NUM: {
        // Camino corto para lo habitual: signo, cifras y decimales con una mantisa que cabe exacta.
        static const double pot[] = {1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
        const uint8_t *q = p;
        int neg = 0;
        if (*q == '-' || *q == '+') neg = *q++ == '-';
        uint64_t m = 0;
        const uint8_t *d0 = q;
        while (q < fin && (unsigned)(*q - '0') < 10) m = m * 10 + (unsigned)(*q++ - '0');
        const uint8_t *punto = q;
        int dec = 0;
        if (q < fin && *q == '.') {
            q++;
            while (q < fin && (unsigned)(*q - '0') < 10) m = m * 10 + (unsigned)(*q++ - '0');
            dec = (int)(q - punto - 1);
        }
        int cifras = (int)(q - d0) - (q > punto);
        if (cifras > 0 && cifras <= 15 && (q >= fin || !regular[*q])) {
            double v = (double)m / pot[dec];
            t->num = neg ? -v : v;
        } else {
            // Formas raras ("--1", muchas cifras, "1.2.3"): el lector general, y si no es un número, un operador.
            const uint8_t *r = p;
            int entero;
            if (!leer_numero(&r, fin, &t->num, &entero) || (r < fin && regular[*r])) {
                while (p < fin && regular[*p]) p++;
                if (p == ini) p++;
                t->txt = ini;
                t->n = (uint32_t)(p - ini);
                c->p = p;
                return t->clase = TK_OP;
            }
            q = r;
        }
        c->p = q;
        return t->clase = TK_NUM;
    }
    case C_BARRA:
        p++;
        t->txt = p;
        while (p < fin && regular[*p]) p++;
        t->n = (uint32_t)(p - t->txt);
        c->p = p;
        return t->clase = TK_NOMBRE;
    case C_PAREN: {
        int nivel = 1;
        const uint8_t *q = p + 1;
        for (; q < fin; q++) {
            if (*q == '\\')
                q++;
            else if (*q == '(')
                nivel++;
            else if (*q == ')' && --nivel == 0)
                break;
        }
        if (q >= fin) return t->clase = TK_ERROR;
        t->txt = p + 1;
        t->n = (uint32_t)(q - p - 1);
        c->p = q + 1;
        return t->clase = TK_CADENA;
    }
    case C_MENOR: {
        if (p + 1 < fin && p[1] == '<') {
            // Diccionario en línea (propiedades de contenido marcado): se entrega entero, sin interpretar.
            int nivel = 0;
            const uint8_t *q = p;
            while (q + 1 < fin) {
                if (q[0] == '<' && q[1] == '<') {
                    nivel++;
                    q += 2;
                } else if (q[0] == '>' && q[1] == '>') {
                    q += 2;
                    if (--nivel == 0) break;
                } else if (*q == '(') {
                    int par = 1;
                    for (q++; q < fin && par; q++) {
                        if (*q == '\\')
                            q++;
                        else if (*q == '(')
                            par++;
                        else if (*q == ')')
                            par--;
                    }
                } else
                    q++;
            }
            if (nivel) return t->clase = TK_ERROR;
            t->txt = p;
            t->n = (uint32_t)(q - p);
            c->p = q;
            return t->clase = TK_DIC;
        }
        const uint8_t *q = memchr(p, '>', (size_t)(fin - p));
        if (!q) return t->clase = TK_ERROR;
        t->txt = p + 1;
        t->n = (uint32_t)(q - p - 1);
        c->p = q + 1;
        return t->clase = TK_HEX;
    }
    case C_ABRE:
        c->p = p + 1;
        return t->clase = TK_ABRE;
    case C_CIERRA:
        c->p = p + 1;
        return t->clase = TK_CIERRA;
    case C_REG:
        while (p < fin && regular[*p]) p++;
        t->txt = ini;
        t->n = (uint32_t)(p - ini);
        c->p = p;
        return t->clase = TK_OP;
    default:
        // Delimitador suelto (")", ">", "{", "}"): se entrega como operador de un carácter y fallará arriba.
        t->txt = ini;
        t->n = 1;
        c->p = p + 1;
        return t->clase = TK_OP;
    }
}

int saltar_imagen_en_linea(Cursor *c) {
    Token t;
    for (;;) {
        TokClase k = token(c, &t);
        if (k == TK_FIN || k == TK_ERROR) return 0;
        if (op_es(&t, "ID")) break;
    }
    // Tras ID va un blanco y luego los datos, hasta un EI entre blancos.
    const uint8_t *p = c->p, *fin = c->fin;
    if (p < fin) p++;
    for (; p + 2 <= fin; p++) {
        if (p[0] == 'E' && p[1] == 'I' && (p + 2 == fin || !regular[p[2]]) && (p == c->p || !regular[p[-1]])) {
            c->p = p + 2;
            return 1;
        }
    }
    return 0;
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int nombre_copiar(const Token *t, char *buf, size_t cap) {
    size_t k = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        int ch = t->txt[i];
        if (ch == '#' && i + 2 < t->n + 0u && hexval(t->txt[i + 1]) >= 0 && hexval(t->txt[i + 2]) >= 0) {
            ch = hexval(t->txt[i + 1]) * 16 + hexval(t->txt[i + 2]);
            i += 2;
        }
        if (k + 1 >= cap) return 0;
        buf[k++] = (char)ch;
    }
    buf[k] = 0;
    return 1;
}

int nombre_es(const Token *t, const char *s) {
    if (t->clase != TK_NOMBRE) return 0;
    size_t n = strlen(s);
    if (t->n == n && !memcmp(t->txt, s, n)) return 1;
    if (!memchr(t->txt, '#', t->n)) return 0;
    char buf[256];
    return nombre_copiar(t, buf, sizeof buf) && !strcmp(buf, s);
}

size_t cadena_decodificar(const Token *t, uint8_t *buf, size_t cap) {
    size_t k = 0;
    const uint8_t *p = t->txt, *fin = p + t->n;
    if (t->clase == TK_HEX) {
        int alto = -1;
        for (; p < fin; p++) {
            int h = hexval(*p);
            if (h < 0) continue;
            if (alto < 0)
                alto = h;
            else {
                if (k < cap) buf[k++] = (uint8_t)(alto * 16 + h);
                alto = -1;
            }
        }
        if (alto >= 0 && k < cap) buf[k++] = (uint8_t)(alto * 16);
        return k;
    }
    for (; p < fin; p++) {
        int ch = *p;
        if (ch == '\\' && p + 1 < fin) {
            ch = *++p;
            switch (ch) {
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case '\r':
                if (p + 1 < fin && p[1] == '\n') p++;
                continue;
            case '\n': continue;
            default:
                if (ch >= '0' && ch <= '7') {
                    int v = ch - '0';
                    for (int j = 0; j < 2 && p + 1 < fin && p[1] >= '0' && p[1] <= '7'; j++) v = v * 8 + (*++p - '0');
                    ch = v & 0xFF;
                }
            }
        }
        if (k < cap) buf[k++] = (uint8_t)ch;
    }
    return k;
}
