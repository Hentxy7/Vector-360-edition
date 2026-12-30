/* Ver s3e_loader360.h. Formato XE3U documentado pelo VectorVita (MIT);
 * codigo proprio, com validacao de limites em todas as secoes. */
#include "s3e_loader360.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define S3E_MAGIC 0x55334558u /* "XE3U" em LE */

static int fail(S3E360Info *info, char *err, size_t err_cap, const char *msg)
{
    if (err && err_cap)
        snprintf(err, err_cap, "%s", msg);
    s3e360_free_info(info);
    return -1;
}

void s3e360_free_info(S3E360Info *info)
{
    free(info->import_names);
    info->import_names = NULL;
}

int s3e360_parse(const uint8_t *d, size_t len, S3E360Info *info, char *err, size_t err_cap)
{
    memset(info, 0, sizeof *info);
    info->file = d;
    info->file_len = len;
    char msg[128];

    if (len < 0x4c || s3e360_rd32le(d) != S3E_MAGIC)
        return fail(info, err, err_cap, "magic XE3U nao encontrada");
    info->version = s3e360_rd32le(d + 0x04);
    if (((info->version >> 16) & 0xff) == 0)
        return fail(info, err, err_cap, "header antigo (sem versao) nao suportado");
    if (s3e360_rd32le(d + 0x40) < 0xc)
        return fail(info, err, err_cap, "header estendido pequeno demais");
    if (s3e360_rd32le(d + 0x48) != 0)
        return fail(info, err, err_cap, "layout split text/data nao suportado");

    uint32_t sec_off = s3e360_rd32le(d + 0x0c);
    uint32_t sec_size = s3e360_rd32le(d + 0x10);
    info->image_off = s3e360_rd32le(d + 0x14);
    info->image_file_size = s3e360_rd32le(d + 0x18);
    info->image_mem_size = s3e360_rd32le(d + 0x1c);
    info->entry_off = s3e360_rd32le(d + 0x28);
    info->config_off = s3e360_rd32le(d + 0x2c);
    info->config_size = s3e360_rd32le(d + 0x30);
    info->link_base = s3e360_rd32le(d + 0x34);
    info->text_size = s3e360_rd32le(d + 0x44);

    if ((uint64_t)sec_off + sec_size != info->image_off) {
        snprintf(msg, sizeof msg, "secoes (%#x+%#x) nao terminam na imagem (%#x)",
                 sec_off, sec_size, info->image_off);
        return fail(info, err, err_cap, msg);
    }
    if ((uint64_t)info->image_off + info->image_file_size > len)
        return fail(info, err, err_cap, "imagem passa do fim do arquivo");
    if (info->image_mem_size < info->image_file_size || info->text_size > info->image_file_size)
        return fail(info, err, err_cap, "tamanhos de imagem inconsistentes");
    if (info->entry_off >= info->text_size)
        return fail(info, err, err_cap, "entry fora do .text");
    if ((uint64_t)info->config_off + info->config_size > len)
        return fail(info, err, err_cap, "config passa do fim do arquivo");

    for (uint32_t off = sec_off; off < sec_off + sec_size;) {
        if (off + 8 > sec_off + sec_size)
            return fail(info, err, err_cap, "secao truncada");
        uint32_t type = s3e360_rd32le(d + off);
        uint32_t size = s3e360_rd32le(d + off + 4);
        const uint8_t *p = d + off + 8;
        if (size < 8 || off + size > sec_off + sec_size) {
            snprintf(msg, sizeof msg, "secao invalida em %#x", off);
            return fail(info, err, err_cap, msg);
        }
        switch (type) {
        case 0: { /* nomes dos imports */
            if (size < 10)
                return fail(info, err, err_cap, "secao de imports truncada");
            info->num_imports = s3e360_rd16le(p);
            info->import_names = calloc(info->num_imports ? info->num_imports : 1, sizeof(char *));
            if (!info->import_names)
                return fail(info, err, err_cap, "sem memoria p/ imports");
            const char *s = (const char *)p + 2;
            const char *end = (const char *)d + off + size;
            for (uint32_t i = 0; i < info->num_imports; i++) {
                const char *nul = memchr(s, 0, (size_t)(end - s));
                if (!nul)
                    return fail(info, err, err_cap, "nomes de import truncados");
                info->import_names[i] = s;
                s = nul + 1;
            }
            break;
        }
        case 1: /* relocacoes */
            if (size < 12)
                return fail(info, err, err_cap, "secao de relocs truncada");
            info->num_relocs = s3e360_rd32le(p);
            info->relocs = p + 4;
            if (12 + (uint64_t)info->num_relocs * 4 > size)
                return fail(info, err, err_cap, "relocs truncadas");
            break;
        case 2: /* binds via BL */
            if (size < 12)
                return fail(info, err, err_cap, "secao BL truncada");
            info->num_bl_binds = s3e360_rd32le(p);
            break;
        case 4: /* binds por ponteiro */
            if (size < 12)
                return fail(info, err, err_cap, "secao de binds truncada");
            info->num_ptr_binds = s3e360_rd32le(p);
            info->ptr_binds = p + 4;
            if (12 + (uint64_t)info->num_ptr_binds * 6 > size)
                return fail(info, err, err_cap, "binds truncados");
            break;
        default:
            snprintf(msg, sizeof msg, "secao tipo %u desconhecida em %#x", type, off);
            return fail(info, err, err_cap, msg);
        }
        off += size;
    }
    if (!info->import_names)
        return fail(info, err, err_cap, "sem secao de imports");
    if (info->num_bl_binds) {
        snprintf(msg, sizeof msg, "%u binds BL (secao 2) nao suportados", info->num_bl_binds);
        return fail(info, err, err_cap, msg);
    }
    return 0;
}
