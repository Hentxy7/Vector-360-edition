# Vector360 oficial 1.1 — runtime s3e minimo + codigo traduzido completo linkado.
# Build pelo Makefile desta pasta (ele aponta pro xsdk e pra toolchain).
# Os objetos vem pre-compilados de ../build/recomp (recomp.py + gcc
# PowerPC -O3, ver build/recomp/README-360.md); recompilar o C gerado aqui
# levaria minutos a cada iteracao do runtime.
cmake_minimum_required(VERSION 3.25)
project(vector360 C)

add_executable(default main.c lzma_alone.c s3e_loader360.c recomp_support.c s3e360.c gl360.c sound360.c)
xsdk_add_shaders(default gl360.vert gl360.frag)
set_target_properties(default PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
target_compile_options(default PRIVATE -Wall -Wextra -O3 -ffp-contract=off -DSOUND360_ENABLE=1 -DSOUND360_XSDK=1)
target_include_directories(default PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../build/recomp)
file(GLOB RECOMP_OBJECTS ${CMAKE_CURRENT_SOURCE_DIR}/../build/recomp-o3/full*.o)
if(NOT RECOMP_OBJECTS)
  file(GLOB RECOMP_OBJECTS ${CMAKE_CURRENT_SOURCE_DIR}/../build/recomp/full*.o)
endif()
target_link_libraries(default ${RECOMP_OBJECTS} m)
xsdk_add_xex(default TITLE_ID 0x56543336 NAME "Vector360" VERSION 1.1.0.1)
