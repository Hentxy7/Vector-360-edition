/* Suporte host ao codigo traduzido (Nativ recomp.py) no Xbox 360 e no
 * host-test. Arena guest de 128 MiB: enderecos guest 0x4A000000..0x52000000
 * (imagem + heap + pilhas) mapeados numa arena host; recomp_mem =
 * arena - base, entao G(a) = recomp_mem + a cai na arena. Memoria guest e
 * little-endian; RD/WR do rt.h adaptado montam LE mesmo em host BE. */
#ifndef RECOMP_SUPPORT_H
#define RECOMP_SUPPORT_H
#include <stdbool.h>
#include <stdint.h>

typedef void (*v360_log_fn)(const char *fmt, ...);
void recomp_support_set_log(v360_log_fn fn);

/* Aloca a arena, copia a imagem SEM relocacao (codigo traduzido usa
 * enderecos guest absolutos da link base) e escreve o self-pointer em
 * cada slot de import (o guest carrega o endereco do slot e chama ele;
 * o dispatch reconhece o slot pelo nome do import). ptr_binds e a secao
 * crua do XE3U (entradas de 6 bytes LE). */
bool recomp_arena_init(const uint8_t *image, uint32_t image_file_size,
                       uint32_t image_mem_size, uint32_t link_base,
                       const uint8_t *ptr_binds, uint32_t num_ptr_binds);

#endif
