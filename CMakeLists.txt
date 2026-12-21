cmake_minimum_required(VERSION 3.22)
project(quijote VERSION 3.0.0 LANGUAGES C)

option(QUIJOTE_BUILD_CLI "Compilar el binario independiente quijote-cli" ON)
option(QUIJOTE_SIN_NEON "Desactivar NEON (y JIT) para compilar en C escalar puro" OFF)
option(QUIJOTE_SIN_JIT "Desactivar el compilador JIT ARM64 para funciones tipo 4" OFF)

set(QUIJOTE_MUPDF_DIR "" CACHE PATH "Directorio raíz del código fuente compilado de MuPDF 1.28.7")
set(QUIJOTE_MUPDF_INCLUDE_DIR "" CACHE PATH "Directorio de cabeceras de MuPDF (mupdf/fitz.h)")
set(QUIJOTE_MUPDF_LIB "" CACHE FILEPATH "Ruta a libmupdf.a")
set(QUIJOTE_MUPDF_THIRD_LIB "" CACHE FILEPATH "Ruta a libmupdf-third.a")

if(QUIJOTE_MUPDF_DIR)
  if(NOT QUIJOTE_MUPDF_INCLUDE_DIR)
    set(QUIJOTE_MUPDF_INCLUDE_DIR "${QUIJOTE_MUPDF_DIR}/include")
  endif()
  if(NOT QUIJOTE_MUPDF_LIB)
    set(QUIJOTE_MUPDF_LIB "${QUIJOTE_MUPDF_DIR}/build/release/libmupdf.a")
  endif()
  if(NOT QUIJOTE_MUPDF_THIRD_LIB)
    set(QUIJOTE_MUPDF_THIRD_LIB "${QUIJOTE_MUPDF_DIR}/build/release/libmupdf-third.a")
  endif()
endif()

if(NOT QUIJOTE_MUPDF_INCLUDE_DIR OR NOT EXISTS "${QUIJOTE_MUPDF_INCLUDE_DIR}/mupdf/fitz.h")
  message(FATAL_ERROR "No se encontró mupdf/fitz.h. Pasa -DQUIJOTE_MUPDF_DIR=/ruta/a/mupdf-1.28.7-source")
endif()
if(NOT QUIJOTE_MUPDF_LIB OR NOT EXISTS "${QUIJOTE_MUPDF_LIB}")
  message(FATAL_ERROR "No se encontró libmupdf.a en '${QUIJOTE_MUPDF_LIB}'. Compila MuPDF con build=release libs")
endif()
if(NOT QUIJOTE_MUPDF_THIRD_LIB OR NOT EXISTS "${QUIJOTE_MUPDF_THIRD_LIB}")
  message(FATAL_ERROR "No se encontró libmupdf-third.a en '${QUIJOTE_MUPDF_THIRD_LIB}'")
endif()

add_library(quijote STATIC
  src/api.c
  src/arbol.c
  src/compone.c
  src/contenido.c
  src/fichero.c
  src/funcion.c
  src/imagen.c
  src/inflar.c
  src/motor.c
  src/objetos.c
  src/patron.c
  src/puente.c
  src/raster.c
  src/sombra.c
  src/util.c
)
add_library(quijote::quijote ALIAS quijote)

set_target_properties(quijote PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
)

target_include_directories(quijote
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${QUIJOTE_MUPDF_INCLUDE_DIR}
)

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(quijote PRIVATE -Wall -Wextra)
endif()
if(QUIJOTE_SIN_NEON)
  target_compile_definitions(quijote PRIVATE SIN_NEON)
endif()
if(QUIJOTE_SIN_JIT)
  target_compile_definitions(quijote PRIVATE SIN_JIT)
endif()

find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)
target_link_libraries(quijote PUBLIC
  "${QUIJOTE_MUPDF_LIB}"
  ZLIB::ZLIB
  "${QUIJOTE_MUPDF_THIRD_LIB}"
  Threads::Threads
)
if(NOT WIN32)
  target_link_libraries(quijote PUBLIC m)
endif()

if(QUIJOTE_BUILD_CLI)
  add_executable(quijote-cli cli/main.c)
  set_target_properties(quijote-cli PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
  )
  target_link_libraries(quijote-cli PRIVATE quijote::quijote)
endif()
