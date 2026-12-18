// Bucle de decodificación Deflate. inflar.c lo incluye dos veces: con SIM = uint8_t (ventana conocida) y con
// SIM = uint16_t (ventana desconocida: los 32768 símbolos anteriores a la salida son marcadores).
//
// Decodifica hasta que ocurre una de estas cosas, siempre en una frontera de símbolo, de modo que se puede
// volver a llamar para continuar:
//   R_FIN      terminó el último bloque del flujo
//   R_LLENO    `out` pasó de `lim` (el búfer real debe tener INFLAR_COLA símbolos más)
//   R_BLOQUE   empieza un bloque en una posición de bit >= meta
//   R_ENTRADA  la entrada cargada es parcial y no alcanza para seguir
//   R_ERROR    datos inválidos
// `base` apunta al primer símbolo válido del historial: una distancia mayor que (out - base) es un error.
//
// El camino corto consulta una sola tabla (`par`, ver inflar.c) cuya entrada trae resuelto todo lo que cabe en
// TB_LIT bits: una copia entera (longitud y código de distancia), o uno o dos literales. Las dos clases se
// tratan igual, sin salto entre ellas. La entrada siguiente
// se consulta antes de copiar, con los bits que ya hay cargados, para que la cadena de dependencias de un
// símbolo al siguiente sea solo «desplazar, enmascarar, leer la tabla»; recargar bits va en paralelo.
// Símbolos por copia de un golpe: 16 bytes en el núcleo de bytes y 32 en el de 16 bits.
static int NUCLEO(Inflador *z, SIM **pout, SIM *lim, const SIM *base, uint64_t meta) {
    SIM *out = *pout;
    const uint8_t *in = z->in;
    uint64_t bb = z->bb;
    int bc = z->bc;
    int r = R_ERROR;
    const uint32_t *lit = z->lit, *dis = z->dis;
    const uint64_t *par = z->par;
    const uint8_t *const lim_in = z->lim_in;
    enum { ANCHO = 32 / sizeof(SIM) / (sizeof(SIM) == 1 ? 2 : 1) };  // símbolos por copia: 16

    for (;;) {
        if (z->fase == F_CABECERA) {
            if (z->final) {
                r = R_FIN;
                break;
            }
            uint64_t pos = (uint64_t)(z->pos0 + (in - z->buf)) * 8 - (uint64_t)bc;
            if (!z->saltar && pos >= meta) {
                z->saltar = 1;
                r = R_BLOQUE;
                break;
            }
            if (in > lim_in) {
                r = z->parcial ? R_ENTRADA : R_ERROR;
                break;
            }
            z->saltar = 0;
            z->in = in;
            z->bb = bb;
            z->bc = bc;
            if (!leer_cabecera(z)) break;
            in = z->in;
            bb = z->bb;
            bc = z->bc;
            continue;
        }
        if (z->fase == F_ALMACENADO) {
            if (out >= lim) {
                r = R_LLENO;
                break;
            }
            size_t n = z->resto;
            size_t hueco = (size_t)(lim - out) + 64, hay = in < z->fin ? (size_t)(z->fin - in) : 0;
            if (n > hueco) n = hueco;
            if (n > hay) n = hay;
            if (n == 0 && z->resto) {
                r = z->parcial ? R_ENTRADA : R_ERROR;
                break;
            }
            if (sizeof(SIM) == 1)
                memcpy(out, in, n);
            else
                for (size_t i = 0; i < n; i++) out[i] = in[i];
            out += n;
            in += n;
            z->resto -= (uint32_t)n;
            if (!z->resto) z->fase = F_CABECERA;
            continue;
        }
        // Bloque Huffman. `e` es la entrada de `par` para los bits actuales: se lee con lo que hay cargado
        // (al menos TB_LIT bits) y recargar después no cambia los bits bajos.
        RECARGA();
        uint64_t e = par[bb & MASCARA_LIT];
        for (;;) {
            if (RARO(out >= lim)) {
                r = R_LLENO;
                goto fin;
            }
            if (RARO(in > lim_in)) {
                r = z->parcial ? R_ENTRADA : R_ERROR;
                goto fin;
            }
            RECARGA();
            unsigned largo;
            size_t dist;
            if (PROBABLE(e & (P_PAR | P_LIT))) {
                // Copia entera o literales, sin distinguirlos con un salto (se alternan sin orden ninguno): los
                // literales son una «copia» de distancia cero cuyos primeros símbolos se cambian por los suyos.
                uint32_t previo = (uint32_t)bb;
                unsigned n = (uint8_t)e;
                uint64_t lits = e >> 48;
                int es_lit = (e & P_LIT) != 0;
                bb >>= n;
                bc -= (int)n;
                largo = (unsigned)(e >> 16) & 0x1FF;
                dist = (size_t)((e >> 32) & 0x7FFF) + ((previo & ((1u << n) - 1)) >> ((e >> 25) & 31));
                e = par[bb & MASCARA_LIT];
                if (RARO(dist > (size_t)(out - base))) goto fin;
                // Primeros ANCHO símbolos, leídos antes de escribir nada.
                uint64_t w_[ANCHO * sizeof(SIM) / 8];
                memcpy(w_, out - dist, sizeof w_);
                w_[0] = es_lit ? LITERALES(lits) : w_[0];
                memcpy(out, w_, sizeof w_);
                // Con eso basta si la copia no pasa de ANCHO símbolos ni se pisa a sí misma.
                size_t tope = es_lit ? ANCHO : (dist < ANCHO ? dist : ANCHO);
                if (PROBABLE(largo <= tope)) {
                    out += largo;
                    continue;
                }
            } else {
                // Camino general, con las tablas de dos niveles: subtablas, fin de bloque, longitudes cuyos bits
                // extra no caben en el índice y distancias largas. Tras recargar hay 56 bits: bastan para la
                // longitud (hasta 20) y la distancia (hasta 28) sin recargar entre medias.
                uint32_t el = lit[bb & MASCARA_LIT];
                if (el & E_EXC) {
                    if (el & E_SUB) {
                        bb >>= TB_LIT;
                        bc -= TB_LIT;
                        el = lit[(el >> 16) + (bb & ((1u << ((el >> 8) & 15)) - 1))];
                    }
                    if (el & E_EXC) {
                        if (!(el & E_FIN)) goto fin;  // código sin asignar
                        bb >>= (uint8_t)el;
                        bc -= (uint8_t)el;
                        z->fase = F_CABECERA;
                        break;
                    }
                }
                if (el & E_LIT) {
                    *out++ = (SIM)((el >> 16) & 0xFF);
                    bb >>= (uint8_t)el;
                    bc -= (uint8_t)el;
                    e = par[bb & MASCARA_LIT];
                    continue;
                }
                uint64_t previo = bb;
                unsigned total = (uint8_t)el;
                bb >>= total;
                bc -= (int)total;
                largo = (el >> 16) + (((uint32_t)previo & ((1u << total) - 1)) >> ((el >> 8) & 15));
                uint32_t d = dis[bb & MASCARA_DIS];
                if (RARO(d & E_EXC)) {
                    if (!(d & E_SUB)) goto fin;
                    bb >>= TB_DIS;
                    bc -= TB_DIS;
                    d = dis[(d >> 16) + (bb & ((1u << ((d >> 8) & 15)) - 1))];
                    if (d & E_EXC) goto fin;
                }
                previo = bb;
                total = (uint8_t)d;
                bb >>= total;
                bc -= (int)total;
                dist = (d >> 16) + (((uint32_t)previo & ((1u << total) - 1)) >> ((d >> 8) & 15));
                RECARGA();
                e = par[bb & MASCARA_LIT];
                if (RARO(dist > (size_t)(out - base))) goto fin;
            }
            const SIM *src = out - dist;
            SIM *dst = out;
            out += largo;
            if (PROBABLE(dist >= largo)) {
                // Origen y destino no se pisan en lo que importa: de ANCHO en ANCHO símbolos, que pueden
                // pasarse del final (dentro de INFLAR_COLA). Lo normal es una sola vuelta.
                do {
                    COPIA_ANCHA(dst, src);
                    dst += ANCHO;
                    src += ANCHO;
                } while (RARO(dst < out));
            } else if (dist >= 16 / sizeof(SIM)) {
                do {
                    memcpy(dst, src, 16);
                    dst += 16 / sizeof(SIM);
                    src += 16 / sizeof(SIM);
                } while (dst < out);
            } else {
                COPIA_CORTA(dst, src, dist * sizeof(SIM), out);
            }
        }
    }
fin:
    z->in = in;
    z->bb = bb;
    z->bc = bc;
    *pout = out;
    return r;
}
