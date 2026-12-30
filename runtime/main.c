/* Vector360 v1.0 — Vector antigo 1.2.1 (Nekki) no Xbox 360 (RGH),
 * sobre o xsdk: codigo traduzido ARM->PowerPC + runtime s3e360
 * (memoria/arquivos/.dz/config/device/timer/input, GL GLES2->Xenos
 * via gl360, som via sound360).
 *
 * Abertura direta no jogo: NENHUMA tela de status/diagnostico na TV,
 * nem no boot nem na saida (pedido do Hent). O primeiro frame visivel
 * e o do proprio jogo (tela amarela de loading da Nekki, depois a
 * cutscene). Diagnostico vai so p/ o log em arquivo.
 *
 * Log: "game:/vector360.log" (flush a cada linha) espelhado no log do
 * xsdk ("game:/default.log"). Assets da copia do Hent ficam na mesma
 * pasta do xex; save/escritas em "game:/save/".
 *
 * Controles (leve3): analogico esquerdo move o cursor, A clica/
 * arrasta, B volta, D-pad gestos na fase, analogico direito rola
 * menus/desloca visao na fase, Start pausa, RT contador FPS.
 * Back sai limpo pra dashboard. */
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <pthread.h>

#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/present.h"

#include "lzma_alone.h"
#include "recomp_support.h"
#include "gl360.h"
#include "s3e360.h"
#include "sound360.h"
#include "xsdk/terminate.h"
#include "s3e_loader360.h"

#define V360_VERSION "Vector360 v1.1 oficial"

/* Orcamentos da guarda do entry (0 = sem limite). Back sai antes disso;
 * o teto existe p/ um loop sem yield/swap nao prender o console pra
 * sempre sem log — se estourar, o log diz onde parou. */
#define MAX_FRAMES 0
#define MAX_IMPORT_CALLS 0 /* sem teto: jogo final nao fecha sozinho */

/* ---------------- log ---------------- */

static FILE *g_mirror; /* game:/vector360.log */

void vlog(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!strstr(buf, "perfil ") && !strstr(buf, "heartbeat"))
        xsdk_log_write("%s", buf);
    if (g_mirror) {
        /* Flush no USB durante gameplay vira engasgo: buffer grande,
         * flush so a cada 500 linhas, em transicao de tela (nav),
         * fim/falha, ou heartbeat ainda no loading (antes do menu).
         * Perfil/heartbeat de gameplay ficam no buffer. */
        static int lines_since_flush;
        fprintf(g_mirror, "%s\n", buf);
        if (++lines_since_flush >= 500 ||
            strstr(buf, "nav ->") || strstr(buf, "FAIL") ||
            strstr(buf, "fim limpo") ||
            (!s3e360_menu_ready() && strstr(buf, "heartbeat"))) {
            fflush(g_mirror);
            lines_since_flush = 0;
        }
    }
}

static uint32_t g_passed, g_failed;
static void check(const char *name, bool ok)
{
    vlog("%s: %s", ok ? "PASS" : "FAIL", name);
    if (ok)
        g_passed++;
    else
        g_failed++;
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
static uint64_t hook_now_ms(void) { return now_us() / 1000; }
static void hook_sleep_ms(uint32_t ms)
{
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* ---------------- controles (ESPEC.md) ---------------- */

enum {
    HELD_UP = 1 << 0, HELD_DOWN = 1 << 1, HELD_LEFT = 1 << 2,
    HELD_RIGHT = 1 << 3, HELD_A = 1 << 4, HELD_B = 1 << 5,
    HELD_START = 1 << 6, HELD_BACK = 1 << 7, HELD_RT = 1 << 8,
    HELD_Y = 1 << 9,
    HELD_X = 1 << 10,
};

static uint32_t g_held;
static uint32_t hook_input_held(void)
{
    INPUT_STATE input = {0};
    if (XamInputGetState(0, 0, &input) != ERROR_SUCCESS)
        return g_held;
    const INPUT_GAMEPAD *pad = &input.gamepad;
    uint32_t held = 0;
    if (pad->buttons & INPUT_GAMEPAD_DPAD_UP)
        held |= HELD_UP;
    if (pad->buttons & INPUT_GAMEPAD_DPAD_DOWN)
        held |= HELD_DOWN;
    if (pad->buttons & INPUT_GAMEPAD_DPAD_LEFT)
        held |= HELD_LEFT;
    if (pad->buttons & INPUT_GAMEPAD_DPAD_RIGHT)
        held |= HELD_RIGHT;
    if (pad->buttons & INPUT_GAMEPAD_A)
        held |= HELD_A;
    if (pad->buttons & INPUT_GAMEPAD_B)
        held |= HELD_B;
    if (pad->buttons & INPUT_GAMEPAD_START)
        held |= HELD_START;
    if (pad->buttons & INPUT_GAMEPAD_BACK)
        held |= HELD_BACK;
    if (pad->right_trigger > 30)
        held |= HELD_RT;
    if (pad->buttons & INPUT_GAMEPAD_Y)
        held |= HELD_Y;
    if (pad->buttons & INPUT_GAMEPAD_X)
        held |= HELD_X;
    /* Diagnostico D-pad (nao apareceu no log do teste1): cru a cada mudanca. */
    static uint32_t prev_buttons;
    static int prev_lx, prev_ly;
    if (pad->buttons != prev_buttons ||
        abs(pad->thumb_lx - prev_lx) > 4000 ||
        abs(pad->thumb_ly - prev_ly) > 4000) {
        vlog("controle cru: buttons=0x%04X lx=%d ly=%d rx=%d ry=%d held=0x%02X",
             pad->buttons, pad->thumb_lx, pad->thumb_ly,
             pad->thumb_rx, pad->thumb_ry, held);
        prev_buttons = pad->buttons;
        prev_lx = pad->thumb_lx;
        prev_ly = pad->thumb_ly;
    }
    g_held = held;
    return held;
}

static int axis_norm(int v)
{
    int n = v * 1000 / 32767;
    return n < -1000 ? -1000 : n > 1000 ? 1000 : n;
}
static void hook_input_axes(int *lx, int *ly, int *rx, int *ry)
{
    INPUT_STATE input = {0};
    *lx = *ly = *rx = *ry = 0;
    if (XamInputGetState(0, 0, &input) != ERROR_SUCCESS)
        return;
    *lx = axis_norm(input.gamepad.thumb_lx);
    *ly = axis_norm(input.gamepad.thumb_ly);
    *rx = axis_norm(input.gamepad.thumb_rx);
    *ry = axis_norm(input.gamepad.thumb_ry);
}

/* ---------------- tela (sem status na TV) ---------------- */

static uint32_t g_width, g_height;
static bool g_gpu_ok;

static bool screen_open(void)
{
    if (!NT_SUCCESS(xsdk_gpu_open())) {
        vlog("tela: xsdk_gpu_open falhou; seguindo so com log");
        return false;
    }
    if (!NT_SUCCESS(xsdk_present_open(XSDK_DISPLAY_720P, 2, 1, &g_width, &g_height))) {
        vlog("tela: xsdk_present_open falhou; seguindo so com log");
        xsdk_gpu_close();
        return false;
    }
    g_gpu_ok = true;
    gl360_xbox_ready(g_width, g_height);
    vlog("tela: %ux%u (720p sem esticar); primeiro frame visivel e o "
         "do jogo (loading Nekki/cutscene), sem tela de status",
         g_width, g_height);
    return true;
}

static void screen_close(void)
{
    if (!g_gpu_ok)
        return;
    XsdkPresentStats ps;
    xsdk_present_stats(&ps);
    vlog("present: %u vblanks, %u flips, %u missed, maior espera %u us",
         ps.vblanks, ps.flips, ps.missed, ps.longest_wait_us);
    xsdk_present_close();
    xsdk_gpu_close();
    g_gpu_ok = false;
}

/* Hook chamado a cada eglSwapBuffers do jogo. */
static int hook_frame_present(uint32_t frames, const char *last_import)
{
    (void)last_import;
    if (frames % 60 == 0)
        vlog("frame %u: imports %u, ultimo %s, draws %u, vertices %u, "
             "texturas %u", frames, s3e360_import_calls,
             s3e360_last_import ? s3e360_last_import : "-",
             gl360_stat_draws, gl360_stat_verts, gl360_stat_textures);
    /* Sem tela de status por cima: quem desenha agora e o jogo. */
    return 0; /* Back e tratado dentro do runtime */
}

/* ---------------- leitura do .s3e ---------------- */

static uint8_t *read_whole_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    if (len <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)len);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *out_len = (size_t)len;
    return buf;
}

static uint8_t *load_s3e_image(size_t *out_len, const char **used_path, bool *was_lzma)
{
    static const char *paths[] = {
        "game:/Vector.s3e", "Vector.s3e",
        "game:/Vector.img", "Vector.img",
    };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        size_t raw_len = 0;
        uint8_t *raw = read_whole_file(paths[i], &raw_len);
        if (!raw) {
            vlog("tentativa: %s -> nao abriu (errno %d)", paths[i], errno);
            continue;
        }
        vlog("lido %s: %u bytes", paths[i], (unsigned)raw_len);
        *used_path = paths[i];
        if (raw_len >= 4 && s3e360_rd32le(raw) == 0x55334558u) {
            *was_lzma = false;
            *out_len = raw_len;
            vlog("formato: XE3U cru (ja descomprimido)");
            return raw;
        }
        long declared = lzma_alone_declared_size(raw, raw_len);
        if (declared <= 0) {
            vlog("FAIL: %s nao e XE3U nem LZMA alone com tamanho", paths[i]);
            free(raw);
            continue;
        }
        uint8_t *img = malloc((size_t)declared);
        if (!img) {
            vlog("FAIL: sem memoria p/ descomprimir (%ld bytes)", declared);
            free(raw);
            return NULL;
        }
        uint64_t t0 = now_us();
        long out = lzma_alone_decompress(raw, raw_len, img, (size_t)declared);
        uint64_t dt = now_us() - t0;
        free(raw);
        if (out != declared) {
            vlog("FAIL: LZMA descomprimiu %ld, esperado %ld", out, declared);
            free(img);
            continue;
        }
        *was_lzma = true;
        *out_len = (size_t)out;
        vlog("formato: LZMA alone -> %ld bytes em %llu ms", out,
             (unsigned long long)(dt / 1000));
        return img;
    }
    return NULL;
}

static void *entry_thread(void *arg)
{
    struct { uint32_t entry, stack_top; int code; S3E360ExitReason reason; } *job = arg;
    job->code = s3e360_run_entry(job->entry, job->stack_top,
                                 MAX_FRAMES, MAX_IMPORT_CALLS, &job->reason);
    return NULL;
}

/* ---------------- main ---------------- */

int main(void)
{
    g_mirror = fopen("game:/vector360.log", "w");
    vlog("%s: inicio", V360_VERSION);
    vlog("credito: Vector360 por Hent - github.com/Hentxy7 "
         "(rodape do menu principal)");
    vlog("log: game:/vector360.log %s; espelho xsdk em %s",
         g_mirror ? "aberto" : "NAO abriu",
         xsdk_log_path() ? xsdk_log_path() : "(sem caminho)");
    vlog("alvo (ESPEC): jogo completo 720p sem esticar, 60 fps estaveis "
         "medidos no console, controles adaptados sem cursor");
    uint64_t t_start = now_us();

    size_t img_len = 0;
    const char *used_path = NULL;
    bool was_lzma = false;
    uint8_t *img = load_s3e_image(&img_len, &used_path, &was_lzma);
    check("Vector.s3e/Vector.img lido da pasta do xex", img != NULL);
    if (!img) {
        vlog("ultimo passo: nao achou Vector.s3e nem Vector.img ao lado do default.xex");
        vlog("checks: %u passed, %u failed", g_passed, g_failed);
        if (g_mirror)
            fclose(g_mirror);
        return 1;
    }
    vlog("arquivo usado: %s (%s), %u bytes descomprimidos", used_path,
         was_lzma ? "LZMA" : "XE3U cru", (unsigned)img_len);

    S3E360Info info;
    char err[128] = {0};
    int rc = s3e360_parse(img, img_len, &info, err, sizeof err);
    check("header/secoes XE3U parseados", rc == 0);
    if (rc != 0) {
        vlog("ultimo passo: parse falhou: %s", err);
        vlog("checks: %u passed, %u failed", g_passed, g_failed);
        if (g_mirror)
            fclose(g_mirror);
        return 1;
    }
    vlog("Marmalade %u.%u.%u, link base 0x%08X, entry 0x%08X",
         (info.version >> 16) & 0xff, (info.version >> 8) & 0xff, info.version & 0xff,
         info.link_base, info.link_base + info.entry_off);
    vlog("imagem: arquivo %u bytes, memoria %u bytes, .text %u bytes, config %u bytes",
         info.image_file_size, info.image_mem_size, info.text_size, info.config_size);
    vlog("imports %u, relocacoes %u, binds por ponteiro %u, binds BL %u",
         info.num_imports, info.num_relocs, info.num_ptr_binds, info.num_bl_binds);

    recomp_support_set_log(vlog);
    bool arena_ok = recomp_arena_init(img + info.image_off, info.image_file_size,
                                      info.image_mem_size, info.link_base,
                                      info.ptr_binds, info.num_ptr_binds);
    check("arena guest + slots de import prontos", arena_ok);
    if (!arena_ok) {
        vlog("checks: %u passed, %u failed", g_passed, g_failed);
        if (g_mirror)
            fclose(g_mirror);
        return 1;
    }

    S3E360Hooks hooks = {
        .log = vlog,
        .now_ms = hook_now_ms,
        .now_us = now_us,
        .sleep_ms = hook_sleep_ms,
        .input_held = hook_input_held, .input_axes = hook_input_axes,
        .frame_present = hook_frame_present,
        .data_dir = "game:/",
        .save_dir = "game:/save/",
    };
    mkdir("game:/save", 0777); /* tolera ja existir */
    s3e360_init(&hooks, (const char *)img + info.config_off, info.config_size,
                info.link_base + 0x800000, info.link_base + 0x7800000);
    vlog("runtime s3e360 inicializado (heap guest 0x%08X..0x%08X)",
         info.link_base + 0x800000, info.link_base + 0x7800000);

    if (sound360_init(vlog))
        vlog("som: init falhou; seguindo sem som");
    else
        xsdk_on_terminate(sound360_terminate_hook);

    /* Abre a tela e chama o entry direto: nada desenhado por nos.
     * O primeiro present e o frame do proprio jogo. */
    screen_open();

    vlog("chamando entry 0x%08X (guarda: max_frames=%u max_imports=%u, Back sai)",
         info.link_base + info.entry_off, MAX_FRAMES, MAX_IMPORT_CALLS);
    /* Entry numa thread com stack grande: cada chamada guest vira frame
     * host no codigo traduzido e a stack padrao (1 MB) pode nao bastar. */
    static struct { uint32_t entry, stack_top; int code; S3E360ExitReason reason; } job;
    job.entry = info.link_base + info.entry_off;
    job.stack_top = info.link_base + 0x7fff000;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
    int code;
    S3E360ExitReason reason;
    if (pthread_create(&th, &attr, entry_thread, &job) == 0) {
        pthread_join(th, NULL);
        code = job.code;
        reason = job.reason;
    } else {
        vlog("pthread_create falhou; chamando entry na thread principal");
        code = s3e360_run_entry(job.entry, job.stack_top,
                                MAX_FRAMES, MAX_IMPORT_CALLS, &reason);
    }
    pthread_attr_destroy(&attr);
    static const char *reason_names[] = {
        "entry retornou", "s3eDeviceExit", "Back (saida limpa)",
        "orcamento estourou", "parada (unimpl/salto perdido/desconhecido)",
    };
    vlog("entry saiu: code=%d motivo=%s frames=%u imports=%u ultimo import=%s "
         "em %llu ms desde o inicio",
         code, reason_names[(int)reason], s3e360_frames, s3e360_import_calls,
         s3e360_last_import ? s3e360_last_import : "-",
         (unsigned long long)((now_us() - t_start) / 1000));
    check("entry executou codigo traduzido (imports chamados)",
          s3e360_import_calls > 0);

    sound360_shutdown();
        screen_close();
    vlog("checks: %u passed, %u failed", g_passed, g_failed);
    vlog("%s: fim limpo", V360_VERSION);
    if (g_mirror)
        fclose(g_mirror);
    return g_failed ? 1 : 0;
}
