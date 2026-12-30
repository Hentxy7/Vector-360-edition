/* Host harness: roda o entry traduzido no PC p/ simulacao.
 * Uso: boot_host <assets/> <save/> [max_frames] [max_imports]
 * HELD_SCRIPT="frame:bits,frame:bits" bits S3E360_IN_* (segura 6 frames)
 * TAP_SCRIPT="frame:x,y;frame:x,y" toque sintetico
 * CURSOR_SCRIPT="frame:x,y;..." posiciona o cursor (depois A clica)
 * AXES_SCRIPT="frame:lx,ly,rx,ry,dur;..." analogicos -1000..1000
 * GL360_DUMP=arquivo.ppm GL360_DUMP_FRAME=n (dump no gl360)
 * FRAME_TIMES=arquivo.csv: frame,now_us,imports,draws,verts,nav por
 * swap (p95/p99 do periodo de frame na simulacao) */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "lzma_alone.h"
#include "recomp_support.h"
#include "gl360.h"
#include "s3e360.h"
#include "s3e_loader360.h"

static void vlog_(const char *fmt, ...)
{
    char buf[512]; va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    puts(buf); fflush(stdout);
}
static uint64_t now_us(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + ts.tv_nsec / 1000u;
}
static uint64_t now_ms(void) { return now_us() / 1000; }
static void sleep_ms(uint32_t ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}
typedef struct { uint32_t frame, bits; } HeldEv;
typedef struct { uint32_t frame; int x, y; } TapEv;
typedef struct { uint32_t frame, dur; int lx, ly, rx, ry; } AxesEv;
static HeldEv g_held_ev[512]; static int g_nheld;
static TapEv g_tap_ev[512]; static int g_ntap;
static TapEv g_cursor_ev[512]; static int g_ncursor;
static AxesEv g_axes_ev[512]; static int g_naxes;
static void input_axes(int *lx, int *ly, int *rx, int *ry)
{
    *lx = *ly = *rx = *ry = 0;
    for (int i = 0; i < g_naxes; i++)
        if (s3e360_frames >= g_axes_ev[i].frame &&
            s3e360_frames < g_axes_ev[i].frame + g_axes_ev[i].dur) {
            *lx = g_axes_ev[i].lx; *ly = g_axes_ev[i].ly;
            *rx = g_axes_ev[i].rx; *ry = g_axes_ev[i].ry;
        }
}
static uint32_t input_held(void)
{
    uint32_t bits = 0;
    for (int i = 0; i < g_nheld; i++)
        if (s3e360_frames >= g_held_ev[i].frame &&
            s3e360_frames < g_held_ev[i].frame + 6)
            bits |= g_held_ev[i].bits;
    return bits;
}
static int frame_present(uint32_t frames, const char *last)
{
    (void)last;
    static FILE *ft;
    static int ft_tried;
    if (!ft_tried) {
        ft_tried = 1;
        const char *path = getenv("FRAME_TIMES");
        if (path)
            ft = fopen(path, "w");
    }
    if (ft)
        fprintf(ft, "%u,%llu,%u,%u,%u,%d\n", frames,
                (unsigned long long)now_us(), s3e360_import_calls,
                gl360_stat_draws, gl360_stat_verts, s3e360_nav_state());
    for (int i = 0; i < g_ntap; i++)
        if (g_tap_ev[i].frame == frames)
            s3e360_debug_tap(g_tap_ev[i].x, g_tap_ev[i].y);
    for (int i = 0; i < g_ncursor; i++)
        if (g_cursor_ev[i].frame == frames)
            s3e360_debug_cursor(g_cursor_ev[i].x, g_cursor_ev[i].y);
    return 0;
}
static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    fclose(f); *len = n; return b;
}
int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "uso: boot_host <assets/> <save/> [max_frames] [max_imports]\n"); return 2; }
    const char *hs = getenv("HELD_SCRIPT");
    if (hs) {
        char *copy = strdup(hs), *tok = strtok(copy, ",");
        while (tok && g_nheld < 512) {
            unsigned fr, bits;
            if (sscanf(tok, "%u:%u", &fr, &bits) == 2) {
                g_held_ev[g_nheld].frame = fr;
                g_held_ev[g_nheld].bits = bits; g_nheld++;
            }
            tok = strtok(NULL, ",");
        }
    }
    const char *ts = getenv("TAP_SCRIPT");
    if (ts) {
        char *copy = strdup(ts), *tok = strtok(copy, ";");
        while (tok && g_ntap < 512) {
            unsigned fr; int x, y;
            if (sscanf(tok, "%u:%d,%d", &fr, &x, &y) == 3) {
                g_tap_ev[g_ntap].frame = fr;
                g_tap_ev[g_ntap].x = x; g_tap_ev[g_ntap].y = y; g_ntap++;
            }
            tok = strtok(NULL, ";");
        }
    }
    const char *cs = getenv("CURSOR_SCRIPT");
    if (cs) {
        char *copy = strdup(cs), *tok = strtok(copy, ";");
        while (tok && g_ncursor < 512) {
            unsigned fr; int x, y;
            if (sscanf(tok, "%u:%d,%d", &fr, &x, &y) == 3) {
                g_cursor_ev[g_ncursor].frame = fr;
                g_cursor_ev[g_ncursor].x = x;
                g_cursor_ev[g_ncursor].y = y; g_ncursor++;
            }
            tok = strtok(NULL, ";");
        }
    }
    const char *as = getenv("AXES_SCRIPT");
    if (as) {
        char *copy = strdup(as), *tok = strtok(copy, ";");
        while (tok && g_naxes < 512) {
            unsigned fr, dur; int lx, ly, rx, ry;
            if (sscanf(tok, "%u:%d,%d,%d,%d,%u",
                       &fr, &lx, &ly, &rx, &ry, &dur) == 6) {
                g_axes_ev[g_naxes].frame = fr;
                g_axes_ev[g_naxes].lx = lx; g_axes_ev[g_naxes].ly = ly;
                g_axes_ev[g_naxes].rx = rx; g_axes_ev[g_naxes].ry = ry;
                g_axes_ev[g_naxes].dur = dur; g_naxes++;
            }
            tok = strtok(NULL, ";");
        }
    }
    char path[1024]; snprintf(path, sizeof path, "%sVector.img", argv[1]);
    size_t raw_len; uint8_t *raw = read_file(path, &raw_len);
    if (!raw) {
        snprintf(path, sizeof path, "%sVector.s3e", argv[1]);
        raw = read_file(path, &raw_len);
    }
    if (!raw) { fprintf(stderr, "sem %s\n", path); return 1; }
    uint8_t *img; size_t img_len;
    if (raw_len >= 4 && s3e360_rd32le(raw) == 0x55334558u) { img = raw; img_len = raw_len; }
    else {
        long declared = lzma_alone_declared_size(raw, raw_len);
        img = malloc(declared);
        long out = lzma_alone_decompress(raw, raw_len, img, declared);
        if (out != declared) { fprintf(stderr, "lzma falhou\n"); return 1; }
        img_len = out; free(raw);
    }
    S3E360Info info; char err[128] = {0};
    if (s3e360_parse(img, img_len, &info, err, sizeof err)) {
        fprintf(stderr, "parse: %s\n", err); return 1;
    }
    recomp_support_set_log(vlog_);
    if (!recomp_arena_init(img + info.image_off, info.image_file_size,
                           info.image_mem_size, info.link_base,
                           info.ptr_binds, info.num_ptr_binds)) {
        fprintf(stderr, "arena falhou\n"); return 1;
    }
    mkdir(argv[2], 0777);
    S3E360Hooks hooks = {.log = vlog_, .now_ms = now_ms, .now_us = now_us,
        .sleep_ms = sleep_ms, .input_held = input_held,
        .input_axes = input_axes,
        .frame_present = frame_present, .data_dir = argv[1], .save_dir = argv[2]};
    s3e360_init(&hooks, (const char *)img + info.config_off, info.config_size,
                info.link_base + 0x800000, info.link_base + 0x7800000);
    uint32_t max_frames = argc > 3 ? atoi(argv[3]) : 1500;
    uint32_t max_imports = argc > 4 ? atoi(argv[4]) : 0;
    uint64_t t0 = now_us();
    S3E360ExitReason reason;
    int code = s3e360_run_entry(info.link_base + info.entry_off,
                                info.link_base + 0x7FFF000,
                                max_frames, max_imports, &reason);
    printf("host: entry saiu code=%d reason=%d frames=%u imports=%u ultimo=%s em %llu ms\n",
           code, reason, s3e360_frames, s3e360_import_calls,
           s3e360_last_import ? s3e360_last_import : "-",
           (unsigned long long)((now_us() - t0) / 1000));
    return 0;
}
