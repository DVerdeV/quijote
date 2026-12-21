// Fichero PDF: tabla de referencias cruzadas, carga de objetos y decodificación de streams pequeños.
#include "pdf.h"
#include "inflar.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// Entrada de la xref empaquetada en 64 bits: los 2 bits bajos son el tipo.
//   1: el resto es la posición en el fichero.   2: (object stream << 24 | índice).   3: libre.   0: sin definir.
enum { X_NADA, X_FICHERO, X_CONTENEDOR, X_LIBRE };

typedef struct {
    int num;
    uint8_t *datos;
    size_t n;
    int cuantos, primero;
    int *nums, *pos;
    uint64_t uso;
} Contenedor;

enum { MAX_CONT = 24 };

struct Doc {
    int fd;
    int64_t tam;
    uint64_t *xref;
    int nx;
    Obj *trailer;
    Arena arena;
    // Caché de objetos: tabla de dispersión abierta de número -> objeto.
    int *claves;
    Obj **valores;
    int cap, usados;
    Contenedor cont[MAX_CONT];
    uint64_t reloj_uso;
    int cargas;    // object streams decodificados hasta ahora
    void *indice;  // índice del árbol de páginas (arbol.c)
    void (*liberar_indice)(void *);
};

int doc_fd(Doc *d) { return d->fd; }
int doc_cargas(Doc *d) { return d->cargas; }
int64_t doc_tam(Doc *d) { return d->tam; }
int doc_num_objetos(Doc *d) { return d->nx; }
Obj *doc_trailer(Doc *d) { return d->trailer; }
void **doc_indice(Doc *d, void (*liberar)(void *)) {
    d->liberar_indice = liberar;
    return &d->indice;
}

static int leer_en(Doc *d, int64_t pos, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t k = pread(d->fd, p, n, pos);
        if (k <= 0) return 0;
        p += k;
        pos += k;
        n -= (size_t)k;
    }
    return 1;
}

int doc_xref(Doc *d, int num, int64_t *a, int *b) {
    if (num <= 0 || num >= d->nx) return 0;
    uint64_t e = d->xref[num];
    int tipo = (int)(e & 3);
    if (tipo == X_FICHERO) {
        *a = (int64_t)(e >> 2);
        *b = 0;
        return 1;
    }
    if (tipo == X_CONTENEDOR) {
        *a = (int64_t)(e >> 26);
        *b = (int)((e >> 2) & 0xFFFFFF);
        return 2;
    }
    return 0;
}

void doc_xref_avisar(Doc *d, int num) {
    if (num > 0 && num < d->nx) __builtin_prefetch(d->xref + num);
}

// Analiza "num gen obj ..." en la posición dada. Si es un stream, anota dónde empiezan sus datos.
// Lee una ventana del fichero y la agranda si el objeto no cabe.
static Obj *analizar_en(Doc *d, int64_t pos, int num, Arena *a) {
    if (pos < 0 || pos >= d->tam) return NULL;
    for (size_t tam = 2048;; tam *= 16) {
        size_t n = (size_t)MIN((int64_t)tam, d->tam - pos);
        int todo = n >= (size_t)(d->tam - pos) || tam > ((size_t)1 << 28);
        uint8_t *buf = xmalloc(n + 1);
        if (!leer_en(d, pos, buf, n)) {
            free(buf);
            return NULL;
        }
        buf[n] = 0;
        Lex lx = {buf, buf + n, a, 0};
        saltar_blancos(&lx);
        double v, g;
        int e1, e2;
        const uint8_t *p = lx.p;
        int cabecera = leer_numero(&p, lx.fin, &v, &e1) && e1 && (int)v == num;
        if (cabecera) {
            lx.p = p;
            saltar_blancos(&lx);
            p = lx.p;
            cabecera = leer_numero(&p, lx.fin, &g, &e2) && e2;
            lx.p = p;
            saltar_blancos(&lx);
            cabecera = cabecera && lx.fin - lx.p >= 3 && !memcmp(lx.p, "obj", 3);
        }
        if (!cabecera) {
            free(buf);
            return NULL;
        }
        lx.p += 3;
        Obj *o = leer_objeto(&lx);
        if (o && o->tipo == T_DIC) {
            o->dic.num = num;
            saltar_blancos(&lx);
            if (lx.fin - lx.p < 8 && !todo)
                o = NULL;  // no se ve si detrás viene "stream": hace falta más ventana
            else if (lx.fin - lx.p >= 6 && !memcmp(lx.p, "stream", 6)) {
                const uint8_t *q = lx.p + 6;
                if (q < lx.fin && *q == '\r') q++;
                if (q < lx.fin && *q == '\n') q++;
                o->dic.flujo = pos + (q - buf);
            }
        }
        free(buf);
        if (o || todo) return o;
    }
}

static void liberar_contenedor(Contenedor *c) {
    free(c->datos);
    free(c->nums);
    free(c->pos);
    memset(c, 0, sizeof *c);
}

// Carga y decodifica un object stream (7.5.7) y lee su índice de pares (número, posición).
static int cargar_contenedor(Doc *d, int num, Contenedor *c, Arena *a) {
    int64_t pos;
    int idx;
    if (doc_xref(d, num, &pos, &idx) != 1) return 0;
    Obj *o = analizar_en(d, pos, num, a);
    if (!es_flujo(o) || !es_nombre(dic_crudo(o, "Type"), "ObjStm")) return 0;
    Obj *on = dic_crudo(o, "N"), *of = dic_crudo(o, "First");
    if (!on || on->tipo != T_ENT || !of || of->tipo != T_ENT || on->i < 0 || on->i > 10000000 || of->i < 0) return 0;
    size_t n;
    uint8_t *datos = flujo_datos(d, o, &n, (size_t)1 << 30);
    if (!datos) return 0;
    c->num = num;
    c->datos = datos;
    c->n = n;
    c->cuantos = (int)on->i;
    c->primero = (int)of->i;
    c->nums = xmalloc(sizeof(int) * (size_t)(c->cuantos + 1));
    c->pos = xmalloc(sizeof(int) * (size_t)(c->cuantos + 1));
    const uint8_t *p = datos, *fin = datos + MIN(n, (size_t)c->primero);
    for (int i = 0; i < c->cuantos; i++) {
        double x, y;
        int e;
        while (p < fin && es_blanco(*p)) p++;
        if (!leer_numero(&p, fin, &x, &e) || !e) goto mal;
        while (p < fin && es_blanco(*p)) p++;
        if (!leer_numero(&p, fin, &y, &e) || !e || y < 0 || (size_t)c->primero + (size_t)y > n) goto mal;
        c->nums[i] = (int)x;
        c->pos[i] = c->primero + (int)y;
    }
    c->pos[c->cuantos] = (int)n;
    return 1;
mal:
    liberar_contenedor(c);
    return 0;
}

static Obj *objeto_de(Contenedor *c, int idx, int num, Arena *a) {
    if (idx < 0 || idx >= c->cuantos || c->nums[idx] != num) return NULL;
    // El final exacto no hace falta: el analizador se detiene al acabar el objeto.
    Lex lx = {c->datos + c->pos[idx], c->datos + c->n, a, 0};
    Obj *o = leer_objeto(&lx);
    if (o && o->tipo == T_DIC) o->dic.num = num;
    return o;
}

Obj *doc_objeto_en(Doc *d, int num, Arena *a) {
    int64_t pos;
    int idx;
    int tipo = doc_xref(d, num, &pos, &idx);
    if (tipo == 1) return analizar_en(d, pos, num, a);
    if (tipo != 2) return NULL;
    Contenedor c = {0};
    Obj *o = NULL;
    if (cargar_contenedor(d, (int)pos, &c, a)) {
        o = objeto_de(&c, idx, num, a);
        liberar_contenedor(&c);
    }
    return o;
}

static void cache_poner(Doc *d, int num, Obj *o) {
    if ((d->usados + 1) * 2 > d->cap) {
        int cap = d->cap ? d->cap * 2 : 256;
        int *claves = xcalloc((size_t)cap, sizeof(int));
        Obj **valores = xcalloc((size_t)cap, sizeof(Obj *));
        for (int i = 0; i < d->cap; i++)
            if (d->claves[i]) {
                unsigned h = (unsigned)d->claves[i] * 2654435761u & (unsigned)(cap - 1);
                while (claves[h]) h = (h + 1) & (unsigned)(cap - 1);
                claves[h] = d->claves[i];
                valores[h] = d->valores[i];
            }
        free(d->claves);
        free(d->valores);
        d->claves = claves;
        d->valores = valores;
        d->cap = cap;
    }
    unsigned h = (unsigned)num * 2654435761u & (unsigned)(d->cap - 1);
    while (d->claves[h]) h = (h + 1) & (unsigned)(d->cap - 1);
    d->claves[h] = num;
    d->valores[h] = o;
    d->usados++;
}

Obj *doc_objeto(Doc *d, int num) {
    if (num <= 0 || num >= d->nx) return NULL;
    if (d->cap) {
        unsigned h = (unsigned)num * 2654435761u & (unsigned)(d->cap - 1);
        for (; d->claves[h]; h = (h + 1) & (unsigned)(d->cap - 1))
            if (d->claves[h] == num) return d->valores[h];
    }
    int64_t pos;
    int idx;
    int tipo = doc_xref(d, num, &pos, &idx);
    Obj *o = NULL;
    if (tipo == 1)
        o = analizar_en(d, pos, num, &d->arena);
    else if (tipo == 2) {
        Contenedor *c = NULL, *viejo = d->cont;
        for (int i = 0; i < MAX_CONT; i++) {
            if (d->cont[i].num == (int)pos) c = d->cont + i;
            if (d->cont[i].uso < viejo->uso) viejo = d->cont + i;
        }
        if (!c) {
            liberar_contenedor(viejo);
            d->cargas++;
            if (cargar_contenedor(d, (int)pos, viejo, &d->arena)) c = viejo;
        }
        if (c) {
            c->uso = ++d->reloj_uso;
            o = objeto_de(c, idx, num, &d->arena);
        }
    }
    if (o) cache_poner(d, num, o);
    return o;
}

Obj *resolver(Doc *d, Obj *o) {
    for (int i = 0; o && o->tipo == T_REF && i < 32; i++) o = doc_objeto(d, o->ref.num);
    return o && o->tipo == T_REF ? NULL : o;
}
Obj *dic_get(Doc *d, const Obj *dic, const char *clave) { return resolver(d, dic_crudo(dic, clave)); }
Obj *lista_get(Doc *d, const Obj *l, int i) { return es_lista(l) && i >= 0 && i < l->lista.n ? resolver(d, l->lista.v[i]) : NULL; }
int lista_nums(Doc *d, const Obj *l, double *v, int n) {
    if (!es_lista(l) || l->lista.n != n) return 0;
    for (int i = 0; i < n; i++) {
        Obj *o = resolver(d, l->lista.v[i]);
        if (!es_num(o)) return 0;
        v[i] = num(o, 0);
        if (!isfinite(v[i])) return 0;
    }
    return 1;
}

// --------------------------------------------------------------------------------- streams

static const char *filtro_unico(Doc *d, const Obj *s, Obj **parms) {
    Obj *f = dic_get(d, s, "Filter"), *p = dic_get(d, s, "DecodeParms");
    if (!p) p = dic_get(d, s, "DP");
    if (es_lista(f)) {
        if (f->lista.n != 1) return f->lista.n ? "" : NULL;
        f = lista_get(d, f, 0);
        if (es_lista(p)) p = lista_get(d, p, 0);
    }
    *parms = es_dic(p) ? p : NULL;
    return f && f->tipo == T_NOMBRE ? f->nombre : f ? "" : NULL;
}

int flujo_info(Doc *d, const Obj *s, int64_t *pos, int64_t *len) {
    *pos = *len = 0;
    if (!es_flujo(s)) return FILTRO_OTRO;
    Obj *l = dic_get(d, s, "Length");
    if (!l || l->tipo != T_ENT || l->i < 0 || s->dic.flujo + l->i > d->tam) return FILTRO_OTRO;
    *pos = s->dic.flujo;
    *len = l->i;
    if (dic_crudo(s, "F")) return FILTRO_OTRO;  // datos en un fichero externo
    Obj *parms = NULL;
    const char *f = filtro_unico(d, s, &parms);
    if (!f) return FILTRO_NINGUNO;
    if (strcmp(f, "FlateDecode") && strcmp(f, "Fl")) return FILTRO_OTRO;
    if (parms && num(dic_get(d, parms, "Predictor"), 1) > 1) return FILTRO_OTRO;
    return FILTRO_FLATE;
}

uint8_t *flujo_crudo(Doc *d, const Obj *s, size_t *n, size_t max) {
    if (!es_flujo(s)) return NULL;
    Obj *l = dic_get(d, s, "Length");
    if (!l || l->tipo != T_ENT || l->i < 0 || s->dic.flujo + l->i > d->tam || (uint64_t)l->i > max) return NULL;
    uint8_t *buf = xmalloc((size_t)l->i + INFLAR_RELLENO);
    if (!leer_en(d, s->dic.flujo, buf, (size_t)l->i)) {
        free(buf);
        return NULL;
    }
    memset(buf + l->i, 0, INFLAR_RELLENO);
    *n = (size_t)l->i;
    return buf;
}

static int paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

// Deshace un predictor (7.4.4.4) en el propio búfer. Devuelve la nueva longitud, o 0 si no lo admite.
static size_t despredecir(Doc *d, Obj *parms, uint8_t *buf, size_t n) {
    int pred = (int)num(dic_get(d, parms, "Predictor"), 1);
    if (pred <= 1) return n;
    int colores = (int)num(dic_get(d, parms, "Colors"), 1), bpc = (int)num(dic_get(d, parms, "BitsPerComponent"), 8);
    int columnas = (int)num(dic_get(d, parms, "Columns"), 1);
    if (colores < 1 || colores > 32 || columnas < 1 || (bpc != 8 && bpc != 16 && bpc != 1 && bpc != 2 && bpc != 4)) return 0;
    size_t fila = ((size_t)colores * (size_t)bpc * (size_t)columnas + 7) / 8, bpp = MAX((size_t)1, (size_t)colores * (size_t)bpc / 8);
    if (pred == 2) {
        if (bpc != 8) return 0;
        for (size_t y = 0; y + fila <= n; y += fila)
            for (size_t x = bpp; x < fila; x++) buf[y + x] = (uint8_t)(buf[y + x] + buf[y + x - bpp]);
        return n;
    }
    if (pred < 10) return 0;
    size_t filas = n / (fila + 1);
    uint8_t *prev = NULL;
    for (size_t y = 0; y < filas; y++) {
        const uint8_t *src = buf + y * (fila + 1);
        uint8_t *dst = buf + y * fila;
        int tipo = src[0];
        src++;
        for (size_t x = 0; x < fila; x++) {
            int a = x >= bpp ? dst[x - bpp] : 0, b = prev ? prev[x] : 0, c = x >= bpp && prev ? prev[x - bpp] : 0;
            int v = src[x];
            switch (tipo) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: v += paeth(a, b, c); break;
            default: break;
            }
            dst[x] = (uint8_t)v;
        }
        prev = dst;
    }
    return filas * fila;
}

static uint8_t *ascii_hex(const uint8_t *s, size_t n, size_t *len) {
    uint8_t *o = xmalloc(n / 2 + 2 + INFLAR_RELLENO), *q = o;
    int alto = -1;
    for (size_t i = 0; i < n && s[i] != '>'; i++) {
        int c = s[i], h = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (h < 0) continue;
        if (alto < 0)
            alto = h;
        else {
            *q++ = (uint8_t)(alto * 16 + h);
            alto = -1;
        }
    }
    if (alto >= 0) *q++ = (uint8_t)(alto * 16);
    *len = (size_t)(q - o);
    return o;
}

static uint8_t *ascii85(const uint8_t *s, size_t n, size_t *len) {
    uint8_t *o = xmalloc(n + 8 + INFLAR_RELLENO), *q = o;
    uint32_t v = 0;
    int k = 0;
    for (size_t i = 0; i < n; i++) {
        int c = s[i];
        if (c == '~') break;
        if (es_blanco(c)) continue;
        if (c == 'z' && k == 0) {
            memset(q, 0, 4);
            q += 4;
            continue;
        }
        if (c < '!' || c > 'u') {
            free(o);
            return NULL;
        }
        v = v * 85 + (uint32_t)(c - '!');
        if (++k == 5) {
            *q++ = (uint8_t)(v >> 24);
            *q++ = (uint8_t)(v >> 16);
            *q++ = (uint8_t)(v >> 8);
            *q++ = (uint8_t)v;
            v = 0;
            k = 0;
        }
    }
    if (k > 1) {
        for (int j = k; j < 5; j++) v = v * 85 + 84;
        for (int j = 0; j < k - 1; j++) *q++ = (uint8_t)(v >> (24 - 8 * j));
    }
    *len = (size_t)(q - o);
    return o;
}

uint8_t *flujo_datos(Doc *d, const Obj *s, size_t *n, size_t max) {
    size_t len;
    uint8_t *buf = flujo_crudo(d, s, &len, max);
    if (!buf) return NULL;
    Obj *f = dic_get(d, s, "Filter"), *p = dic_get(d, s, "DecodeParms");
    if (!p) p = dic_get(d, s, "DP");
    int nf = !f ? 0 : es_lista(f) ? f->lista.n : 1;
    if (dic_crudo(s, "F")) nf = -1;
    for (int i = 0; i < nf && buf; i++) {
        Obj *fi = es_lista(f) ? lista_get(d, f, i) : f;
        Obj *pi = es_lista(p) ? lista_get(d, p, i) : i == 0 ? p : NULL;
        const char *nombre = fi && fi->tipo == T_NOMBRE ? fi->nombre : "";
        uint8_t *sal = NULL;
        size_t m = 0;
        if (!strcmp(nombre, "FlateDecode") || !strcmp(nombre, "Fl")) {
            sal = inflar_malloc(buf, len, 1, max, &m);
            if (!sal) sal = inflar_malloc(buf, len, 0, max, &m);  // sin cabecera zlib: Deflate crudo
            if (sal && es_dic(pi)) {
                m = despredecir(d, pi, sal, m);
                if (!m) {
                    free(sal);
                    sal = NULL;
                }
            }
        } else if (!strcmp(nombre, "ASCIIHexDecode") || !strcmp(nombre, "AHx"))
            sal = ascii_hex(buf, len, &m);
        else if (!strcmp(nombre, "ASCII85Decode") || !strcmp(nombre, "A85"))
            sal = ascii85(buf, len, &m);
        free(buf);
        buf = sal;
        len = m;
    }
    if (nf < 0) {
        free(buf);
        buf = NULL;
    }
    if (!buf) return NULL;
    buf = xrealloc(buf, len + INFLAR_RELLENO);
    memset(buf + len, 0, INFLAR_RELLENO);
    *n = len;
    return buf;
}

// --------------------------------------------------------------------------------- xref

static void xref_crecer(Doc *d, int n) {
    if (n <= d->nx) return;
    d->xref = xrealloc(d->xref, sizeof(uint64_t) * (size_t)n);
    memset(d->xref + d->nx, 0, sizeof(uint64_t) * (size_t)(n - d->nx));
    d->nx = n;
}
static inline void xref_poner(Doc *d, int64_t num, uint64_t e) {
    // Manda la sección más reciente, que se lee primero.
    if (num >= 0 && num < d->nx && !d->xref[num]) d->xref[num] = e;
}

// Una entrada de una sección en stream: tres campos en big-endian, de w0, w1 y w2 bytes.
typedef struct {
    Doc *d;
    int w0, w1, w2, ancho;
    int64_t ini, cuantos;  // primer número de objeto y cuántos hay
    // Lectura en cadena: principio de la entrada que quedó partida entre dos partes.
    uint8_t resto[32];
    size_t nresto;
} SeccionXref;

static inline void entrada_xref(const SeccionXref *x, const uint8_t *c, int64_t k) {
    uint64_t f[3] = {1, 0, 0};
    if (x->w0) {
        f[0] = 0;
        for (int j = 0; j < x->w0; j++) f[0] = f[0] << 8 | *c++;
    }
    for (int j = 0; j < x->w1; j++) f[1] = f[1] << 8 | *c++;
    for (int j = 0; j < x->w2; j++) f[2] = f[2] << 8 | *c++;
    uint64_t ent = X_LIBRE;
    if (f[0] == 1)
        ent = f[1] << 2 | X_FICHERO;
    else if (f[0] == 2 && f[2] < (1u << 24) && f[1] < ((uint64_t)1 << 38))
        ent = (f[1] << 24 | f[2]) << 2 | X_CONTENEDOR;
    xref_poner(x->d, x->ini + k, ent);
}

// En paralelo: las entradas que caen enteras dentro de la parte. Cada una es de un objeto distinto.
static void mapa_xref(void *ctx, const Parte *p) {
    const SeccionXref *x = ctx;
    uint64_t a = (uint64_t)x->ancho, primera = (p->pos + a - 1) / a;
    uint64_t salto = primera * a - p->pos;
    if (salto > p->n) return;
    uint64_t enteras = (p->n - salto) / a;
    const uint8_t *q = p->datos + salto;
    for (uint64_t i = 0; i < enteras && (int64_t)(primera + i) < x->cuantos; i++, q += a) entrada_xref(x, q, (int64_t)(primera + i));
}

// En orden: la entrada partida entre el final de una parte y el principio de la siguiente.
static int orden_xref(void *ctx, const Parte *p) {
    SeccionXref *x = ctx;
    uint64_t a = (uint64_t)x->ancho, salto = (a - p->pos % a) % a;
    if (salto > p->n) {
        // La parte entera cae dentro de una sola entrada.
        memcpy(x->resto + x->nresto, p->datos, p->n);
        x->nresto += p->n;
        return 0;
    }
    if (x->nresto) {
        memcpy(x->resto + x->nresto, p->datos, salto);
        int64_t k = (int64_t)(p->pos / a);
        if (x->nresto + salto == a && k < x->cuantos) entrada_xref(x, x->resto, k);
    }
    x->nresto = (size_t)((p->n - salto) % a);
    memcpy(x->resto, p->datos + p->n - x->nresto, x->nresto);
    return 0;
}

// Sección en stream (7.5.8). Devuelve su diccionario, que hace de trailer.
static Obj *xref_stream(Doc *d, int64_t pos) {
    for (size_t tam = 4096;; tam *= 16) {
        size_t n = (size_t)MIN((int64_t)tam, d->tam - pos);
        uint8_t *buf = xmalloc(n + 1);
        if (!leer_en(d, pos, buf, n)) {
            free(buf);
            return NULL;
        }
        buf[n] = 0;
        const uint8_t *p = buf, *fin = buf + n;
        double v;
        int e;
        while (p < fin && es_blanco(*p)) p++;
        int num = leer_numero(&p, fin, &v, &e) && e ? (int)v : -1;
        free(buf);
        if (num < 0) return NULL;
        Obj *o = analizar_en(d, pos, num, &d->arena);
        if (!o) {
            if (n >= (size_t)(d->tam - pos) || tam > ((size_t)1 << 24)) return NULL;
            continue;
        }
        if (!es_flujo(o) || !es_nombre(dic_crudo(o, "Type"), "XRef")) return NULL;
        double w[3];
        Obj *ow = dic_crudo(o, "W"), *oi = dic_crudo(o, "Index"), *os = dic_crudo(o, "Size");
        if (!es_lista(ow) || ow->lista.n != 3 || !os || os->tipo != T_ENT || os->i < 1 || os->i > 200000000) return NULL;
        for (int i = 0; i < 3; i++) {
            Obj *x = ow->lista.v[i];
            if (x->tipo != T_ENT || x->i < 0 || x->i > 8) return NULL;
            w[i] = (double)x->i;
        }
        int w0 = (int)w[0], w1 = (int)w[1], w2 = (int)w[2], ancho = w0 + w1 + w2;
        if (!ancho) return NULL;
        // /Length y /DecodeParms de una xref no pueden ser referencias: aún no hay tabla con la que resolverlas.
        xref_crecer(d, (int)os->i);
        SeccionXref x = {.d = d, .w0 = w0, .w1 = w1, .w2 = w2, .ancho = ancho, .cuantos = os->i};
        int secciones = es_lista(oi) ? oi->lista.n / 2 : 1;
        int64_t pos_datos, len_datos;
        if (secciones == 1 && (!es_lista(oi) || (oi->lista.v[0]->tipo == T_ENT && oi->lista.v[1]->tipo == T_ENT)) &&
            flujo_info(d, o, &pos_datos, &len_datos) == FILTRO_FLATE && len_datos >= (1 << 20)) {
            // Una tabla grande con una sola sección: se descomprime y se lee en paralelo, por partes.
            if (es_lista(oi)) {
                x.ini = oi->lista.v[0]->i;
                x.cuantos = oi->lista.v[1]->i;
            }
            FlujoCfg cfg = {.fd = d->fd, .pos = pos_datos, .len = len_datos, .flate = 1, .mapa = mapa_xref, .orden = orden_xref, .ctx = &x};
            int mal = flujo_tuberia(&cfg);
            traza("tabla xref: stream de %lld bytes leído por partes, en paralelo", (long long)len_datos);
            return mal ? NULL : o;
        }
        size_t len;
        uint8_t *datos = flujo_datos(d, o, &len, (size_t)1 << 31);
        if (!datos) return NULL;
        const uint8_t *q = datos, *qfin = datos + len;
        for (int s = 0; s < secciones; s++) {
            if (es_lista(oi)) {
                Obj *a = oi->lista.v[2 * s], *b = oi->lista.v[2 * s + 1];
                if (a->tipo != T_ENT || b->tipo != T_ENT) break;
                x.ini = a->i;
                x.cuantos = b->i;
            }
            for (int64_t k = 0; k < x.cuantos && q + ancho <= qfin; k++, q += ancho) entrada_xref(&x, q, k);
        }
        free(datos);
        return o;
    }
}

// Sección clásica (7.5.4) y su trailer.
static Obj *xref_tabla(Doc *d, int64_t pos) {
    size_t cap = (size_t)MIN((int64_t)1 << 16, d->tam - pos), n = cap;
    uint8_t *buf = xmalloc(cap + 1);
    if (!leer_en(d, pos, buf, n)) {
        free(buf);
        return NULL;
    }
    size_t i = 4;  // tras "xref"
    Obj *trailer = NULL;
    for (;;) {
        // Asegurar sitio para una cabecera de subsección o la palabra trailer.
        if (n - i < 64 && pos + (int64_t)n < d->tam) {
            size_t resto = n - i;
            memmove(buf, buf + i, resto);
            pos += (int64_t)i;
            i = 0;
            n = resto + (size_t)MIN((int64_t)(cap - resto), d->tam - pos - (int64_t)resto);
            if (!leer_en(d, pos + (int64_t)resto, buf + resto, n - resto)) break;
        }
        while (i < n && es_blanco(buf[i])) i++;
        if (n - i >= 7 && !memcmp(buf + i, "trailer", 7)) {
            // El diccionario puede ser más largo que lo que queda en el búfer.
            int64_t tpos = pos + (int64_t)i + 7;
            for (size_t tam = 4096; !trailer && tam <= ((size_t)1 << 24); tam *= 8) {
                size_t m = (size_t)MIN((int64_t)tam, d->tam - tpos);
                uint8_t *t = xmalloc(m + 1);
                if (leer_en(d, tpos, t, m)) {
                    Lex lx = {t, t + m, &d->arena, 0};
                    trailer = leer_objeto(&lx);
                }
                free(t);
                if (m >= (size_t)(d->tam - tpos)) break;
            }
            break;
        }
        const uint8_t *p = buf + i, *fin = buf + n;
        double a, b;
        int e1, e2;
        if (!leer_numero(&p, fin, &a, &e1) || !e1) break;
        while (p < fin && es_blanco(*p)) p++;
        if (!leer_numero(&p, fin, &b, &e2) || !e2 || a < 0 || b < 0 || a + b > 200000000) break;
        i = (size_t)(p - buf);
        int64_t ini = (int64_t)a, cuantos = (int64_t)b;
        xref_crecer(d, (int)(ini + cuantos));
        for (int64_t k = 0; k < cuantos; k++) {
            if (n - i < 32 && pos + (int64_t)n < d->tam) {
                size_t resto = n - i;
                memmove(buf, buf + i, resto);
                pos += (int64_t)i;
                i = 0;
                n = resto + (size_t)MIN((int64_t)(cap - resto), d->tam - pos - (int64_t)resto);
                if (!leer_en(d, pos + (int64_t)resto, buf + resto, n - resto)) goto fin;
            }
            p = buf + i;
            fin = buf + n;
            while (p < fin && es_blanco(*p)) p++;
            double off, gen;
            if (!leer_numero(&p, fin, &off, &e1)) goto fin;
            while (p < fin && es_blanco(*p)) p++;
            if (!leer_numero(&p, fin, &gen, &e2)) goto fin;
            while (p < fin && es_blanco(*p)) p++;
            if (p >= fin) goto fin;
            int tipo = *p++;
            if (tipo == 'n') {
                if (!e1 || off < 0 || off >= (double)(INT64_MAX >> 2) || !isfinite(off)) goto fin;
                xref_poner(d, ini + k, ((uint64_t)(int64_t)off << 2) | X_FICHERO);
            } else if (tipo == 'f')
                xref_poner(d, ini + k, X_LIBRE);
            else
                goto fin;
            i = (size_t)(p - buf);
        }
    }
fin:
    free(buf);
    return trailer;
}

static int cargar_xref(Doc *d, int64_t pos) {
    for (int vueltas = 0; vueltas < 4096; vueltas++) {
        if (pos <= 0 || pos >= d->tam) return 0;
        uint8_t cab[16] = {0};
        if (!leer_en(d, pos, cab, (size_t)MIN((int64_t)8, d->tam - pos))) return 0;
        size_t k = 0;
        while (k < 4 && es_blanco(cab[k])) k++;
        Obj *t;
        if (!memcmp(cab + k, "xref", 4)) {
            t = xref_tabla(d, pos + (int64_t)k);
            if (!es_dic(t)) return 0;
            // Fichero híbrido: la sección en stream complementa a la clásica.
            Obj *h = dic_crudo(t, "XRefStm");
            if (h && h->tipo == T_ENT && !xref_stream(d, h->i)) return 0;
        } else {
            t = xref_stream(d, pos);
            if (!t) return 0;
        }
        if (!d->trailer) d->trailer = t;
        Obj *tam = dic_crudo(t, "Size");
        if (tam && tam->tipo == T_ENT && tam->i > 0 && tam->i <= 200000000) xref_crecer(d, (int)tam->i);
        Obj *prev = dic_crudo(t, "Prev");
        if (!prev) return 1;
        if (prev->tipo != T_ENT) return 0;
        pos = prev->i;
    }
    return 0;
}

Doc *doc_abrir(const char *ruta, char *error, size_t tam_error) {
    Doc *d = xcalloc(1, sizeof *d);
    const char *motivo = "no se puede abrir el fichero";
    d->fd = open(ruta, O_RDONLY);
    struct stat st;
    if (d->fd < 0 || fstat(d->fd, &st) || st.st_size < 32) goto mal;
    d->tam = st.st_size;
    // startxref está al final del fichero.
    uint8_t cola[2048 + 1];
    size_t n = (size_t)MIN((int64_t)2048, d->tam);
    if (!leer_en(d, d->tam - (int64_t)n, cola, n)) goto mal;
    cola[n] = 0;
    motivo = "no hay startxref";
    int64_t pos = -1;
    for (size_t i = n; i-- > 0;)
        if (n - i >= 9 && !memcmp(cola + i, "startxref", 9)) {
            const uint8_t *p = cola + i + 9;
            while (p < cola + n && es_blanco(*p)) p++;
            double v;
            int e;
            if (leer_numero(&p, cola + n, &v, &e) && e) pos = (int64_t)v;
            break;
        }
    if (pos < 0) goto mal;
    motivo = "tabla xref ilegible";
    if (!cargar_xref(d, pos) || !d->trailer) goto mal;
    motivo = "documento cifrado";
    if (dic_crudo(d->trailer, "Encrypt")) goto mal;
    motivo = "sin catálogo";
    if (!es_dic(dic_get(d, d->trailer, "Root"))) goto mal;
    return d;
mal:
    if (error) snprintf(error, tam_error, "%s", motivo);
    doc_cerrar(d);
    return NULL;
}

void doc_cerrar(Doc *d) {
    if (!d) return;
    if (d->indice && d->liberar_indice) d->liberar_indice(d->indice);
    for (int i = 0; i < MAX_CONT; i++) liberar_contenedor(d->cont + i);
    if (d->fd >= 0) close(d->fd);
    free(d->xref);
    free(d->claves);
    free(d->valores);
    arena_liberar(&d->arena);
    free(d);
}
