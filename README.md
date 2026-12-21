# Quijote

Motor de renderizado de PDF en C11 sobre MuPDF 1.28.7, diseñado para [pdf-arena](https://github.com/devruso-php-caca/pdf-arena).

Quijote elige cómo dibujar cada página a partir de sus operadores y recursos, sin consultar el nombre del archivo. Lo que a un rasterizador corriente le cuesta minutos (geometría más fina que un píxel, patrones anidados, funciones PostScript larguísimas, imágenes gigantes, mallas enormes, recortes circulares masivos, millones de trazos de longitud cero y árboles de páginas degenerados) lo calcula un conjunto de motores propios en paralelo; todo lo demás —incluidas capas opcionales (OCG), anotaciones y fuentes complejas— lo dibuja MuPDF.

## Arquitectura

Cada página sigue la primera ruta que pueda con ella:

1. **Ruta vectorial (`src/motor.c`)**: intérprete propio de contenido con estado gráfico completo para caminos masivos, agujas finas (incluidos contornos unidos por puentes de ida y vuelta y curvas Bézier colineales), guiones subpíxel, texto diminuto, patrones de mosaico sobre caminos con agujeros, sombreados, imágenes grandes, Form XObjects compartidos con caché entre páginas, recortes rectangulares y no rectangulares en máscara 4×4 con congelación de anillos, y trazos de longitud cero con remate redondo en paralelo.
2. **Puente (`src/puente.c`, `src/compone.c`)**: MuPDF interpreta la página sobre una copia mínima del documento en la que los recursos pesados se sustituyen por texturas calculadas por Quijote. Los formularios de grupos aislados en cascada (`q`, `Q`, `cm`, `gs`, `Do`) se componen en paralelo con los 16 modos de mezcla, opacidades y máscaras suaves analíticas.
3. **MuPDF sobre el fichero original**, para documentos con capas opcionales (`/OCProperties`) o construcciones que el analizador propio no cubre.

| Módulo | Qué resuelve |
|---|---|
| `src/inflar.c`, `src/inflar_nucleo.h` | Deflate paralelo con tabla Huffman combinada, cauce ordenado y comprobación de Adler-32 |
| `src/imagen.c` | Imágenes de más de 16 Mpx: promediado por cajas al vuelo en los mismos hilos de descompresión (con soporte de `/Decode` identidad) |
| `src/sombra.c`, `src/funcion.c`, `src/funcion_jit.h` | Sombreados tipo 1 con compilador de funciones tipo 4: reenrollado multibucle con detección exacta de ciclos de Brent, bucles parametrizados con JIT ARM64 NEON de 32 carriles (`SQDMULH`) autocomprobado contra el intérprete, mallas tipo 4 y 5 en streaming y máscaras axiales/radiales |
| `src/patron.c` | Patrones de mosaico anidados en doble precisión con consultas exactas de rectángulos en L1 y muestreo separable 4×4 |
| `src/motor.c`, `src/raster.c` | Caminos masivos, cancelación O(N) de puentes de ida y vuelta, agujas en paralelo en doble precisión, recortes 4×4 con congelación de anillos, discos paralelos para trazos de longitud cero, caché de Form XObjects entre páginas, guiones subpíxel y texto diminuto |
| `src/puente.c`, `src/compone.c` | Caché y compositor paralelo para cascadas de formularios de transparencia aislados |
| `src/fichero.c`, `src/objetos.c`, `src/arbol.c` | Analizador de PDF endurecido (0 UB bajo ASan/UBSan) con lectura paralela de `xref` stream e índice compacto del árbol de páginas |
| `include/quijote_api.h`, `src/api.c` | API pública en C11 (`quijote::quijote`) |

## Compilación

Requiere CMake 3.22+, un compilador C11, zlib y las bibliotecas estáticas compiladas de MuPDF 1.28.7 (`libmupdf.a` y `libmupdf-third.a`):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DQUIJOTE_MUPDF_DIR=/ruta/a/mupdf-1.28.7-source
cmake --build build --parallel
```

Opciones de CMake:
- `-DQUIJOTE_BUILD_CLI=ON|OFF` (por defecto `ON`): compila `quijote-cli`.
- `-DQUIJOTE_SIN_NEON=ON`: desactiva NEON y JIT (compilación en C escalar puro).
- `-DQUIJOTE_SIN_JIT=ON`: desactiva el JIT ARM64 manteniendo NEON.

Variables de entorno en ejecución:
- `QUIJOTE_TRAZA=1`: imprime por `stderr` la ruta elegida y tiempos por fase.
- `QUIJOTE_SIN_JIT=1`: evalúa las funciones tipo 4 en el intérprete en lugar del código nativo ARM64.
- `QUIJOTE_SOBRE` (`1.5`) y `QUIJOTE_TEXMIN` (`64`): escala y tamaño mínimo de las texturas en cascada.
- `QUIJOTE_TROZO`: tamaño de lote de lectura de contenido (para pruebas).

## Licencias

El código de Quijote se distribuye bajo la licencia **MIT** (ver `LICENSE`). Al compilar enlaza con **MuPDF 1.28.7** (AGPL-3.0-o-posterior o licencia comercial de Artifex) y **zlib** (licencia zlib); en macOS usa Grand Central Dispatch del sistema. No se incluyen binarios ni bibliotecas de terceros en este repositorio.
