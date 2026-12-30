/* Loader XE3U (Marmalade .s3e) para o port Vector360.
 * Formato conforme documentado pelo projeto aberto VectorVita (MIT):
 * header LE, secoes de imports/relocacoes/binds. Implementacao propria,
 * segura em big-endian (Xbox 360): toda leitura/escrita na imagem guest
 * (little-endian, ARM) passa por rd32_le/wr32_le — nunca dereferencia
 * uint32_t* direto na imagem, que no PowerPC leria os bytes invertidos. */
#ifndef S3E_LOADER360_H
#define S3E_LOADER360_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *file; /* arquivo ja descomprimido (XE3U) */
    size_t file_len;
    uint32_t version; /* bruto: major<<16 | minor<<8 | patch */
    uint32_t link_base;
    uint32_t text_size;
    uint32_t image_off;
    uint32_t image_file_size;
    uint32_t image_mem_size;
    uint32_t entry_off;
    uint32_t config_off;
    uint32_t config_size;
    uint32_t num_imports;
    const char **import_names; /* malloc; liberar com s3e360_free_info */
    const uint8_t *relocs;     /* u32 LE, pode estar desalinhado */
    uint32_t num_relocs;
    const uint8_t *ptr_binds;  /* entradas de 6 bytes */
    uint32_t num_ptr_binds;
    uint32_t num_bl_binds;
} S3E360Info;

/* 0 ok, <0 erro (err recebe mensagem curta). */
int s3e360_parse(const uint8_t *file, size_t len, S3E360Info *info, char *err, size_t err_cap);
void s3e360_free_info(S3E360Info *info);

static inline uint32_t s3e360_rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t s3e360_rd16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static inline void s3e360_wr32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

#endif
