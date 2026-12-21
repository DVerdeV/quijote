// Analizador léxico y sintáctico de objetos PDF (ISO 32000-1, 7.2 y 7.3).
#include "pdf.h"

int es_blanco(int c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == 0; }
int es_delimitador(int c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' || c == '/' ||
           c == '%';
}
enum { LOCAL = 24 };
static inline int es_regular(int c) { return !es_blanco(c) && !es_delimitador(c); }

void saltar_blancos(Lex *lx) {
    const uint8_t *p = lx->p, *fin = lx->fin;
    while (p < fin) {
        if (es_blanco(*p))
            p++;
        else if (*p == '%')
            while (p < fin && *p != '\n' && *p != '\r') p++;
        else
            break;
    }
    lx->p = p;
}

int leer_numero(const uint8_t **pp, const uint8_t *fin, double *r, int *entero) {
    static const double pot[] = {1,    1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    const uint8_t *p = *pp, *ini;
    int neg = 0;
    if (p < fin && (*p == '-' || *p == '+')) neg = *p++ == '-';
    // Algunos generadores escriben "--5": se admite como hace todo el mundo.
    while (p < fin && *p == '-') p++;
    ini = p;
    uint64_t m = 0;
    int digitos = 0, decimales = 0, punto = 0;
    for (; p < fin; p++) {
        unsigned c = (unsigned)*p - '0';
        if (c < 10) {
            if (digitos < 19) {
                m = m * 10 + c;
                digitos++;
                decimales += punto;
            } else if (!punto) {
                digitos = 99;  // demasiadas cifras enteras para el camino exacto
            }
        } else if (*p == '.' && !punto)
            punto = 1;
        else
            break;
    }
    if (p == ini || (p == ini + 1 && punto)) return 0;
    double v;
    if (digitos <= 19 && m < ((uint64_t)1 << 53) && decimales <= 22)
        v = (double)m / pot[decimales];  // mantisa y potencia exactas: la división redondea bien
    else {
        char tmp[400];
        size_t n = (size_t)(p - ini);
        if (n >= sizeof tmp) n = sizeof tmp - 1;
        memcpy(tmp, ini, n);
        tmp[n] = 0;
        v = strtod(tmp, NULL);
    }
    *r = neg ? -v : v;
    *entero = !punto && digitos <= 18;
    *pp = p;
    return 1;
}

static Obj *nuevo(Lex *lx, Tipo t) {
    Obj *o = arena_pedir(lx->a, sizeof *o);
    memset(o, 0, sizeof *o);
    o->tipo = (uint8_t)t;
    return o;
}

static int hex(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static const char *leer_nombre(Lex *lx) {
    const uint8_t *p = lx->p + 1, *ini = p;
    while (p < lx->fin && es_regular(*p)) p++;
    size_t n = (size_t)(p - ini);
    char *s = arena_pedir(lx->a, n + 1), *q = s;
    for (const uint8_t *c = ini; c < p; c++) {
        if (*c == '#' && c + 2 < p && hex(c[1]) >= 0 && hex(c[2]) >= 0) {
            *q++ = (char)(hex(c[1]) * 16 + hex(c[2]));
            c += 2;
        } else
            *q++ = (char)*c;
    }
    *q = 0;
    lx->p = p;
    return s;
}

static Obj *leer_cadena(Lex *lx) {
    const uint8_t *p = lx->p + 1, *fin = lx->fin;
    // Primera pasada: encontrar el cierre (paréntesis equilibrados, barras de escape).
    const uint8_t *c = p;
    int nivel = 1;
    for (; c < fin; c++) {
        if (*c == '\\')
            c++;
        else if (*c == '(')
            nivel++;
        else if (*c == ')' && --nivel == 0)
            break;
    }
    if (c >= fin) return NULL;
    uint8_t *s = arena_pedir(lx->a, (size_t)(c - p) + 1), *q = s;
    for (; p < c; p++) {
        if (*p != '\\') {
            *q++ = *p;
            continue;
        }
        p++;
        switch (*p) {
        case 'n': *q++ = '\n'; break;
        case 'r': *q++ = '\r'; break;
        case 't': *q++ = '\t'; break;
        case 'b': *q++ = '\b'; break;
        case 'f': *q++ = '\f'; break;
        case '\r':
            if (p + 1 < c && p[1] == '\n') p++;
            break;
        case '\n': break;
        default:
            if (*p >= '0' && *p <= '7') {
                int v = *p - '0';
                for (int k = 0; k < 2 && p + 1 < c && p[1] >= '0' && p[1] <= '7'; k++) v = v * 8 + (*++p - '0');
                *q++ = (uint8_t)v;
            } else
                *q++ = *p;
        }
    }
    Obj *o = nuevo(lx, T_CADENA);
    o->cad.p = s;
    o->cad.n = (size_t)(q - s);
    lx->p = c + 1;
    return o;
}

static Obj *leer_hex(Lex *lx) {
    const uint8_t *p = lx->p + 1, *fin = lx->fin, *c = p;
    while (c < fin && *c != '>') c++;
    if (c >= fin) return NULL;
    uint8_t *s = arena_pedir(lx->a, (size_t)(c - p) / 2 + 2), *q = s;
    int alto = -1;
    for (; p < c; p++) {
        int h = hex(*p);
        if (h < 0) continue;
        if (alto < 0)
            alto = h;
        else {
            *q++ = (uint8_t)(alto * 16 + h);
            alto = -1;
        }
    }
    if (alto >= 0) *q++ = (uint8_t)(alto * 16);
    Obj *o = nuevo(lx, T_CADENA);
    o->cad.p = s;
    o->cad.n = (size_t)(q - s);
    lx->p = c + 1;
    return o;
}

static int palabra(Lex *lx, const char *s) {
    size_t n = strlen(s);
    if ((size_t)(lx->fin - lx->p) < n || memcmp(lx->p, s, n)) return 0;
    if (lx->p + n < lx->fin && es_regular(lx->p[n])) return 0;
    lx->p += n;
    return 1;
}

Obj *leer_objeto(Lex *lx) {
    saltar_blancos(lx);
    if (lx->p >= lx->fin || lx->prof > 200) return NULL;
    int c = *lx->p;
    if (c == '/') {
        Obj *o = nuevo(lx, T_NOMBRE);
        o->nombre = leer_nombre(lx);
        return o;
    }
    if (c == '(') return leer_cadena(lx);
    if (c == '[') {
        lx->p++;
        // Los elementos se juntan en la pila y solo pasan al montón si son muchos.
        Obj *local[LOCAL], **v = local;
        size_t n = 0, cap = LOCAL;
        Obj *o = NULL;
        lx->prof++;
        for (;;) {
            saltar_blancos(lx);
            if (lx->p >= lx->fin) break;
            if (*lx->p == ']') {
                lx->p++;
                o = nuevo(lx, T_LISTA);
                o->lista.n = (int)n;
                o->lista.v = arena_pedir(lx->a, n * sizeof(Obj *));
                if (n) memcpy(o->lista.v, v, n * sizeof(Obj *));
                break;
            }
            Obj *e = leer_objeto(lx);
            if (!e) break;
            if (n == cap) {
                cap *= 4;
                Obj **w = xmalloc(cap * sizeof *w);
                memcpy(w, v, n * sizeof *w);
                if (v != local) free(v);
                v = w;
            }
            v[n++] = e;
        }
        lx->prof--;
        if (v != local) free(v);
        return o;
    }
    if (c == '<') {
        if (lx->p + 1 < lx->fin && lx->p[1] == '<') {
            lx->p += 2;
            Par local[LOCAL], *v = local;
            size_t n = 0, cap = LOCAL;
            Obj *o = NULL;
            lx->prof++;
            for (;;) {
                saltar_blancos(lx);
                if (lx->p + 1 >= lx->fin) break;
                if (lx->p[0] == '>' && lx->p[1] == '>') {
                    lx->p += 2;
                    o = nuevo(lx, T_DIC);
                    o->dic.n = (int)n;
                    o->dic.flujo = -1;
                    o->dic.v = arena_pedir(lx->a, n * sizeof(Par));
                    if (n) memcpy(o->dic.v, v, n * sizeof(Par));
                    break;
                }
                if (*lx->p != '/') break;
                Par par;
                par.clave = leer_nombre(lx);
                par.valor = leer_objeto(lx);
                if (!par.valor) break;
                if (n == cap) {
                    cap *= 4;
                    Par *w = xmalloc(cap * sizeof *w);
                    memcpy(w, v, n * sizeof *w);
                    if (v != local) free(v);
                    v = w;
                }
                v[n++] = par;
            }
            lx->prof--;
            if (v != local) free(v);
            return o;
        }
        return leer_hex(lx);
    }
    if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.') {
        double r;
        int entero;
        const uint8_t *p = lx->p;
        if (!leer_numero(&p, lx->fin, &r, &entero)) return NULL;
        lx->p = p;
        if (entero && r >= 0 && r <= 2147483647.0) {
            // ¿Referencia "num gen R"?
            Lex q = *lx;
            saltar_blancos(&q);
            double g;
            int ge;
            const uint8_t *p2 = q.p;
            if (p2 < q.fin && *p2 >= '0' && *p2 <= '9' && leer_numero(&p2, q.fin, &g, &ge) && ge && g >= 0 && g <= 2147483647.0) {
                q.p = p2;
                saltar_blancos(&q);
                if (q.p < q.fin && *q.p == 'R' && (q.p + 1 >= q.fin || !es_regular(q.p[1]))) {
                    Obj *o = nuevo(lx, T_REF);
                    o->ref.num = (int)r;
                    o->ref.gen = (int)g;
                    lx->p = q.p + 1;
                    return o;
                }
            }
        }
        int cabe_i64 = entero && r >= -9007199254740992.0 && r <= 9007199254740992.0;
        Obj *o = nuevo(lx, cabe_i64 ? T_ENT : T_REAL);
        if (cabe_i64)
            o->i = (int64_t)r;
        else
            o->r = r;
        return o;
    }
    if (palabra(lx, "true") || palabra(lx, "false")) {
        Obj *o = nuevo(lx, T_BOOL);
        o->b = lx->p[-1] == 'e' && lx->p[-2] == 'u';
        return o;
    }
    if (palabra(lx, "null")) return nuevo(lx, T_NULO);
    return NULL;
}

Obj *dic_crudo(const Obj *dic, const char *clave) {
    if (!es_dic(dic)) return NULL;
    for (int i = 0; i < dic->dic.n; i++)
        if (!strcmp(dic->dic.v[i].clave, clave)) return dic->dic.v[i].valor;
    return NULL;
}
