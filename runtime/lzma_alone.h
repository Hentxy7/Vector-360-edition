/* Decoder LZMA1 "alone" (o formato do Vector.s3e: 1 byte de props, u32 dict,
 * u64 tamanho descomprimido, depois o stream). Implementacao propria a partir
 * da especificacao publica do formato LZMA; validada no host contra o
 * Vector.s3e real (host_test/). Sem dependencias alem de stdint/stddef. */
#ifndef LZMA_ALONE_H
#define LZMA_ALONE_H

#include <stddef.h>
#include <stdint.h>

/* Descomprime src[0..src_len) (com cabecalho alone de 13 bytes) para
 * dst[0..dst_cap). Devolve o tamanho descomprimido, ou -1 em erro
 * (formato invalido, stream truncado/corrompido, dst pequeno demais).
 * Se o cabecalho trouxer o tamanho, ele precisa caber em dst_cap e bater
 * com o produzido; tamanho desconhecido (0xFFFF... no cabecalho) aceita
 * ate dst_cap e exige marcador de fim. */
long lzma_alone_decompress(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap);

/* Tamanho descomprimido declarado no cabecalho, ou -1 se nao for alone
 * ou o tamanho for desconhecido. */
long lzma_alone_declared_size(const uint8_t *src, size_t src_len);

#endif
