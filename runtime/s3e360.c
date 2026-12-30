/*
 * s3e360 -- ver s3e360.h para a interface e as decisoes de superficie.
 *
 * Semantica adaptada dos modulos MIT do VectorVita (s3e_device.c,
 * s3e_file.c, fs.c, s3e_config.c, s3e_thread.c, s3e_gfx.c, s3e_input.c,
 * s3e_sound.c, imports.inc), sem codigo especifico de Vita:
 *
 *   MIT License
 *   Copyright (c) 2026 PKpro4
 *   (texto completo da licenca no cabecalho de s3e360.h)
 *
 * Limites conhecidos desta etapa (documentados de proposito):
 *  - GL/EGL: camada gl360 (GLES2 -> Xenos no console, rasterizador
 *    software no host); EGL e handle falso plausivel.
 *  - Som nao toca: canais/musica so marcam ocupado pelo tempo estimado.
 *  - s3eThread: locks recursivos e semaforos cooperativos single-thread
 *    (contadores; wait sem credito bombeia timers/input ate o timeout
 *    e vira erro logado; wait infinito tem teto de espera). Thread
 *    create/join so logam, como no boot do Vita -- sem threads guest,
 *    mutex recursivo cooperativo e semanticamente equivalente aqui e
 *    nao depende de pthread (host) nem de primitivas do xsdk.
 *  - s3eCompression: lzma_alone.h e one-shot, entao a entrada e
 *    acumulada via callback ate o fim e descomprimida de uma vez na
 *    primeira leitura (entrada+saida inteiras em RAM host; tetos de
 *    64 MiB de entrada e 128 MiB de saida).
 *  - Cache de fontes do Vita simplificado: sem marker; ./Fonts/ e
 *    apagado/re-extraido a cada boot, como no Android.
 *  - DeleteDirectory recursivo so onde ha dirent (host POSIX); no
 *    console tenta remover o diretorio (vazio) e loga se falhar -- o
 *    jogo re-extrai por cima. Nunca apaga a raiz do save.
 */
#include <ctype.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#if defined(__unix__) || defined(__APPLE__)
#include <dirent.h>
#define S3E360_HAVE_DIRENT 1
#endif

#include "lzma_alone.h"
#include "s3e360.h"
#include "gl360.h"
#include "sound360.h"

#define S3E_OK 0
#define S3E_ERR 1
#define KEY_BACK 126 /* s3eKeyBack, como no s3e_input.c do Vita */

/* ---------------- estado global ---------------- */

uint32_t s3e360_frames;
uint32_t s3e360_import_calls;
const char *s3e360_last_import = "";
int s3e360_exit_code;

static S3E360Hooks g_hooks;
static int g_inited;
static uint64_t g_start_ms;

/* Heap/reserva guest (ver s3e360_init). */
static uint32_t g_heap_start, g_heap_end;     /* faixa dada pelo integrador */
static uint32_t g_reserve_end;                /* fim de strings/eventos/pilhas */
static uint32_t g_heap_lo, g_heap_hi;         /* heap alocavel de verdade */
static uint32_t g_cb_stack_base, g_cb_stack_size;
static int g_cb_max_depth;
static int g_call_depth;
static uint32_t g_mem_used;                   /* payload+header alocados */
static int g_cur_heap;                        /* s3eMemorySetInt(0, 0..7) */
static uint32_t g_mem_reported;               /* MemSize limitado ao heap */

#define STR_SLOTS 8
#define STR_SLOT_SIZE 256u
#define STR_AREA_SIZE (STR_SLOTS * STR_SLOT_SIZE)
#define EVENT_SLOTS 16
#define EVENT_SLOT_SIZE 64u
#define EVENT_AREA_SIZE (EVENT_SLOTS * EVENT_SLOT_SIZE)
static int g_str_slot_next;

/* Saida / orcamento do run_entry. */
static jmp_buf g_exit_jmp;
static volatile int g_running;
static volatile int g_exit_reason;
static uint32_t g_run_max_frames, g_run_max_imports;
static uint32_t g_run_start_frames, g_run_start_imports;
static int g_quit_requested;

/* Perfil de loading (host): contadores p/ medir dispatch/heap/arquivo
 * antes/depois sem custo no build do console. */
#ifdef S3E360_LOAD_PROFILE
static uint64_t g_lp_dcache_hit, g_lp_dcache_miss;
static uint64_t g_lp_heap_inval_scan, g_lp_heap_take_scan,
    g_lp_heap_take_hit, g_lp_heap_take_miss, g_lp_heap_push_full;
static uint64_t g_lp_read_calls, g_lp_read_bytes, g_lp_read_user_cb,
    g_lp_gc_refill, g_lp_gc_refill_bytes, g_lp_getchar;
static uint64_t g_lp_read_hist[7]; /* <=4,16,64,256,1K,8K,>8K */
static uint64_t g_lp_decomp_init, g_lp_decomp_read, g_lp_decomp_in,
    g_lp_decomp_out, g_lp_decomp_cb;
static uint64_t g_lp_decomp_hist[7];
static uint64_t g_lp_malloc_hist[8]; /* <=16,32,64,128,256,1K,8K,>8K */
#define LP_INC(x) ((x)++)
#define LP_ADD(x, n) ((x) += (n))
#else
#define LP_INC(x) ((void)0)
#define LP_ADD(x, n) ((void)0)
#endif

/* ---------------- log ---------------- */

static void slog(const char *fmt, ...)
{
    if (!g_hooks.log)
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_hooks.log("%s", buf);
}

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

static int ci_equal(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

/* Primeira chamada de cada import logada; depois so contagem. */
#define SEEN_MAX 1024
static struct {
    char *name;
    uint32_t count;
    uint32_t hash;
} g_seen[SEEN_MAX];
static int g_seen_n;
static const char *g_last8[8];
static int g_last8_pos;

static int g_seen_last_idx = -1;
static const char *seen_note(const char *name, int *first)
{
    /* Hash primeiro: no loading sao centenas de milhares de imports e
     * strcmp linear na tabela inteira custava caro no PPC. */
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        h = (h ^ *p) * 16777619u;
    *first = 0;
    for (int i = 0; i < g_seen_n; i++) {
        if (g_seen[i].hash == h && strcmp(g_seen[i].name, name) == 0) {
            g_seen[i].count++;
            g_seen_last_idx = i;
            return g_seen[i].name;
        }
    }
    if (g_seen_n < SEEN_MAX) {
        char *copy = dup_str(name);
        if (copy) {
            g_seen[g_seen_n].name = copy;
            g_seen[g_seen_n].count = 1;
            g_seen[g_seen_n].hash = h;
            g_seen_last_idx = g_seen_n;
            g_seen_n++;
            *first = 1;
            return copy;
        }
    }
    *first = 1;
    g_seen_last_idx = -1;
    return name; /* tabela cheia: loga, mas o ponteiro pode nao durar */
}

static uint64_t now_ms(void);
static const char *mode_name(void);
static uint64_t g_last_heartbeat_ms;
static uint32_t g_last_heartbeat_imports;
static void log_summary(const char *where)
{
    char last[512];
    size_t off = 0;
    last[0] = 0;
    for (int i = 0; i < 8; i++) {
        const char *n = g_last8[(g_last8_pos + i) & 7];
        if (!n)
            continue;
        int w = snprintf(last + off, sizeof last - off, "%s%s",
                         off ? " > " : "", n);
        if (w < 0 || (size_t)w >= sizeof last - off)
            break;
        off += (size_t)w;
    }
    uint64_t t = now_ms();
    slog("s3e360: resumo (%s): %u imports (+%u em %llu ms), %u frames, "
         "t=%llu ms, tela %s, draws %u, ultimos: %s",
         where, s3e360_import_calls,
         s3e360_import_calls - g_last_heartbeat_imports,
         (unsigned long long)(t - g_last_heartbeat_ms), s3e360_frames,
         (unsigned long long)t, mode_name(), gl360_stat_draws,
         last[0] ? last : "(nenhum)");
    g_last_heartbeat_ms = t;
    g_last_heartbeat_imports = s3e360_import_calls;
#ifdef S3E360_LOAD_PROFILE
    slog("loadprof: dcache hit=%llu miss=%llu heap inval_scan=%llu "
         "take_scan=%llu take_hit=%llu take_miss=%llu push_full=%llu "
         "read=%llu/%lluB user_cb=%llu gc_refill=%llu/%lluB getchar=%llu "
         "decomp init=%llu read=%llu in=%llu out=%llu cb=%llu",
         (unsigned long long)g_lp_dcache_hit,
         (unsigned long long)g_lp_dcache_miss,
         (unsigned long long)g_lp_heap_inval_scan,
         (unsigned long long)g_lp_heap_take_scan,
         (unsigned long long)g_lp_heap_take_hit,
         (unsigned long long)g_lp_heap_take_miss,
         (unsigned long long)g_lp_heap_push_full,
         (unsigned long long)g_lp_read_calls,
         (unsigned long long)g_lp_read_bytes,
         (unsigned long long)g_lp_read_user_cb,
         (unsigned long long)g_lp_gc_refill,
         (unsigned long long)g_lp_gc_refill_bytes,
         (unsigned long long)g_lp_getchar,
         (unsigned long long)g_lp_decomp_init,
         (unsigned long long)g_lp_decomp_read,
         (unsigned long long)g_lp_decomp_in,
         (unsigned long long)g_lp_decomp_out,
         (unsigned long long)g_lp_decomp_cb);
    slog("loadprof hist: read[4,16,64,256,1k,8k,+]=%llu,%llu,%llu,%llu,"
         "%llu,%llu,%llu decomp=%llu,%llu,%llu,%llu,%llu,%llu,%llu "
         "malloc[16,32,64,128,256,1k,8k,+]=%llu,%llu,%llu,%llu,%llu,%llu,"
         "%llu,%llu",
         (unsigned long long)g_lp_read_hist[0],
         (unsigned long long)g_lp_read_hist[1],
         (unsigned long long)g_lp_read_hist[2],
         (unsigned long long)g_lp_read_hist[3],
         (unsigned long long)g_lp_read_hist[4],
         (unsigned long long)g_lp_read_hist[5],
         (unsigned long long)g_lp_read_hist[6],
         (unsigned long long)g_lp_decomp_hist[0],
         (unsigned long long)g_lp_decomp_hist[1],
         (unsigned long long)g_lp_decomp_hist[2],
         (unsigned long long)g_lp_decomp_hist[3],
         (unsigned long long)g_lp_decomp_hist[4],
         (unsigned long long)g_lp_decomp_hist[5],
         (unsigned long long)g_lp_decomp_hist[6],
         (unsigned long long)g_lp_malloc_hist[0],
         (unsigned long long)g_lp_malloc_hist[1],
         (unsigned long long)g_lp_malloc_hist[2],
         (unsigned long long)g_lp_malloc_hist[3],
         (unsigned long long)g_lp_malloc_hist[4],
         (unsigned long long)g_lp_malloc_hist[5],
         (unsigned long long)g_lp_malloc_hist[6],
         (unsigned long long)g_lp_malloc_hist[7]);
#endif
}

/* ---------------- tempo ---------------- */

static uint64_t now_ms_raw(void)
{
    if (g_hooks.now_ms)
        return g_hooks.now_ms();
    /* sem hook: contador monotono barato (clock() puxa times(),
     * que o xsdk nao linka) */
    static uint64_t fake;
    return ++fake;
}

static uint64_t now_ms(void) /* ms desde o init, como o timer do Vita */
{
    uint64_t t = now_ms_raw();
    return t >= g_start_ms ? t - g_start_ms : 0;
}

static uint64_t now_us(void)
{
    if (g_hooks.now_us)
        return g_hooks.now_us();
    return now_ms() * 1000u;
}

/* ---- timer virtual do guest (leve5, bug de fisica do wall-jump) ----
 * O loop do jogo mira frame de 16 ms: le s3eTimerGetMs, trabalha,
 * chama s3eDeviceYield(16 - decorrido) e usa o dt entre leituras
 * na fisica/animacao (medido no host: yield = 16 - trabalho).
 * No console o trabalho passa de 16 ms nas fases pesadas
 * (17-31 ms/fr no log da leve4), o yield vira 0 e o dt real
 * estoura p/ 20-30+ ms: o passo de fisica fica 1,3-1,9x o
 * projetado e trechos de wall-jump (quicar de parede em parede)
 * quebram -- o personagem sobe direto em vez de quicar.
 * Correcao na camada do port: o relogio que o GUEST ve
 * (s3eTimerGetMs/UST + timers one-shot) avanca exatamente
 * 16 ms por frame apresentado: o yield avanca o pedido
 * (teto 100 ms, igual ao sono real) e o eglSwapBuffers completa
 * o que faltar p/ 16 ms desde o swap anterior. yield(0) avanca
 * 1 ms p/ loop de espera por deadline nao travar (o swap
 * compensa, o total do frame continua 16 ms).
 * O pacing real e o present nao mudam: frame leve
 * continua paceado a 16 ms reais como antes (o sono do
 * yield e recalculado no relogio real, ver device_yield); frame pesado roda em camera
 * lenta proporcional (40 fps reais = jogo a 64% da velocidade)
 * em vez de fisica quebrada. Relogio real segue valendo p/
 * perfil/log, som, video e UTC (now_ms/now_us intocados).
 * Desligar p/ A/B no host: VECTOR360_REAL_TIMER=1. */
#define VT_FRAME_MS 16u
static uint64_t g_vt_ms;          /* relogio virtual do guest */
static uint32_t g_vt_since_swap;  /* avanco desde o ultimo swap */
/* leve5 integracao: virtual SO na corrida. No host, virtual desde o
 * boot travou o menu (taps ignorados, menu_ready nunca) -- menus e
 * loading seguem no relogio real da leve4 aprovada; ao detectar a
 * corrida sincroniza vt=real e dt vira 16ms/frame na fase. */
static int g_vt_active;
/* leve9: trava de 30 do Techpark (leve8) REMOVIDA -- Hent rejeitou
 * ("ficou uma bosta, focar no 60"). Log leve8: trabalho GAME
 * 14,5-15,3 ms/fr mas pacing somava ~17 ms/fr = 30 fps na pratica.
 * Agora todo o jogo: dt virtual 16 ms, pacing so LIMITA em
 * 16,67 ms, nunca adiciona frame inteiro. */
static int g_techpark30; /* fase atual e TECHPARK_* (so p/ log) */
static int g_paused;     /* leve6: pausa aberta pelo Start/Y */
static uint32_t vt_frame_ms(void) { return VT_FRAME_MS; }
static uint32_t pace_period_us(void) { return 16667u; }
/* leve6: orcamento de sono do yield. O guest chama yield(16) no
 * INICIO do frame (antes do update/desenho): com o timer virtual o
 * pedido e sempre ~16 ms e o recalc antigo (16 - decorrido desde o
 * swap) dormia ~16 ms reais + trabalho = frame de 25 ms no console
 * (log leve5: yield 4800 ms/300 frames, cpu so 9 ms). Correcao:
 * sono total por frame limitado a 16,7 ms - trabalho real do frame
 * anterior (sem sono). dt virtual continua 16 ms p/ fisica. */
static uint64_t g_prev_work_us;   /* trabalho real/frame sem sono (EMA) */
static uint64_t g_slept_frame_us; /* sono real desde o ultimo swap */
static uint32_t g_yield_calls_frame;
static uint64_t g_prev_present_us; /* espera de vblank/frame (EMA) */
static int vt_enabled(void)
{
#if defined(__XSDK__)
    return g_vt_active;
#else
    static int en = -1;
    if (en < 0)
        en = !getenv("VECTOR360_REAL_TIMER");
    return en && g_vt_active;
#endif
}
static uint64_t guest_timer_ms(void)
{
    return vt_enabled() ? g_vt_ms : now_ms();
}
static void vt_advance(uint32_t ms)
{
    if (!vt_enabled() || !ms)
        return;
    g_vt_ms += ms;
    g_vt_since_swap += ms;
}
/* Fim do swap: completa o frame virtual p/ 16 ms (32 no Techpark). */
static void vt_frame_done(void)
{
    if (!vt_enabled())
        return;
    uint32_t target = vt_frame_ms();
    if (g_vt_since_swap < target)
        g_vt_ms += target - g_vt_since_swap;
    g_vt_since_swap = 0;
}

/* Perfil por frame (teste7): trabalho CPU ate o swap, tempo dentro
 * dos handlers GL, present e pior frame; log a cada 300 frames. */
static uint64_t g_prof_frame_start_us, g_prof_gl_us, g_prof_work_sum,
    g_prof_gl_sum, g_prof_present_sum, g_prof_worst_us;
static uint32_t g_prof_frames, g_prof_imports_start;
/* Percentis do trabalho por frame (janela de 300) + contadores de
 * sono: yield do jogo e pacing nosso nao podem somar (engasgo/45fps). */
static uint32_t g_prof_work_us[300];
static uint64_t g_prof_yield_nap_ms, g_prof_pacing_ms;
static uint64_t g_prof_yield_real_us; /* sono real medido (overshoot) */
static uint32_t g_prof_yield_calls, g_prof_spikes;
static uint64_t g_yield_nap_total_ms, g_pacing_total_ms;
static uint32_t g_yield_calls_total;

static void sleep_ms(uint32_t ms)
{
    if (ms && g_hooks.sleep_ms)
        g_hooks.sleep_ms(ms);
}

/* ---------------- memoria guest ---------------- */

/* Enderecos sinteticos (>= 0x4E000000) nunca sao dereferenciados. */
static int guest_ok(uint32_t ptr, uint32_t len)
{
    return recomp_mem && ptr >= 0x1000u && ptr < S3E360_THREAD_BASE &&
           len <= S3E360_THREAD_BASE - ptr;
}

static uint8_t *guest_ptr(uint32_t ptr)
{
    return recomp_mem + ptr;
}

static uint32_t guest_rd32(uint32_t ptr)
{
    if (!guest_ok(ptr, 4))
        return 0;
#if defined(__PPC__) || defined(__powerpc__)
    if ((ptr & 3u) == 0) /* lwbrx: 1 instrucao em vez de 4 loads+shifts */
        return __builtin_bswap32(*(const uint32_t *)guest_ptr(ptr));
#endif
    return RD32(ptr);
}

static void guest_wr32(uint32_t ptr, uint32_t v)
{
    if (!guest_ok(ptr, 4))
        return;
#if defined(__PPC__) || defined(__powerpc__)
    if ((ptr & 3u) == 0) { /* stwbrx */
        *(uint32_t *)guest_ptr(ptr) = __builtin_bswap32(v);
        return;
    }
#endif
    WR32(ptr, v);
}

/* Copia string guest -> host (truncada). Retorna 0 se ptr invalido. */
static int guest_read_str(uint32_t ptr, char *out, size_t cap)
{
    if (!cap)
        return 0;
    out[0] = 0;
    if (!guest_ok(ptr, 1))
        return 0;
    size_t i = 0;
    while (i + 1 < cap) {
        uint8_t ch = guest_ptr(ptr)[i];
        out[i] = (char)ch;
        if (!ch)
            return 1;
        i++;
        if (!guest_ok(ptr + (uint32_t)i, 1))
            break;
    }
    out[i] = 0;
    return 1;
}

static void guest_write_str(uint32_t ptr, const char *s, size_t cap)
{
    if (!guest_ok(ptr, 1) || !cap)
        return;
    size_t n = strlen(s);
    if (n >= cap)
        n = cap - 1;
    if (!guest_ok(ptr, (uint32_t)n + 1))
        return;
    memcpy(guest_ptr(ptr), s, n);
    guest_ptr(ptr)[n] = 0;
}

/* String fixa guest (DeviceGetString, glGetString, eglQueryString...):
 * slots rotativos na reserva, p/ ponteiros simultaneos nao colidirem. */
static uint32_t guest_fixed_str(const char *s)
{
    if (!g_heap_start || !guest_ok(g_heap_start, STR_AREA_SIZE))
        return 0;
    uint32_t slot = g_heap_start + (uint32_t)g_str_slot_next * STR_SLOT_SIZE;
    g_str_slot_next = (g_str_slot_next + 1) & (STR_SLOTS - 1);
    guest_write_str(slot, s, STR_SLOT_SIZE);
    return slot;
}

/* ---------------- heap guest ---------------- */
/* Blocos implicitos com header LE de 16 B na memoria guest:
 * {u32 total (multiplo de 16, inclui header), u32 livre, u32 magic,
 *  u32 pedido}. Payload alinhado a 16. First-fit + split + coalesce. */

#define HEAP_MAGIC 0x53334548u /* "S3EH" */
#define HEAP_HDR 16u

/* oficial1.1: blk sempre validado dentro do heap nos caminhos
 * quentes; RD32 direto (lwbrx) sem guest_ok por leitura. */
static uint32_t heap_block_total(uint32_t blk) { return RD32(blk); }
static int heap_block_free(uint32_t blk) { return RD32(blk + 4) != 0; }

static uint32_t g_heap_rover; /* next-fit: onde a busca continua */
static uint32_t g_malloc_calls, g_malloc_scan_blocks, g_free_calls;
/* leve4: rastreio de vazamento por chamador (LR guest do malloc).
 * Header+12 guarda o LR em vez do tamanho pedido (nao era lido).
 * Tabela host fixa; perfil loga heap usado/blocos vivos/top LRs. */
static uint32_t g_malloc_caller;
static int32_t g_heap_live_blocks;
#define CALLER_SLOTS 4096
static struct { uint32_t lr; int32_t blocks; int64_t bytes;
                int32_t prev_blocks; }
    g_caller_tab[CALLER_SLOTS];
static void caller_add(uint32_t lr, int32_t dblocks, int64_t dbytes)
{
    if (!lr)
        return;
    uint32_t h = (lr * 2654435761u >> 18) & (CALLER_SLOTS - 1);
    for (int i = 0; i < 64; i++) {
        uint32_t j = (h + (uint32_t)i) & (CALLER_SLOTS - 1);
        if (!g_caller_tab[j].lr || g_caller_tab[j].lr == lr) {
            g_caller_tab[j].lr = lr;
            g_caller_tab[j].blocks += dblocks;
            g_caller_tab[j].bytes += dbytes;
            return;
        }
    }
}
/* Free lists host por classe de tamanho. Ponteiros ficam no host
 * (bins no guest ja foram corrompidos por use-after-free do jogo);
 * cada reuso valida magic/livre/total no header guest. Entradas
 * obsoletas (bloco coalescido/alocado/duplicada) sao descartadas
 * nessa validacao -- headers absorvidos no coalesce sao envenenados
 * (magic=0) p/ nenhuma entrada velha parecer valida. Antes cada
 * push/free varria TODAS as listas p/ invalidar (2,75M entradas
 * examinadas no boot, medido) e o take varria a classe inteira
 * validando header guest de cada candidato. Sem as listas o
 * next-fit varria milhoes de blocos guest (scan medido no perfil:
 * ate 52M blocos numa janela de loading, engasgo na fase). */
#define HEAP_BUCKETS 9
#define HEAP_BUCKET_MAX 2048
static struct { uint32_t blk, total; } g_heap_free[HEAP_BUCKETS][HEAP_BUCKET_MAX];
static int g_heap_free_n[HEAP_BUCKETS];
static int heap_bucket(uint32_t total)
{
    static const uint32_t lim[HEAP_BUCKETS - 1] = {
        64, 128, 256, 512, 1024, 2048, 4096, 8192
    };
    for (int i = 0; i < HEAP_BUCKETS - 1; i++)
        if (total <= lim[i])
            return i;
    return HEAP_BUCKETS - 1;
}
static int g_heap_free_rot[HEAP_BUCKETS]; /* sobrescrita rotativa */
/* oficial1.1: cache de tamanho exato -- o churn da fase libera e
 * realoca os mesmos tamanhos centenas de vezes/fr; heap_free_take
 * varria ate 128 entradas/bucket. Ultimo bloco livre por total
 * (hash), validado no header antes de usar (entrada obsoleta por
 * coalesce/reuso e descartada na validacao). */
#define HEAP_EXACT_SIZE 2048
static struct { uint32_t blk, total; } g_heap_exact[HEAP_EXACT_SIZE];
static uint32_t heap_exact_slot(uint32_t total)
{
    return ((total >> 4) * 2654435761u) >> (32 - 11);
}
/* Maior bloco livre conhecido: a entrada do resto gigante pode ser
 * sobrescrita na rotacao do bucket no churn do boot e o malloc de
 * atlas falhava com dezenas de MB livres (leve2). Este atalho e
 * validado no header guest antes de usar. */
static uint32_t g_heap_largest_blk, g_heap_largest_total;
static void heap_free_push(uint32_t blk, uint32_t total)
{
    if (total <= 65536u) {
        uint32_t s = heap_exact_slot(total);
        g_heap_exact[s].blk = blk;
        g_heap_exact[s].total = total;
    }
    if (total >= g_heap_largest_total) {
        g_heap_largest_blk = blk;
        g_heap_largest_total = total;
    }
    int b = heap_bucket(total);
    int i;
    if (g_heap_free_n[b] < HEAP_BUCKET_MAX) {
        i = g_heap_free_n[b]++;
    } else {
        /* Cheia: sobrescreve em rotacao (o bloco esquecido continua
         * achavel pelo next-fit). Antes era memmove de 511 entradas
         * a cada push com a lista cheia. */
        LP_INC(g_lp_heap_push_full);
        i = g_heap_free_rot[b];
        g_heap_free_rot[b] = (i + 1) & (HEAP_BUCKET_MAX - 1);
    }
    g_heap_free[b][i].blk = blk;
    g_heap_free[b][i].total = total;
}
/* Acha bloco livre >= need nas listas host. LIFO dentro da classe
 * (o churn do loading libera e realoca os mesmos tamanhos; o mais
 * recente costuma servir de cara e esta quente no cache) e so o
 * escolhido e validado no header guest; obsoleto e descartado e a
 * busca continua. Na classe maior (>8 KB) varre os 64 mais recentes
 * procurando o menor que caiba, p/ nao fatiar bloco grande a toa. */
static uint32_t heap_free_take(uint32_t need, uint32_t *total_out,
                               int allow_big)
{
    for (int b = heap_bucket(need); b < HEAP_BUCKETS; b++) {
        for (;;) {
            int best = -1;
            int lo = 0;
            /* Leve2 (bug grafico fase 4): pedido pequeno NAO fatia
             * bloco grande -- era o que fragmentava o heap ate o
             * malloc de atlas (9,4 MB) falhar com ~20 MB livres.
             * Bloco grande so serve pedido pequeno se nao passar de
             * need+64 KB; senao fica guardado p/ atlas/surface e o
             * next-fit procura buraco do tamanho certo. P/ pedido
             * grande, best-fit na lista inteira (sem janela de 64). */
            uint32_t cap = (need <= 8192u && !allow_big)
                           ? need + 1048576u : 0xFFFFFFFFu;
            /* leve7: teto de scan por bucket p/ pedido pequeno --
             * varrer 2048 entradas a cada malloc (666/fr na fase
             * pesada) custava mais que o next-fit achar o buraco.
             * Pedido grande mantem best-fit inteiro. */
            if (need <= 8192u && g_heap_free_n[b] - lo > 128)
                lo = g_heap_free_n[b] - 128;
            for (int i = g_heap_free_n[b] - 1; i >= lo; i--) {
                LP_INC(g_lp_heap_take_scan);
                uint32_t total = g_heap_free[b][i].total;
                if (total < need || total > cap)
                    continue;
                if (total == need || b < HEAP_BUCKETS - 1) {
                    best = i; /* LIFO: primeiro que caiba na classe */
                    break;
                }
                if (best < 0 || total < g_heap_free[b][best].total)
                    best = i;
            }
            if (best < 0)
                break;
            uint32_t blk = g_heap_free[b][best].blk;
            uint32_t total = g_heap_free[b][best].total;
            g_heap_free[b][best] = g_heap_free[b][--g_heap_free_n[b]];
            if (blk >= g_heap_lo && blk + total <= g_heap_hi &&
                guest_rd32(blk + 8) == HEAP_MAGIC &&
                heap_block_free(blk) && heap_block_total(blk) == total) {
                *total_out = total;
                LP_INC(g_lp_heap_take_hit);
                return blk;
            }
            /* entrada obsoleta: descartada, continua procurando */
        }
    }
    LP_INC(g_lp_heap_take_miss);
    return 0;
}

static void heap_block_set(uint32_t blk, uint32_t total, int is_free,
                           uint32_t asked)
{
    /* leve5: blk sempre dentro do heap (validado no malloc/free);
     * WR32 direto sem guest_ok por campo no caminho quente. */
    WR32(blk, total);
    WR32(blk + 4, is_free ? 1u : 0u);
    WR32(blk + 8, HEAP_MAGIC);
    WR32(blk + 12, asked);
    /* Boundary tag: total tambem no fim do bloco, p/ achar o vizinho
     * anterior em O(1) no free. Fica depois do payload pedido (o
     * need do malloc reserva esses 4 bytes). */
    if (total >= HEAP_HDR + 16u)
        WR32(blk + total - 4u, total);
}

static void heap_init(void)
{
    g_mem_used = 0;
    memset(g_heap_free_n, 0, sizeof g_heap_free_n);
    memset(g_heap_free_rot, 0, sizeof g_heap_free_rot);
    memset(g_heap_exact, 0, sizeof g_heap_exact);
    g_heap_largest_blk = 0;
    g_heap_largest_total = 0;
    g_heap_rover = g_heap_lo;
    if (g_heap_hi > g_heap_lo + HEAP_HDR) {
        heap_block_set(g_heap_lo, g_heap_hi - g_heap_lo, 1, 0);
        heap_free_push(g_heap_lo, g_heap_hi - g_heap_lo);
    }
}

static void heap_stats(uint32_t *free_bytes, uint32_t *largest);
/* Aloca need de um bloco livre total. Se o bloco e muito maior que o
 * pedido, aloca do FIM e o resto continua livre e contiguo na
 * frente (leve2): fatiar da frente intercalava alocacoes pequenas
 * longevas no meio dos blocos grandes e fragmentava o heap ate o
 * malloc de atlas de 9,4 MB falhar na fase 4 com ~20 MB livres.
 * Do fim, o churn libera e coalesce de volta com o resto. */
static uint32_t heap_alloc_from(uint32_t blk, uint32_t total,
                                uint32_t need, uint32_t size)
{
    (void)size;
    /* leve9: rastreio por chamador amostrado 1/8 -- caller_add
     * (hash+probe) rodava em todo malloc/free, ~1200/fr na fase.
     * Nao amostrado grava LR 0 no header e o free vira no-op no
     * rastreio (equilibrio mantido); log de crescimento vira
     * amostra proporcional. */
    {
        static uint32_t sample_n;
        if ((++sample_n & 7u) != 0)
            g_malloc_caller = 0;
    }
    /* leve7: o atalho do maior bloco ficava obsoleto no primeiro
     * split dele (total gravado nao batia mais com o resto) e nunca
     * mais servia -- malloc de 1,1 MB falhou com bloco livre de
     * 71,6 MB no log da leve6. Se o bloco alocado era o maior
     * conhecido, o maior passa a ser o resto do split (ou nenhum). */
    if (blk == g_heap_largest_blk) {
        if (total - need >= HEAP_HDR + 16u) {
            /* resto fica na frente (split do fim) ou atras (split
             * da frente), igual ao split logo abaixo */
            g_heap_largest_blk = total > need + 65536u ? blk : blk + need;
            g_heap_largest_total = total - need;
        } else {
            g_heap_largest_blk = 0;
            g_heap_largest_total = 0;
        }
    }
    if (total - need >= HEAP_HDR + 16u) {
        if (total > need + 65536u) {
            heap_block_set(blk, total - need, 1, 0);
            heap_free_push(blk, total - need);
            g_heap_rover = blk;
            heap_block_set(blk + total - need, need, 0, g_malloc_caller);
            g_mem_used += need;
            g_heap_live_blocks++;
            caller_add(g_malloc_caller, 1, need);
            return blk + total - need + HEAP_HDR;
        }
        heap_block_set(blk + need, total - need, 1, 0);
        heap_free_push(blk + need, total - need);
        g_heap_rover = blk + need;
        total = need;
    }
    heap_block_set(blk, total, 0, g_malloc_caller);
    g_mem_used += total;
    g_heap_live_blocks++;
    caller_add(g_malloc_caller, 1, total);
    return blk + HEAP_HDR;
}
static uint32_t guest_malloc(uint32_t size)
{
    g_malloc_calls++;
#ifdef S3E360_LOAD_PROFILE
    g_lp_malloc_hist[size <= 16 ? 0 : size <= 32 ? 1 : size <= 64 ? 2 :
                     size <= 128 ? 3 : size <= 256 ? 4 : size <= 1024 ? 5 :
                     size <= 8192 ? 6 : 7]++;
#endif
    if (!g_heap_lo || g_heap_hi <= g_heap_lo)
        return 0;
    uint32_t need = size ? size : 1;
    if (need > g_heap_hi - g_heap_lo)
        return 0;
    /* +header +boundary tag; payload utilizavel >= size. */
    need = (need + HEAP_HDR + 4u + 15u) & ~15u;
    if (need <= 65536u) { /* cache exato O(1) */
        uint32_t s = heap_exact_slot(need);
        uint32_t blk = g_heap_exact[s].blk;
        if (g_heap_exact[s].total == need && blk >= g_heap_lo &&
            blk + need <= g_heap_hi && RD32(blk + 8) == HEAP_MAGIC &&
            RD32(blk + 4) != 0 && RD32(blk) == need) {
            g_heap_exact[s].blk = 0;
            g_heap_exact[s].total = 0;
            return heap_alloc_from(blk, need, need, size);
        }
    }
    {
        uint32_t total = 0;
        uint32_t blk = heap_free_take(need, &total, 1);
        if (blk)
            return heap_alloc_from(blk, total, need, size);
    }
    /* Next-fit a partir do rover (com volta): no churn de loading o
     * buraco recem-liberado fica perto, em vez de varrer desde o
     * inicio a cada malloc. */
    uint32_t start = g_heap_rover;
    if (start < g_heap_lo || start + HEAP_HDR > g_heap_hi ||
        guest_rd32(start + 8) != HEAP_MAGIC)
        start = g_heap_lo;
    uint32_t blk = start;
    uint32_t big_fallback = 0, big_fallback_total = 0;
    uint32_t scan_budget = 8192;
    uint32_t scan_left = 4096; /* teto total: sem ele, miss na lista
                                 * virava varredura de milhoes de blocos */
    for (int pass = 0; pass < 2 && scan_left > 0; pass++) {
        uint32_t stop = pass == 0 ? g_heap_hi : start;
        while (blk + HEAP_HDR <= stop && scan_left > 0) {
            g_malloc_scan_blocks++;
            if (scan_left > 0)
                scan_left--;
            if (big_fallback && scan_budget > 0)
                scan_budget--;
            uint32_t total = heap_block_total(blk);
            if (total < HEAP_HDR + 16u || (total & 15u) ||
                blk + total > g_heap_hi)
                break; /* heap corrompido pelo guest: para de andar */
            if (heap_block_free(blk) && total >= need)
                return heap_alloc_from(blk, total, need, size);
            blk += total;
        }
        blk = g_heap_lo;
    }
    {
        uint32_t total = 0;
        uint32_t blk2 = heap_free_take(need, &total, 1);
        if (blk2)
            return heap_alloc_from(blk2, total, need, size);
    }
    if (big_fallback &&
        guest_rd32(big_fallback + 8) == HEAP_MAGIC &&
        heap_block_free(big_fallback) &&
        heap_block_total(big_fallback) == big_fallback_total) {
        return heap_alloc_from(big_fallback, big_fallback_total,
                               need, size);
    }
    if (g_heap_largest_total >= need &&
        g_heap_largest_blk >= g_heap_lo &&
        g_heap_largest_blk + g_heap_largest_total <= g_heap_hi &&
        guest_rd32(g_heap_largest_blk + 8) == HEAP_MAGIC &&
        heap_block_free(g_heap_largest_blk) &&
        heap_block_total(g_heap_largest_blk) == g_heap_largest_total) {
        uint32_t blk3 = g_heap_largest_blk;
        uint32_t total3 = g_heap_largest_total;
        g_heap_largest_blk = 0;
        g_heap_largest_total = 0;
        return heap_alloc_from(blk3, total3, need, size);
    }
    /* leve7: reserva final -- varredura completa best-fit. So roda
     * quando tudo acima falhou (raro: atlas/menu), entao o custo de
     * andar os blocos vivos uma vez e nada perto de recusar um
     * pedido com bloco livre suficiente (leve6: 1,1 MB recusado com
     * maior bloco de 71,6 MB; a lista grande tinha perdido a entrada
     * do bloco gigante na rotacao e o next-fit tem teto de 4096
     * blocos, que com 300 mil vivos nunca chega nele). */
    {
        uint32_t blk4 = g_heap_lo, best_blk = 0, best_total = 0;
        while (blk4 + HEAP_HDR <= g_heap_hi) {
            uint32_t total = heap_block_total(blk4);
            if (total < HEAP_HDR + 16u || (total & 15u) ||
                blk4 + total > g_heap_hi)
                break; /* heap corrompido: para de andar */
            if (heap_block_free(blk4) && total >= need &&
                (!best_blk || total < best_total)) {
                best_blk = blk4;
                best_total = total;
                if (total == need)
                    break;
            }
            blk4 += total;
        }
        if (best_blk) {
            slog("s3e360: malloc de %u achado na varredura completa "
                 "(bloco %u em 0x%08X)", size, best_total, best_blk);
            return heap_alloc_from(best_blk, best_total, need, size);
        }
    }
    {
        uint32_t fb = 0, lg = 0;
        heap_stats(&fb, &lg);
        uint32_t maior_lista = 0;
        for (int i = 0; i < g_heap_free_n[HEAP_BUCKETS - 1]; i++)
            if (g_heap_free[HEAP_BUCKETS - 1][i].total > maior_lista)
                maior_lista = g_heap_free[HEAP_BUCKETS - 1][i].total;
        slog("s3e360: malloc guest de %u bytes falhou (usado %u de %u, "
             "livre %u, maior bloco %u, lista grande n=%d maior=%u "
             "rover=0x%08X)",
             size, g_mem_used, g_heap_hi - g_heap_lo, fb, lg,
             g_heap_free_n[HEAP_BUCKETS - 1], maior_lista, g_heap_rover);
    }
    return 0;
}

static int heap_block_of(uint32_t payload, uint32_t *blk_out)
{
    if (!payload || payload < g_heap_lo + HEAP_HDR || payload >= g_heap_hi)
        return 0;
    uint32_t blk = payload - HEAP_HDR;
    if (guest_rd32(blk + 8) != HEAP_MAGIC || heap_block_free(blk))
        return 0;
    *blk_out = blk;
    return 1;
}

static void guest_free(uint32_t payload)
{
    g_free_calls++;
    if (!payload)
        return;
    uint32_t blk;
    if (!heap_block_of(payload, &blk)) {
        slog("s3e360: free guest de ponteiro invalido 0x%08X ignorado",
             payload);
        return;
    }
    uint32_t total = heap_block_total(blk);
    caller_add(guest_rd32(blk + 12), -1, -(int64_t)total);
    if (g_heap_live_blocks > 0)
        g_heap_live_blocks--;
    if (g_mem_used >= total)
        g_mem_used -= total;
    else
        g_mem_used = 0;
    /* Coalesce O(1) com os vizinhos via boundary tags. Antes isto
     * varria a lista implicita INTEIRA a cada free: com milhares de
     * blocos vivos no loading virava O(n^2) e o console parecia
     * travado na tela da logo (teste4, 252 mil imports/3 frames). */
    uint32_t next = blk + total;
    if (next + HEAP_HDR <= g_heap_hi &&
        guest_rd32(next + 8) == HEAP_MAGIC &&
        heap_block_free(next)) {
        uint32_t nt = heap_block_total(next);
        if (nt >= HEAP_HDR + 16u && !(nt & 15u) && next + nt <= g_heap_hi) {
            total += nt;
            /* Envenena o header absorvido: entradas velhas das free
             * lists apontando p/ ele nao podem parecer validas. */
            guest_wr32(next + 8, 0);
        }
    }
    if (blk > g_heap_lo + HEAP_HDR) {
        uint32_t pt = guest_rd32(blk - 4u); /* boundary tag anterior */
        if (pt >= HEAP_HDR + 16u && !(pt & 15u) && pt <= blk - g_heap_lo) {
            uint32_t prev = blk - pt;
            if (guest_rd32(prev + 8) == HEAP_MAGIC &&
                heap_block_free(prev) && heap_block_total(prev) == pt) {
                guest_wr32(blk + 8, 0); /* header absorvido */
                blk = prev;
                total += pt;
            }
        }
    }
    heap_block_set(blk, total, 1, 0);
    heap_free_push(blk, total);
    g_heap_rover = blk; /* proximo malloc acha este buraco de cara */
}

static uint32_t guest_realloc(uint32_t payload, uint32_t size)
{
    if (!payload)
        return guest_malloc(size);
    if (!size) {
        guest_free(payload);
        return 0;
    }
    uint32_t blk;
    if (!heap_block_of(payload, &blk)) {
        slog("s3e360: realloc guest de ponteiro invalido 0x%08X", payload);
        return 0;
    }
    uint32_t cap = heap_block_total(blk) - HEAP_HDR - 4u;
    if (size <= cap)
        return payload; /* header+12 = LR do malloc original */
    uint32_t np = guest_malloc(size);
    if (!np)
        return 0;
    memcpy(guest_ptr(np), guest_ptr(payload), cap);
    guest_free(payload);
    return np;
}

static void heap_stats(uint32_t *free_bytes, uint32_t *largest)
{
    uint32_t fb = 0, lg = 0, blk = g_heap_lo;
    while (g_heap_lo && blk + HEAP_HDR <= g_heap_hi) {
        uint32_t total = heap_block_total(blk);
        if (total < HEAP_HDR + 16u || (total & 15u) || blk + total > g_heap_hi)
            break;
        if (heap_block_free(blk)) {
            fb += total - HEAP_HDR;
            if (total - HEAP_HDR > lg)
                lg = total - HEAP_HDR;
        }
        blk += total;
    }
    *free_bytes = fb;
    *largest = lg;
}

/* leve7: prova do alocador no cenario do crash da leve6 -- heap
 * com ~300 mil blocos pequenos vivos, lista grande cheia de
 * entradas pequenas e pedido de 1,3 MB com dezenas de MB livres
 * num bloco gigante. Roda so com VECTOR360_HEAP_TEST=1 (host);
 * no fim reinicia o heap limpo p/ o jogo. */
static void heap_selftest(void)
{
    enum { N = 300000 };
    static uint32_t ptrs[N];
    int ok = 1;
    for (int i = 0; i < N; i++) {
        ptrs[i] = guest_malloc(96);
        if (!ptrs[i]) { ok = 0; break; }
    }
    /* churn: libera e realoca metade p/ encher as free lists */
    for (int i = 0; i < N; i += 2)
        guest_free(ptrs[i]);
    for (int i = 0; i < N; i += 2) {
        ptrs[i] = guest_malloc(64);
        if (!ptrs[i]) { ok = 0; break; }
    }
    uint32_t fb = 0, lg = 0;
    heap_stats(&fb, &lg);
    uint32_t big = guest_malloc(1328640u);
    slog("s3e360: heap selftest blocos vivos %d livre %u maior %u "
         "malloc 1328640 -> 0x%08X %s",
         g_heap_live_blocks, fb, lg, big,
         (ok && big) ? "PASS" : "FAIL");
    heap_init();
    g_heap_live_blocks = 0;
    memset(g_caller_tab, 0, sizeof g_caller_tab);
}

/* ---------------- config ICF ---------------- */
/* Parser adaptado do s3e_config.c do Vita, DispAreaQ com 1280*720.
 * {} reseta condicoes; {OS=ANDROID} {ID=ANY} {CLASS=ANY}
 * {RUNTIME=ART} verdadeiros; {... DispAreaQ>N} compara com a area;
 * qualquer outra condicao e falsa. [Grupo] Chave=Valor, '#' comenta
 * fora de aspas, busca sem diferenciar caixa, ultimo valor vence. */

#define CONFIG_MAX 512
static struct {
    char *group, *key, *value;
} g_config[CONFIG_MAX];
static int g_config_n;

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = 0;
    return s;
}

static void lower_str(char *s)
{
    for (; *s; s++)
        *s = (char)tolower((unsigned char)*s);
}

enum { C_OS, C_ID, C_CLASS, C_RUNTIME, C_EXPR, C_OTHER, C_COUNT };

static void config_eval(char *c, int *cond)
{
    c = trim(c);
    if (!*c) {
        for (int i = 0; i < C_COUNT; i++)
            cond[i] = 1;
    } else if (strncmp(c, "OS=", 3) == 0) {
        cond[C_OS] = strcmp(trim(c + 3), "ANDROID") == 0;
    } else if (strncmp(c, "ID=", 3) == 0) {
        cond[C_ID] = strcmp(trim(c + 3), "ANY") == 0;
    } else if (strncmp(c, "CLASS=", 6) == 0) {
        cond[C_CLASS] = strcmp(trim(c + 6), "ANY") == 0;
    } else if (strncmp(c, "RUNTIME=", 8) == 0) {
        cond[C_RUNTIME] = strcmp(trim(c + 8), "ART") == 0;
    } else if (strstr(c, "DispAreaQ") && strchr(c, '>')) {
        cond[C_EXPR] = (S3E360_SCREEN_W * S3E360_SCREEN_H) >
                       atoi(strchr(c, '>') + 1);
    } else {
        cond[C_OTHER] = 0;
    }
}

static void config_free(void)
{
    for (int i = 0; i < g_config_n; i++) {
        free(g_config[i].group);
        free(g_config[i].key);
        free(g_config[i].value);
    }
    g_config_n = 0;
}

static void config_init(const char *text, uint32_t len)
{
    config_free();
    if (!text || !len)
        return;
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf)
        return;
    memcpy(buf, text, len);
    buf[len] = 0;

    int cond[C_COUNT];
    for (int i = 0; i < C_COUNT; i++)
        cond[i] = 1;
    char group[128] = "s3e";

    /* strtok_r nao e portavel p/ todo libc; tokeniza na mao. */
    char *cursor = buf;
    while (cursor && *cursor) {
        char *line = cursor;
        char *nl = strpbrk(cursor, "\r\n");
        if (nl) {
            *nl = 0;
            cursor = nl + 1;
            while (*cursor == '\r' || *cursor == '\n')
                cursor++;
        } else {
            cursor = NULL;
        }
        line = trim(line);
        if (line[0] == '{' && strrchr(line, '}')) {
            *strrchr(line, '}') = 0;
            config_eval(line + 1, cond);
            continue;
        }
        int active = 1;
        for (int i = 0; i < C_COUNT; i++)
            active &= cond[i];
        if (!active)
            continue;
        int quoted = 0;
        for (char *p = line; *p; p++) {
            if (*p == '"')
                quoted = !quoted;
            if (*p == '#' && !quoted) {
                *p = 0;
                break;
            }
        }
        line = trim(line);
        size_t n = strlen(line);
        if (!n)
            continue;
        if (line[0] == '[' && line[n - 1] == ']') {
            line[n - 1] = 0;
            char *g = trim(line + 1);
            lower_str(g);
            snprintf(group, sizeof group, "%s", g);
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq || g_config_n >= CONFIG_MAX)
            continue;
        *eq = 0;
        char *key = trim(line), *value = trim(eq + 1);
        size_t vn = strlen(value);
        if (vn >= 2 && value[0] == '"' && value[vn - 1] == '"') {
            value[vn - 1] = 0;
            value++;
        }
        lower_str(key);
        int i;
        for (i = 0; i < g_config_n; i++)
            if (strcmp(g_config[i].group, group) == 0 &&
                strcmp(g_config[i].key, key) == 0)
                break;
        if (i == g_config_n) {
            g_config[i].group = dup_str(group);
            g_config[i].key = dup_str(key);
            g_config[i].value = NULL;
            if (!g_config[i].group || !g_config[i].key) {
                free(g_config[i].group);
                free(g_config[i].key);
                continue;
            }
            g_config_n++;
        }
        free(g_config[i].value);
        g_config[i].value = dup_str(value);
    }
    free(buf);
    slog("s3e360: config ICF com %d entradas", g_config_n);
}

static const char *config_get(const char *group, const char *key)
{
    for (int i = 0; i < g_config_n; i++)
        if (g_config[i].value && ci_equal(g_config[i].group, group) &&
            ci_equal(g_config[i].key, key))
            return g_config[i].value;
    return NULL;
}

/* ---------------- saida / limites ---------------- */

static void exit_longjmp(int reason)
{
    g_exit_reason = reason;
    if (g_running)
        longjmp(g_exit_jmp, 1);
}

/* Back e orcamento de frames: checado em yield/swap (imports sao
 * checados no proprio dispatch, p/ parar no limite exato). */
static void check_limits(void)
{
    if (!g_running)
        return;
    if (g_hooks.input_held && (g_hooks.input_held() & S3E360_IN_BACK)) {
        slog("s3e360: Back apertado, saindo limpo");
        exit_longjmp(S3E360_EXIT_BACK);
    }
    if (g_run_max_frames &&
        s3e360_frames - g_run_start_frames >= g_run_max_frames) {
        slog("s3e360: orcamento de %u frames atingido", g_run_max_frames);
        exit_longjmp(S3E360_EXIT_BUDGET);
    }
}

void s3e360_request_stop(void)
{
    if (g_running) {
        slog("s3e360: request_stop, parando o run_entry");
        exit_longjmp(S3E360_EXIT_STOP);
    }
    slog("s3e360: request_stop sem run em andamento, ignorado");
}

/* ---------------- chamadas ao guest / callbacks ---------------- */

uint32_t s3e360_call_guest(uint32_t addr, uint32_t r0, uint32_t r1,
                           uint32_t r2, uint32_t r3)
{
    if (!addr)
        return 0;
    /* Endereco sintetico ou slot de import: despacha direto. */
    if (addr >= S3E360_THREAD_BASE || recomp_import_name(addr)) {
        Cpu c;
        memset(&c, 0, sizeof c);
        c.r[0] = r0;
        c.r[1] = r1;
        c.r[2] = r2;
        c.r[3] = r3;
        int depth = g_call_depth < g_cb_max_depth ? g_call_depth
                                                  : g_cb_max_depth - 1;
        c.r[13] = depth >= 0 ? g_cb_stack_base +
                                   (uint32_t)depth * g_cb_stack_size +
                                   g_cb_stack_size - 16u
                             : 0;
        if (s3e360_dispatch(&c, addr, NULL))
            return c.r[0];
        if (addr >= S3E360_THREAD_BASE) {
            slog("s3e360: call_guest p/ sintetico desconhecido 0x%08X", addr);
            return 0;
        }
        /* import_name existia mas dispatch recusou: cai p/ lookup */
    }
    GuestFn fn = recomp_lookup(addr);
    if (!fn) {
        slog("s3e360: call_guest 0x%08X nao resolve (sem funcao traduzida)",
             addr);
        return 0;
    }
    if (g_call_depth >= g_cb_max_depth) {
        slog("s3e360: profundidade de callback estourou (%d) em 0x%08X",
             g_call_depth, addr);
        return 0;
    }
    Cpu c;
    memset(&c, 0, sizeof c);
    c.r[0] = r0;
    c.r[1] = r1;
    c.r[2] = r2;
    c.r[3] = r3;
    c.r[13] = g_cb_stack_base +
              (uint32_t)g_call_depth * g_cb_stack_size + g_cb_stack_size -
              16u;
    c.r[13] &= ~15u;
    c.r[14] = 0; /* lr=0: bx lr vira return no C gerado */
    c.r[15] = addr;
    g_call_depth++;
    fn(&c);
    g_call_depth--;
    if (c.stop && g_running) {
        slog("s3e360: guest parou (stop) em callback 0x%08X", addr);
        exit_longjmp(S3E360_EXIT_STOP);
    }
    return c.r[0];
}

enum { CB_DEVICE, CB_SURFACE, CB_POINTER, CB_KEYBOARD, CB_GL, CB_VIDEO,
       CB_GROUPS };
#define CB_TYPES 16
#define CB_SLOTS 8
static struct {
    uint32_t fn, user;
} g_callbacks[CB_GROUPS][CB_TYPES][CB_SLOTS];

static int cb_register(int group, int32_t type, uint32_t fn, uint32_t user)
{
    if (type < 0 || type >= CB_TYPES || !fn)
        return S3E_ERR;
    for (int i = 0; i < CB_SLOTS; i++) {
        if (!g_callbacks[group][type][i].fn) {
            g_callbacks[group][type][i].fn = fn;
            g_callbacks[group][type][i].user = user;
            return S3E_OK;
        }
    }
    return S3E_ERR;
}

static int cb_unregister(int group, int32_t type, uint32_t fn)
{
    if (type < 0 || type >= CB_TYPES)
        return S3E_ERR;
    for (int i = 0; i < CB_SLOTS; i++) {
        if (g_callbacks[group][type][i].fn == fn) {
            g_callbacks[group][type][i].fn = 0;
            g_callbacks[group][type][i].user = 0;
            return S3E_OK;
        }
    }
    return S3E_ERR;
}

/* system_data ja e endereco guest (buffer de evento na reserva). */
static void cb_fire(int group, int32_t type, uint32_t system_data)
{
    if (type < 0 || type >= CB_TYPES)
        return;
    /* Snapshot: o callback pode registrar/desregistrar no meio. */
    uint32_t fns[CB_SLOTS], users[CB_SLOTS];
    for (int i = 0; i < CB_SLOTS; i++) {
        fns[i] = g_callbacks[group][type][i].fn;
        users[i] = g_callbacks[group][type][i].user;
    }
    for (int i = 0; i < CB_SLOTS; i++)
        if (fns[i])
            s3e360_call_guest(fns[i], system_data, users[i], 0, 0);
}

/* Buffer de evento guest por profundidade (pump aninhado nao pisa no
 * evento do pump de fora). */
static uint32_t event_buf(void)
{
    int depth = g_call_depth < EVENT_SLOTS ? g_call_depth : EVENT_SLOTS - 1;
    return g_heap_start + STR_AREA_SIZE + (uint32_t)depth * EVENT_SLOT_SIZE;
}

/* ---------------- timers one-shot ---------------- */

#define MAX_TIMERS 8
static struct {
    uint64_t due;
    uint32_t fn, user;
} g_timers[MAX_TIMERS];

static int timer_set(uint32_t ms, uint32_t fn, uint32_t user)
{
    if (!fn)
        return S3E_ERR;
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (!g_timers[i].fn) {
            g_timers[i].due = guest_timer_ms() + ms;
            g_timers[i].fn = fn;
            g_timers[i].user = user;
            return S3E_OK;
        }
    }
    return S3E_ERR;
}

static int timer_cancel(uint32_t fn, uint32_t user)
{
    for (int i = 0; i < MAX_TIMERS; i++) {
        if (g_timers[i].fn == fn && g_timers[i].user == user) {
            g_timers[i].fn = 0;
            return S3E_OK;
        }
    }
    return S3E_ERR;
}

static void timers_fire(void)
{
    /* Teto por pump: callback que re-registra timer de 0 ms nao trava
     * o frame; o resto dispara no pump seguinte. */
    for (int fired = 0; fired < 32; fired++) {
        uint64_t now = guest_timer_ms();
        int hit = -1;
        for (int i = 0; i < MAX_TIMERS; i++)
            if (g_timers[i].fn && now >= g_timers[i].due) {
                hit = i;
                break;
            }
        if (hit < 0)
            return;
        uint32_t fn = g_timers[hit].fn, user = g_timers[hit].user;
        g_timers[hit].fn = 0; /* one-shot */
        s3e360_call_guest(fn, 0, user, 0, 0);
    }
}

/* ---------------- input: swipes / toque / tecla back ---------------- */
/* Layouts de evento do s3e_input.c do Vita:
 *   pointer tipo 0: {int32 button, int32 pressed, int32 x, int32 y}
 *   pointer tipo 1: {int32 x, int32 y}
 *   keyboard tipo 0: {int32 key, int32 pressed} */

#define SWIPE_DIST 260
#define SWIPE_STEPS 4
enum { DIR_UP, DIR_DOWN, DIR_LEFT, DIR_RIGHT, DIR_TAP, DIR_NONE = -1 };
static const int g_dir_dx[4] = {0, 0, -1, 1};
static const int g_dir_dy[4] = {-1, 1, 0, 0};

static int g_ptr_x = S3E360_SCREEN_W / 2, g_ptr_y = S3E360_SCREEN_H / 2;
static uint32_t g_prev_held;
static int g_key_back_held;
static int g_gesture_dir = DIR_NONE, g_gesture_step;
static int g_gesture_queue[8], g_gesture_q_head, g_gesture_q_tail;

static void pointer_button(int pressed, int x, int y)
{
    g_ptr_x = x;
    g_ptr_y = y;
    uint32_t ev = event_buf();
    guest_wr32(ev + 0, 0);
    guest_wr32(ev + 4, (uint32_t)pressed);
    guest_wr32(ev + 8, (uint32_t)x);
    guest_wr32(ev + 12, (uint32_t)y);
    cb_fire(CB_POINTER, 0, ev);
}

static void pointer_motion(int x, int y)
{
    g_ptr_x = x;
    g_ptr_y = y;
    uint32_t ev = event_buf();
    guest_wr32(ev + 0, (uint32_t)x);
    guest_wr32(ev + 4, (uint32_t)y);
    cb_fire(CB_POINTER, 1, ev);
}

static void key_event(int code, int pressed)
{
    uint32_t ev = event_buf();
    guest_wr32(ev + 0, (uint32_t)code);
    guest_wr32(ev + 4, (uint32_t)pressed);
    cb_fire(CB_KEYBOARD, 0, ev);
}

static void gesture_queue_push(int dir)
{
    int next = (g_gesture_q_tail + 1) & 7;
    if (next == g_gesture_q_head)
        return; /* fila cheia: descarta o gesto mais novo */
    g_gesture_queue[g_gesture_q_tail] = dir;
    g_gesture_q_tail = next;
}

/* Um passo do gesto ativo por pump. Swipe: press, 4 motions, release.
 * Toque do A: press no centro, release no pump seguinte. */
static void gesture_frame(void)
{
    if (g_gesture_dir == DIR_NONE) {
        if (g_gesture_q_head == g_gesture_q_tail)
            return;
        g_gesture_dir = g_gesture_queue[g_gesture_q_head];
        g_gesture_q_head = (g_gesture_q_head + 1) & 7;
        g_gesture_step = 0;
    }
    if (g_gesture_dir == DIR_TAP) {
        if (g_gesture_step == 0)
            pointer_button(1, S3E360_SCREEN_W / 2, S3E360_SCREEN_H / 2);
        else {
            pointer_button(0, S3E360_SCREEN_W / 2, S3E360_SCREEN_H / 2);
            g_gesture_dir = DIR_NONE;
            return;
        }
        g_gesture_step++;
        return;
    }
    int dx = g_dir_dx[g_gesture_dir], dy = g_dir_dy[g_gesture_dir];
    int sx = S3E360_SCREEN_W / 2 - dx * SWIPE_DIST / 2;
    int sy = S3E360_SCREEN_H / 2 - dy * SWIPE_DIST / 2;
    if (g_gesture_step == 0) {
        pointer_button(1, sx, sy);
    } else if (g_gesture_step <= SWIPE_STEPS) {
        int t = SWIPE_DIST * g_gesture_step / SWIPE_STEPS;
        pointer_motion(sx + dx * t, sy + dy * t);
    } else {
        pointer_button(0, g_ptr_x, g_ptr_y);
        g_gesture_dir = DIR_NONE;
        return;
    }
    g_gesture_step++;
}

static void sound_update(void); /* definido na secao de som */

/* Fila de toques de debug (host): press num pump, release no seguinte. */
static int g_dbg_tap_x[16], g_dbg_tap_y[16], g_dbg_tap_head, g_dbg_tap_tail;
static int g_dbg_tap_held; /* press enviado, falta release */
void s3e360_debug_tap(int x, int y)
{
    int next = (g_dbg_tap_tail + 1) & 15;
    if (next == g_dbg_tap_head)
        return;
    g_dbg_tap_x[g_dbg_tap_tail] = x;
    g_dbg_tap_y[g_dbg_tap_tail] = y;
    g_dbg_tap_tail = next;
}
static void debug_tap_frame(void)
{
    if (g_dbg_tap_held) {
        pointer_button(0, g_ptr_x, g_ptr_y);
        g_dbg_tap_held = 0;
        return;
    }
    if (g_dbg_tap_head == g_dbg_tap_tail)
        return;
    int x = g_dbg_tap_x[g_dbg_tap_head], y = g_dbg_tap_y[g_dbg_tap_head];
    g_dbg_tap_head = (g_dbg_tap_head + 1) & 15;
    slog("s3e360: debug tap (%d,%d) frame %u", x, y, s3e360_frames);
    pointer_button(1, x, y);
    g_dbg_tap_held = 1;
}

/* ---------------- controles: cursor + gestos (leve3) ----------------
 * Pedido do Hent (2026-12-26): fora o sistema de foco/retangulos e a
 * maquina de telas (dessincronizava). Agora e direto, sem estado de
 * tela: analogico esquerdo move um cursor tipo mouse, A clica/arrasta
 * na posicao do cursor (toque p/ o jogo), B = tecla back generica,
 * D-pad = gestos na fase (cima pulo, baixo deslize, lados truques),
 * analogico direito rola a visao pros lados nos menus (arrasto) e
 * desloca a visao na fase, Start pausa, RT contador, Back sai.
 * Unica deteccao: "correndo" (gameplay) por imports/frame alto
 * sustentado -- so p/ esconder o cursor e liberar gestos; se errar,
 * nada dessincroniza: cursor continua clicando e B continua voltando. */
static int g_menu_ready, g_menu_ready_streak;
static uint32_t g_menu_ready_frame;
static uint32_t g_prev_import_calls;
static uint32_t g_extraido_served; /* arquivos servidos do extraido/ */
static void ramcache_preload_step(void); /* leve5, definido nos arquivos */
int s3e360_menu_ready(void) { return g_menu_ready; }
static int g_in_game;              /* corrida detectada (heuristica) */
/* g_paused declarado junto do timer virtual (leve8) */
static uint32_t g_restart_at_frame; /* leve6: Y agenda toque no reiniciar */
static int g_game_streak, g_menu_streak;
static uint32_t g_game_enter_frame;
static uint32_t g_last_imports_fr;
int s3e360_nav_state(void) { return g_in_game; } /* log do host */
static const char *mode_name(void)
{
    return !g_menu_ready ? "LOADING" : g_in_game ? "GAME" : "MENU";
}
static float g_cursor_x = S3E360_SCREEN_W / 2.0f;
static float g_cursor_y = S3E360_SCREEN_H / 2.0f;
static float g_cursor_vx, g_cursor_vy;
static int g_cursor_touch_held;    /* A segurado: toque/arrasto ativo */
static int g_cursor_clicked_once;  /* credito so ate o 1o clique */
static int g_rdrag_active, g_rdrag_x; /* arrasto do analogico direito */
void s3e360_debug_cursor(int x, int y)
{
    g_cursor_x = x < 0 ? 0 : x > S3E360_SCREEN_W - 1 ? S3E360_SCREEN_W - 1 : x;
    g_cursor_y = y < 0 ? 0 : y > S3E360_SCREEN_H - 1 ? S3E360_SCREEN_H - 1 : y;
    g_cursor_vx = g_cursor_vy = 0;
}
static float axis_curve(int v)
{
    float a = v / 1000.0f;
    if (a > -0.16f && a < 0.16f)
        return 0.0f;
    float s = a < 0 ? -1.0f : 1.0f;
    float m = (a * s - 0.16f) / 0.84f;
    if (m > 1.0f) m = 1.0f;
    return s * m * m * (0.35f + 0.65f * m); /* fino perto do centro */
}
/* leve8: retangulos dos botoes online removidos da interface
 * (menu principal, 1280x720): + comprar moedas, facebook,
 * twitter, GET FREE, MORE GAMES. So fora da corrida. */
static int offline_dead_zone(int x, int y)
{
    if (g_in_game)
        return 0;
    if (x > 1125 && x < 1225 && y > 10 && y < 120) return 1; /* + */
    if (x > 695 && x < 885 && y > 525 && y < 590) return 1;  /* fb */
    if (x > 900 && x < 1095 && y > 525 && y < 590) return 1; /* tw */
    if (x > 620 && x < 720 && y > 600 && y < 710) return 1;  /* free */
    if (x > 735 && x < 835 && y > 600 && y < 710) return 1;  /* games */
    return 0;
}
static void input_pump(void)
{
    uint32_t held = g_hooks.input_held ? g_hooks.input_held() : 0;
    uint32_t pressed = held & ~g_prev_held;
    uint32_t released = g_prev_held & ~held;
    g_prev_held = held;
    if (!g_menu_ready) {
        if (gl360_stat_draws >= 20) {
            if (++g_menu_ready_streak >= 10) {
                g_menu_ready = 1;
                g_menu_ready_frame = s3e360_frames;
                slog("s3e360: menu pronto (frame %u, extraido serviu %u arquivos)",
                     s3e360_frames, g_extraido_served);
            }
        } else
            g_menu_ready_streak = 0;
    }
    static uint32_t last_eval_frame;
    int new_frame = s3e360_frames != last_eval_frame;
    uint32_t imports_fr = s3e360_import_calls - g_prev_import_calls;
    if (new_frame) {
        last_eval_frame = s3e360_frames;
        g_prev_import_calls = s3e360_import_calls;
        g_last_imports_fr = imports_fr;
        /* Corrida: gameplay importa ~1500-2200/frame; menus ~300,
         * resultado/pausa baixos. Streaks evitam transicao virar estado. */
        if (g_menu_ready && imports_fr > 1000 &&
            gl360_stat_draws >= 20 && gl360_stat_draws <= 140) {
            if (++g_game_streak >= 20 && !g_in_game) {
                g_in_game = 1;
                g_vt_ms = now_ms();
                g_vt_since_swap = 0;
                g_vt_active = 1;
                g_game_enter_frame = s3e360_frames;
                slog("s3e360: corrida detectada (imports/fr %u) - cursor some, gestos vivos",
                     imports_fr);
            }
            g_menu_streak = 0;
        } else if (imports_fr < 650) {
            if (++g_menu_streak >= 90 && g_in_game) {
                g_in_game = 0;
                g_paused = 0;
                g_vt_active = 0;
                /* leve8: NAO limpa g_techpark30 aqui -- o loading
                 * da fase passa por "fora da corrida" depois de
                 * abrir o XML e apagaria o 30 antes da corrida.
                 * Menu/pausa ja ficam a 60 pelo gate vt/pausa;
                 * fase de outro capitulo zera ao registrar. */
                slog("s3e360: fora da corrida (imports/fr %u) - cursor volta",
                     imports_fr);
            }
            g_game_streak = 0;
        } else {
            g_game_streak = 0;
            g_menu_streak = 0;
        }
    }
    /* leve5: pre-carga RAM dos arquivos do pacote enquanto o usuario
     * esta nos menus (clique/fase acham em RAM, sem USB). */
    /* BETA1.1: pre-carga so 10s depois do menu pronto e 16KiB/fr:
     * no inicio ela disputava USB/CPU com o menu (20fps). */
    if (new_frame && g_menu_ready && !g_in_game &&
        s3e360_frames - g_menu_ready_frame > 180)
        ramcache_preload_step();
    /* Pre-carga de texturas: durante loading de fase (draws baixos
     * apos o menu) e nos primeiros ~900 frames da corrida, orcado
     * 4 ms/swap p/ nao virar engasgo (pedido: nada de 1a vez). */
    /* leve7: so 1x por frame (antes: a cada input_pump, ou seja a
     * cada yield do spin -- e a funcao sobe pelo menos 1 textura
     * por chamada, furando o orcamento varias vezes no mesmo frame). */
    if (new_frame && g_menu_ready && gl360_stat_draws < 20)
        gl360_preload_textures_budget(2);
    else if (new_frame && g_menu_ready && g_in_game && !g_paused &&
             s3e360_frames - g_game_enter_frame < 900)
        gl360_preload_textures_budget(1);

    /* Contador FPS (RT liga/desliga, desligado por padrao). */
    {
        static int fps_visible;
        static uint64_t fps_first_ms, fps_prev_ms;
        static uint64_t fps_ring[128];
        static int fps_ring_i, fps_ring_n;
        static uint32_t fps_worst_ring[300];
        static int fps_worst_i;
        if (pressed & S3E360_IN_RT) {
            fps_visible = !fps_visible;
            slog("s3e360: contador FPS %s (RT)",
                 fps_visible ? "ligado" : "desligado");
            if (!fps_visible)
                gl360_fps_overlay(0, 0, 0, 0);
        }
        if (new_frame) {
            uint64_t t = now_ms_raw();
            if (!fps_first_ms) {
                fps_first_ms = t;
                fps_prev_ms = t;
            }
            uint32_t period = (uint32_t)(t - fps_prev_ms);
            fps_prev_ms = t;
            fps_worst_ring[fps_worst_i] = period;
            fps_worst_i = (fps_worst_i + 1) % 300;
            fps_ring[fps_ring_i] = t;
            fps_ring_i = (fps_ring_i + 1) % 128;
            if (fps_ring_n < 128)
                fps_ring_n++;
            if (fps_visible) {
                int recent = 0;
                for (int i = 0; i < fps_ring_n; i++)
                    if (t - fps_ring[i] <= 500)
                        recent++;
                int fps_now = recent * 2;
                uint64_t elapsed = t - fps_first_ms;
                int fps_avg = elapsed > 0
                    ? (int)((uint64_t)s3e360_frames * 1000u / elapsed)
                    : fps_now;
                uint32_t worst = 0;
                for (int i = 0; i < 300; i++)
                    if (fps_worst_ring[i] > worst)
                        worst = fps_worst_ring[i];
                if (worst > 999)
                    worst = 999;
                gl360_fps_overlay(1, fps_now, fps_avg, (int)worst);
            }
        }
    }

    int lx = 0, ly = 0, rx = 0, ry = 0;
    if (g_hooks.input_axes)
        g_hooks.input_axes(&lx, &ly, &rx, &ry);
    if (g_restart_at_frame && s3e360_frames >= g_restart_at_frame) {
        g_restart_at_frame = 0;
        g_paused = 0;
        slog("s3e360: Y = reiniciar fase (toque no botao)");
        s3e360_debug_tap(1065, 645);
    }
    /* Pausa/dialogo: cursor sempre vivo, sem depender de draws nem
     * da deteccao de corrida (leve7). */
    int cursor_live = g_menu_ready && (!g_in_game || g_paused) &&
                      (gl360_stat_draws >= 12 || g_paused);
    /* Cursor: velocidade alvo pela curva, aceleracao suave, preso. */
    if (new_frame && cursor_live) {
        float tx = axis_curve(lx) * 950.0f;
        float ty = -axis_curve(ly) * 950.0f;
        g_cursor_vx += (tx - g_cursor_vx) * 0.35f;
        g_cursor_vy += (ty - g_cursor_vy) * 0.35f;
        g_cursor_x += g_cursor_vx / 60.0f;
        g_cursor_y += g_cursor_vy / 60.0f;
        if (g_cursor_x < 0) g_cursor_x = 0;
        if (g_cursor_x > S3E360_SCREEN_W - 28) g_cursor_x = S3E360_SCREEN_W - 28;
        if (g_cursor_y < 0) g_cursor_y = 0;
        if (g_cursor_y > S3E360_SCREEN_H - 42) g_cursor_y = S3E360_SCREEN_H - 42;
        if (g_cursor_touch_held)
            pointer_motion((int)g_cursor_x, (int)g_cursor_y);
    }
    /* A: na corrida = toque central (original); fora = clique/arrasto
     * do cursor (press ao apertar, motion arrastando, release ao soltar). */
    if (pressed & S3E360_IN_A) {
        if ((g_in_game && !g_paused) ||
            (g_last_imports_fr > 1000 && !g_paused))
            gesture_queue_push(DIR_TAP);
        else if (cursor_live && offline_dead_zone((int)g_cursor_x,
                                                  (int)g_cursor_y)) {
            /* leve8 limpeza offline: Get Free/More Games/comprar
             * moedas/facebook/twitter escondidos no atlas e o
             * clique neles nao abre nada. */
            slog("s3e360: clique offline ignorado (%d,%d)",
                 (int)g_cursor_x, (int)g_cursor_y);
        } else if (cursor_live) {
            /* leve7: so Play (baixo-direita) e Reiniciar (circular ao
             * lado) fecham a pausa. SAIR (baixo-esquerda) abre o
             * dialogo "Voltar ao menu? Ok/Cancelar" e a pausa TEM que
             * continuar viva p/ o cursor aparecer/mover/clicar nele --
             * na leve6 qualquer clique embaixo zerava g_paused, o
             * cursor sumia no dialogo e o A virava toque central
             * (confirmava o Ok no escuro). Som/musica e Cancelar
             * mantem a pausa; Ok sai p/ o menu e o "fora da corrida"
             * limpa g_paused. */
            if (g_paused && g_cursor_y > 560 && g_cursor_x > 1000)
                g_paused = 0;
            pointer_button(1, (int)g_cursor_x, (int)g_cursor_y);
            g_cursor_touch_held = 1;
            g_cursor_clicked_once = 1;
            slog("s3e360: cursor clique (%d,%d)", (int)g_cursor_x,
                 (int)g_cursor_y);
        }
    }
    if ((released & S3E360_IN_A) && g_cursor_touch_held) {
        pointer_button(0, (int)g_cursor_x, (int)g_cursor_y);
        g_cursor_touch_held = 0;
    }
    /* D-pad: gestos sempre vivos apos o menu (tutorial parado tem
     * imports baixos e a deteccao de corrida cai; gesto nao pode
     * depender dela). Nos menus um swipe so rola lista, sem dano. */
    if (g_menu_ready) {
        if (pressed & S3E360_IN_UP) gesture_queue_push(DIR_UP);
        if (pressed & S3E360_IN_DOWN) gesture_queue_push(DIR_DOWN);
        if (pressed & S3E360_IN_LEFT) gesture_queue_push(DIR_LEFT);
        if (pressed & S3E360_IN_RIGHT) gesture_queue_push(DIR_RIGHT);
    }
    /* Analogico direito: menus = arrasto horizontal (rola fases/
     * listas); corrida = desloca a visao pros lados (offset de
     * viewport temporario, volta ao centro ao soltar). */
    if (new_frame) {
        float rax = axis_curve(rx);
        if (g_in_game && !g_paused) {
            gl360_view_offset((int)(-rax * 110.0f));
            if (g_rdrag_active) {
                pointer_button(0, g_rdrag_x, S3E360_SCREEN_H / 2);
                g_rdrag_active = 0;
            }
        } else {
            gl360_view_offset(0);
            if (cursor_live && !g_cursor_touch_held && rax != 0.0f) {
                if (!g_rdrag_active) {
                    g_rdrag_x = S3E360_SCREEN_W / 2;
                    pointer_button(1, g_rdrag_x, S3E360_SCREEN_H / 2);
                    g_rdrag_active = 1;
                }
                g_rdrag_x -= (int)(rax * 16.0f);
                if (g_rdrag_x < 70 || g_rdrag_x > S3E360_SCREEN_W - 70) {
                    pointer_button(0, g_rdrag_x, S3E360_SCREEN_H / 2);
                    g_rdrag_x = S3E360_SCREEN_W / 2;
                    pointer_button(1, g_rdrag_x, S3E360_SCREEN_H / 2);
                } else
                    pointer_motion(g_rdrag_x, S3E360_SCREEN_H / 2);
            } else if (g_rdrag_active) {
                pointer_button(0, g_rdrag_x, S3E360_SCREEN_H / 2);
                g_rdrag_active = 0;
            }
        }
    }
    /* B volta generico: tecla back do s3e, sem maquina de telas. */
    if ((pressed & S3E360_IN_B) && g_menu_ready) {
        slog("s3e360: B = tecla back");
        g_paused = 0;
        key_event(KEY_BACK, 1);
        key_event(KEY_BACK, 0);
    }
    /* Y: reinicia a fase direto (pausa + toque no botao circular). */
    if ((pressed & S3E360_IN_Y) && g_menu_ready && g_in_game &&
        !g_restart_at_frame) {
        if (g_paused) {
            g_paused = 0;
            slog("s3e360: Y = reiniciar fase (ja pausado)");
            s3e360_debug_tap(1065, 645);
        } else {
            slog("s3e360: Y = reiniciar fase (abrindo pausa)");
            s3e360_debug_tap(1170, 65);
            g_paused = 1;
            g_restart_at_frame = s3e360_frames + 25;
        }
    }
    /* X: gadget ForceBlaster (mata o cacador) = toque no icone
     * do gadget na corrida. Gadget desbloqueado no save junto
     * dos truques (leve8). */
    if ((pressed & S3E360_IN_X) && g_menu_ready && g_in_game &&
        !g_paused) {
        slog("s3e360: X = gadget ForceBlaster");
        s3e360_debug_tap(90, 630);
    }
    /* Start: na corrida toca o botao de pausa; fora, tecla back
     * (retoma da pausa / volta). */
    if (pressed & S3E360_IN_START) {
        if (g_in_game && !g_paused) {
            slog("s3e360: Start = pausa (toque no botao, cursor vivo)");
            s3e360_debug_tap(1170, 65);
            g_paused = 1;
        } else if (g_menu_ready) {
            g_paused = 0;
            key_event(KEY_BACK, 1);
            key_event(KEY_BACK, 0);
        }
    }
    gl360_cursor((int)g_cursor_x, (int)g_cursor_y, cursor_live,
                 g_cursor_touch_held);
    gl360_credit_visible(g_menu_ready && !g_in_game &&
                         !g_cursor_clicked_once);
    gesture_frame();
    debug_tap_frame();
    sound_update();
}

/* ---------------- caminhos (politica do fs.c do Vita) ---------------- */

static char *g_data_dir, *g_save_dir; /* prefixos host com '/' no fim */

enum { DRIVE_NONE, DRIVE_ROM, DRIVE_RAM, DRIVE_RAW };

static const char *split_drive(const char *path, int *drive)
{
    *drive = DRIVE_NONE;
    if (strncmp(path, "rom://", 6) == 0)
        *drive = DRIVE_ROM;
    else if (strncmp(path, "ram://", 6) == 0)
        *drive = DRIVE_RAM;
    else if (strncmp(path, "raw://", 6) == 0)
        *drive = DRIVE_RAW;
    if (*drive != DRIVE_NONE)
        path += 6;
    if (*drive == DRIVE_RAW)
        return path;
    for (;;) {
        if (path[0] == '/')
            path++;
        else if (path[0] == '.' && path[1] == '/')
            path += 2;
        else
            return path;
    }
}

static int has_dotdot(const char *p)
{
    for (const char *s = p; (s = strstr(s, "..")) != NULL; s += 2) {
        if ((s == p || s[-1] == '/' || s[-1] == '\\') &&
            (s[2] == 0 || s[2] == '/' || s[2] == '\\'))
            return 1;
    }
    return 0;
}

static int host_stat(const char *path, struct stat *st)
{
    return stat(path, st) == 0;
}

static int host_exists_raw(const char *path)
{
    struct stat st;
    if (host_stat(path, &st))
        return 1;
    FILE *fp = fopen(path, "rb"); /* stat pode nao existir no console */
    if (fp) {
        fclose(fp);
        return 1;
    }
    return 0;
}
/* leve4: cache positivo+negativo de existencia p/ caminhos do pacote
 * (data_dir, somente leitura na sessao). O Cocos sonda search-paths x
 * variantes: ~2,9 mil opens ENOENT ate a fase, cada um um fopen no
 * USB. Save nao entra no cache (arquivo nasce na sessao). */
#define EXISTS_CACHE 4096
static struct { char *path; int exists; } g_exists_cache[EXISTS_CACHE];
static int host_exists(const char *path)
{
    if (!g_data_dir || strncmp(path, g_data_dir, strlen(g_data_dir)) != 0)
        return host_exists_raw(path);
    uint32_t h = 2166136261u;
    for (const char *p = path; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    uint32_t slot = h & (EXISTS_CACHE - 1);
    for (int i = 0; i < 16; i++) {
        uint32_t j = (slot + (uint32_t)i) & (EXISTS_CACHE - 1);
        if (!g_exists_cache[j].path) {
            int ex = host_exists_raw(path);
            g_exists_cache[j].path = (char *)malloc(strlen(path) + 1);
            if (g_exists_cache[j].path)
                strcpy(g_exists_cache[j].path, path);
            g_exists_cache[j].exists = ex;
            return ex;
        }
        if (strcmp(g_exists_cache[j].path, path) == 0)
            return g_exists_cache[j].exists;
    }
    return host_exists_raw(path);
}

static int host_is_dir(const char *path)
{
    struct stat st;
    return host_stat(path, &st) && S_ISDIR(st.st_mode);
}

/* Normaliza separadores p/ '/' numa copia local do caminho guest. */
static void path_normalize(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src ? src : "");
    for (char *p = dst; *p; p++)
        if (*p == '\\')
            *p = '/';
}

/* Leitura: rom:// -> data, ram:// -> save, raw:// -> como veio,
 * sem drive -> save se existir, senao data. ".." recusado sempre.
 * Retorna 0 se o destino existe; out fica preenchido mesmo se nao. */
static int resolve_read(const char *path, char *out, size_t cap)
{
    char norm[1024];
    path_normalize(norm, sizeof norm, path);
    int drive;
    const char *rest = split_drive(norm, &drive);
    if (has_dotdot(rest) || !*rest)
        return -1;
    if (drive != DRIVE_RAW && strchr(rest, ':'))
        return -1; /* drive estranho (ex.: "game:/") nao escapa da pasta */
    switch (drive) {
    case DRIVE_ROM:
        snprintf(out, cap, "%s%s", g_data_dir, rest);
        break;
    case DRIVE_RAM:
        snprintf(out, cap, "%s%s", g_save_dir, rest);
        break;
    case DRIVE_RAW:
        snprintf(out, cap, "%s", rest);
        break;
    default:
        snprintf(out, cap, "%s%s", g_save_dir, rest);
        if (host_exists(out))
            return 0;
        snprintf(out, cap, "%s%s", g_data_dir, rest);
        break;
    }
    return host_exists(out) ? 0 : -1;
}

/* Escrita: so save_dir (sem drive ou ram://). rom://, raw://, ".." e
 * drive estranho recusados. */
static int resolve_write(const char *path, char *out, size_t cap)
{
    char norm[1024];
    path_normalize(norm, sizeof norm, path);
    int drive;
    const char *rest = split_drive(norm, &drive);
    if ((drive != DRIVE_NONE && drive != DRIVE_RAM) || has_dotdot(rest) ||
        !*rest || !strcmp(rest, ".") || strchr(rest, ':'))
        return -1;
    if (snprintf(out, cap, "%s%s", g_save_dir, rest) >= (int)cap)
        return -1;
    return 0;
}

/* mkdir -p tolerante: tenta cada prefixo, ignora quem ja existe.
 * Nao tenta criar "game:" (prefixo com ':'). */
static void make_dirs(const char *path)
{
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (buf[0] && buf[strlen(buf) - 1] != ':')
                mkdir(buf, 0777);
            *p = '/';
        }
    }
}

/* ---------------- arquivos ---------------- */
/* Handles guest: inteiros pequenos (indice+1) na tabela host. */

#define MAX_FILES 128
#define MAX_USERFS 8
/* s3eFileUserFileSys: 10 ponteiros guest (layout do s3e_file.c):
 * 0 Open 1 Read 2 EOF 3 Seek 4 Tell 5 Close 6 ListStart 7 ListNext
 * 8 ListEnd 9 opcional. */
static uint32_t g_userfs[MAX_USERFS][10];
static int g_userfs_n;

enum { F_STDIO, F_MEM, F_USER, F_SINK };
static struct {
    int used, kind;
    FILE *fp;
    int32_t size;      /* stdio leitura / mem; -1 = desconhecido */
    uint32_t mem;      /* F_MEM: buffer guest */
    int32_t pos;       /* F_MEM */
    uint32_t fs[10];   /* F_USER: copia da tabela (ordem pode mudar) */
    uint32_t uh;       /* F_USER: handle guest do derbh */
    uint8_t *host_mem; /* F_MEM host-backed (cache de fontes) */
    int host_mem_shared; /* buffer do cache de fontes: nao liberar */
    uint8_t gc_buf[65536]; /* GetChar/read-ahead em bloco, sem malloc */
    int gc_pos, gc_len;
    int32_t gc_base; /* offset do gc_buf[0] no arquivo */
    int seq_small_reads; /* read-ahead so apos padrao sequencial */
} g_files[MAX_FILES];

static int file_alloc(void)
{
    for (int i = 0; i < MAX_FILES; i++)
        if (!g_files[i].used) {
            memset(&g_files[i], 0, sizeof g_files[i]);
            g_files[i].used = 1;
            g_files[i].size = -1;
            return i;
        }
    return -1;
}

static int file_index(uint32_t handle)
{
    if (handle < 1 || handle > MAX_FILES || !g_files[handle - 1].used)
        return -1;
    return (int)handle - 1;
}

/* Chama o Open de cada user file sys (mais recente primeiro), com
 * nome/modo copiados p/ buffers guest temporarios. Modo de leitura
 * normalizado p/ "rb" (o derbh so aceita "r"/"rb", como no Vita). */
static int user_open(const char *path)
{
    for (int i = 0; i < g_userfs_n; i++) {
        uint32_t name_g = guest_malloc((uint32_t)strlen(path) + 1);
        uint32_t mode_g = guest_malloc(4);
        if (!name_g || !mode_g) {
            guest_free(name_g);
            guest_free(mode_g);
            return -1;
        }
        guest_write_str(name_g, path, strlen(path) + 1);
        guest_write_str(mode_g, "rb", 4);
        uint32_t uh = s3e360_call_guest(g_userfs[i][0], name_g, mode_g, 0, 0);
        guest_free(name_g);
        guest_free(mode_g);
        if (uh) {
            int idx = file_alloc();
            if (idx < 0) {
                s3e360_call_guest(g_userfs[i][5], uh, 0, 0, 0);
                return -1;
            }
            g_files[idx].kind = F_USER;
            memcpy(g_files[idx].fs, g_userfs[i], sizeof g_files[idx].fs);
            g_files[idx].uh = uh;
            return idx;
        }
    }
    return -1;
}

static int32_t file_tell_idx(int idx);
static int file_seek_idx(int idx, int32_t offset, int32_t origin);

static int32_t user_size_idx(int idx)
{
    int32_t pos = file_tell_idx(idx);
    file_seek_idx(idx, 0, 2);
    int32_t size = file_tell_idx(idx);
    file_seek_idx(idx, pos, 0);
    return size;
}

static int is_write_mode(const char *mode)
{
    return strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+');
}

/* Cache de fontes (loading): o jogo re-extrai arquivos de Fonts do fonts.dz
 * a cada boot (~19 s no console). Com as fontes ja extraidas no save
 * (pacote traz save/Fonts/), a leitura da fonte vira memoria host e a
 * escrita vira sink -- mesmo conteudo, sem descomprimir de novo. */
static int font_cache_path(const char *path, char *out, size_t cap)
{
    if (!g_save_dir || strstr(path, "Fonts/") || strstr(path, "Fonts\\"))
        return 0;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *ext = strrchr(base, '.');
    if (!ext || !(ci_equal(ext, ".ttf") || ci_equal(ext, ".otf") ||
                  ci_equal(ext, ".fnt") ||
                  ci_equal(base, "Timers_font.png")))
        return 0;
    if (snprintf(out, cap, "%sFonts/%s", g_save_dir, base) >= (int)cap)
        return 0;
    struct stat st;
    return host_stat(out, &st) && st.st_size > 0;
}
static int font_write_sink(const char *path)
{
    char host_path[1024];
    if (!strstr(path, "Fonts/") && !strstr(path, "Fonts\\"))
        return 0;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (!g_save_dir ||
        snprintf(host_path, sizeof host_path, "%sFonts/%s", g_save_dir,
                 base) >= (int)sizeof host_path)
        return 0;
    struct stat st;
    return host_stat(host_path, &st) && st.st_size > 0;
}

/* Cache host de fontes ja lidas: Play-Bold era aberto/lido 6x no boot. */
#define FONT_CACHE_MAX 16
static struct {
    char path[1024];
    uint8_t *buf;
    int32_t size;
} g_font_cache[FONT_CACHE_MAX];
static int g_font_cache_n;

/* ---- leve5: cache RAM de arquivos do pacote + trim por fase ----
 * Entrada da fase/cliques no console pagavam fopen+leitura no USB a
 * cada arquivo (fase: ~180 opens/10 MB; clique: ate 36 opens, a fonte
 * Play-Bold relida 59x na sessao). Arquivos do pacote (extraido/,
 * Fonts/, soltos) sao somente leitura: cache host por caminho, teto
 * 24 MiB, servido como F_MEM compartilhado. Pre-carga oportunista nos
 * menus (lista extraido/cache-lista.txt, 64 KiB/frame) p/ o clique ja
 * achar em RAM; cache-on-open cobre o resto e a reentrada.
 * Trim: o XML da fase abre antes de buildings_*.xml/objects*.xml;
 * servimos extraido/trim/<FASE>__<arquivo> (so definicoes alcancaveis
 * daquela fase, gerado no pacote) quando existir. */
#define RAMCACHE_MAX_BYTES (24u * 1024u * 1024u)
#define RAMCACHE_MAX_FILE (4u * 1024u * 1024u)
#define RAMCACHE_SLOTS 1024
static struct {
    char *path;
    uint8_t *buf;
    int32_t size;
} g_ramcache[RAMCACHE_SLOTS];
static uint32_t g_ramcache_bytes;
static uint32_t g_ramcache_hits, g_ramcache_miss;
static char g_last_level[64]; /* ex.: DOWNTOWN_STORY_01 */

static int ramcache_slot(const char *host_path, int create)
{
    uint32_t h = 2166136261u;
    for (const char *p = host_path; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    uint32_t slot = h & (RAMCACHE_SLOTS - 1);
    for (int i = 0; i < 32; i++) {
        uint32_t j = (slot + (uint32_t)i) & (RAMCACHE_SLOTS - 1);
        if (!g_ramcache[j].path)
            return create ? (int)j : -1;
        if (strcmp(g_ramcache[j].path, host_path) == 0)
            return (int)j;
    }
    return -1;
}
/* Le o arquivo inteiro p/ o cache (se couber). Retorna slot ou -1. */
static int ramcache_fill_lim(const char *host_path, uint32_t lim)
{
    int slot = ramcache_slot(host_path, 0);
    if (slot >= 0 && g_ramcache[slot].buf)
        return slot;
    FILE *fp = fopen(host_path, "rb");
    if (!fp)
        return -1;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long sz = ftell(fp);
    if (sz <= 0 || (uint32_t)sz > RAMCACHE_MAX_FILE ||
        g_ramcache_bytes + (uint32_t)sz > lim) {
        fclose(fp);
        return -1;
    }
    fseek(fp, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    slot = ramcache_slot(host_path, 1);
    if (slot < 0) { free(buf); return -1; }
    g_ramcache[slot].path = dup_str(host_path);
    if (!g_ramcache[slot].path) { free(buf); return -1; }
    g_ramcache[slot].buf = buf;
    g_ramcache[slot].size = (int32_t)sz;
    g_ramcache_bytes += (uint32_t)sz;
    return slot;
}
/* Serve host_path do cache RAM como handle F_MEM; -1 se nao der. */
static int ramcache_serve(const char *host_path)
{
    int slot = ramcache_slot(host_path, 0);
    if (slot < 0 || !g_ramcache[slot].buf) {
        g_ramcache_miss++;
        /* cache-on-open limitado a 16 MiB: o resto e da pre-carga */
        slot = ramcache_fill_lim(host_path, 16u * 1024u * 1024u);
        if (slot < 0)
            return -1;
    } else
        g_ramcache_hits++;
    int idx = file_alloc();
    if (idx < 0)
        return -1;
    g_files[idx].kind = F_MEM;
    g_files[idx].host_mem = g_ramcache[slot].buf;
    g_files[idx].host_mem_shared = 1;
    g_files[idx].size = g_ramcache[slot].size;
    g_files[idx].pos = 0;
    return idx;
}
/* Registra a fase quando o guest abre o XML dela; devolve 1 se for
 * buildings/objects (candidato a trim da fase registrada). */
static int level_note_and_trim_candidate(const char *base)
{
    static const char *chapters[] = {
        "CONSTRUCTION_", "DOWNTOWN_", "TECHPARK_"
    };
    for (int i = 0; i < 3; i++) {
        size_t n = strlen(chapters[i]);
        if (strncmp(base, chapters[i], n) == 0 &&
            strstr(base, ".xml") &&
            (strstr(base, "_STORY_") || strstr(base, "_BONUS_") ||
             strstr(base, "_HUNTER"))) { /* so o XML da fase, nao a
             * miniatura .png da selecao (mesmo nome) */
            const char *dot = strrchr(base, '.');
            size_t len = dot ? (size_t)(dot - base) : strlen(base);
            if (len < sizeof g_last_level) {
                memcpy(g_last_level, base, len);
                g_last_level[len] = 0;
            }
            g_techpark30 = strncmp(base, "TECHPARK_", 9) == 0;
            if (g_techpark30)
                slog("s3e360: fase %s - alvo 60 (leve9)", g_last_level);
            return 0;
        }
    }
    return g_last_level[0] &&
           (strncmp(base, "buildings_", 10) == 0 ||
            strncmp(base, "objects", 7) == 0) &&
           strstr(base, ".xml") != NULL;
}
/* Pre-carga nos menus: lista de caminhos relativos ao pacote, um
 * pedaco de 128 KiB por frame (leitura USB nao vira engasgo de menu).
 * Arquivo so entra no cache completo; parcial nunca e servido. */
static void ramcache_preload_step(void)
{
    static FILE *list_fp;
    static int list_done, list_tried;
    static char cur_path[1024];
    static FILE *cur_fp;
    static uint8_t *cur_buf;
    static long cur_size, cur_got;
    if (list_done || g_ramcache_bytes >= RAMCACHE_MAX_BYTES)
        return;
    if (!list_tried) {
        list_tried = 1;
        if (!g_data_dir) { list_done = 1; return; }
        char lp[1024];
        if (snprintf(lp, sizeof lp, "%sextraido/cache-lista.txt",
                     g_data_dir) < (int)sizeof lp)
            list_fp = fopen(lp, "rb");
        if (!list_fp) { list_done = 1; return; }
    }
    if (!cur_fp) {
        char line[512];
        for (;;) {
            if (!fgets(line, sizeof line, list_fp)) {
                fclose(list_fp);
                list_fp = NULL;
                list_done = 1;
                slog("s3e360: pre-carga RAM pronta (%u KiB, hits %u)",
                     g_ramcache_bytes / 1024, g_ramcache_hits);
                return;
            }
            char *e = line + strlen(line);
            while (e > line && (e[-1] == '\n' || e[-1] == '\r' ||
                                e[-1] == ' ' || e[-1] == '\t'))
                *--e = 0;
            if (!line[0] || line[0] == '#')
                continue;
            if (snprintf(cur_path, sizeof cur_path, "%s%s",
                         g_data_dir, line) >= (int)sizeof cur_path)
                continue;
            int slot = ramcache_slot(cur_path, 0);
            if (slot >= 0 && g_ramcache[slot].buf)
                continue; /* ja em RAM */
            cur_fp = fopen(cur_path, "rb");
            if (!cur_fp)
                continue;
            if (fseek(cur_fp, 0, SEEK_END) != 0 ||
                (cur_size = ftell(cur_fp)) <= 0 ||
                (uint32_t)cur_size > RAMCACHE_MAX_FILE ||
                g_ramcache_bytes + (uint32_t)cur_size >
                    RAMCACHE_MAX_BYTES) {
                fclose(cur_fp);
                cur_fp = NULL;
                continue;
            }
            fseek(cur_fp, 0, SEEK_SET);
            cur_buf = (uint8_t *)malloc((size_t)cur_size);
            if (!cur_buf) {
                fclose(cur_fp);
                cur_fp = NULL;
                list_done = 1;
                return;
            }
            cur_got = 0;
            break;
        }
    }
    /* leve7: 128 KiB/frame de leitura USB no menu do comeco roubava
     * o frame (menu ~20fps, cpu so 2-2,7 ms: o custo ficava fora do
     * "trabalho" do perfil, no input_pump do swap). 32 KiB/frame
     * mantem a pre-carga (16,8 MB em ~9 s de menu) sem engasgo;
     * cache-on-open cobre clique antes de terminar. */
    long want = cur_size - cur_got;
    if (want > 16384)
        want = 16384;
    size_t got = fread(cur_buf + cur_got, 1, (size_t)want, cur_fp);
    if (got == 0) { /* erro/EOF inesperado: descarta */
        free(cur_buf);
        cur_buf = NULL;
        fclose(cur_fp);
        cur_fp = NULL;
        return;
    }
    cur_got += (long)got;
    if (cur_got >= cur_size) {
        fclose(cur_fp);
        cur_fp = NULL;
        int slot = ramcache_slot(cur_path, 1);
        if (slot >= 0 && !g_ramcache[slot].buf) {
            g_ramcache[slot].path = dup_str(cur_path);
            if (g_ramcache[slot].path) {
                g_ramcache[slot].buf = cur_buf;
                g_ramcache[slot].size = (int32_t)cur_size;
                g_ramcache_bytes += (uint32_t)cur_size;
                cur_buf = NULL;
            }
        }
        free(cur_buf);
        cur_buf = NULL;
    }
}

static uint32_t file_open(const char *path, const char *mode)
{
    if (!path || !*path || !mode || !*mode)
        return 0;
    char host_path[1024];
    int idx = -1;
    if (!is_write_mode(mode)) {
        char font_path[1024];
        if (font_cache_path(path, font_path, sizeof font_path)) {
            int ci;
            for (ci = 0; ci < g_font_cache_n; ci++)
                if (strcmp(g_font_cache[ci].path, font_path) == 0)
                    break;
            if (ci == g_font_cache_n && g_font_cache_n < FONT_CACHE_MAX) {
                FILE *fp = fopen(font_path, "rb");
                if (fp) {
                    fseek(fp, 0, SEEK_END);
                    long sz = ftell(fp);
                    fseek(fp, 0, SEEK_SET);
                    uint8_t *buf = sz > 0 ? (uint8_t *)malloc((size_t)sz)
                                          : NULL;
                    if (buf && fread(buf, 1, (size_t)sz, fp) == (size_t)sz) {
                        snprintf(g_font_cache[ci].path,
                                 sizeof g_font_cache[ci].path, "%s",
                                 font_path);
                        g_font_cache[ci].buf = buf;
                        g_font_cache[ci].size = (int32_t)sz;
                        g_font_cache_n++;
                    } else {
                        free(buf);
                    }
                    fclose(fp);
                }
            }
            if (ci < g_font_cache_n && (idx = file_alloc()) >= 0) {
                g_files[idx].kind = F_MEM;
                g_files[idx].host_mem = g_font_cache[ci].buf;
                g_files[idx].host_mem_shared = 1;
                g_files[idx].size = g_font_cache[ci].size;
                g_files[idx].pos = 0;
                if (!g_menu_ready)
                    slog("s3e360: fonte %s do cache (sem re-extrair)",
                         path);
            }
        }
        /* Pre-extraido (leve2, loading): animations/sound/common_xml
         * ja vem descomprimidos em extraido/ no pacote; servir o
         * arquivo cru evita LZMA+callbacks do derbh a cada abertura.
         * So .bin/.wav/.xml (sem colisao de nome entre os 3 pacotes
         * nem com arquivo solto, conferido na montagem do pacote). */
        if (idx < 0 && g_data_dir) {
            const char *base = strrchr(path, '/');
            base = base ? base + 1 : path;
            const char *ext = strrchr(base, '.');
            int trim_cand = level_note_and_trim_candidate(base);
            if (ext && (ci_equal(ext, ".bin") || ci_equal(ext, ".wav") ||
                        ci_equal(ext, ".xml") || ci_equal(ext, ".png") ||
                        ci_equal(ext, ".plist") || ci_equal(ext, ".jpg") ||
                        ci_equal(ext, ".db"))) {
                /* leve5: trim da fase primeiro, depois extraido cru,
                 * ambos pelo cache RAM (USB so na 1a vez/pre-carga). */
                char trim_path[1024];
                int have = 0;
                if (trim_cand &&
                    snprintf(trim_path, sizeof trim_path,
                             "%sextraido/trim/%s__%s", g_data_dir,
                             g_last_level, base) < (int)sizeof trim_path &&
                    host_exists(trim_path)) {
                    snprintf(host_path, sizeof host_path, "%s", trim_path);
                    have = 1;
                } else if (snprintf(host_path, sizeof host_path,
                                    "%sextraido/%s", g_data_dir, base) <
                               (int)sizeof host_path &&
                           host_exists(host_path)) {
                    have = 1;
                }
                if (have && !ci_equal(ext, ".bin") &&
                    !ci_equal(ext, ".wav")) {
                    idx = ramcache_serve(host_path);
                    if (idx >= 0)
                        g_extraido_served++;
                }
                if (have && idx < 0) {
                    FILE *fp = fopen(host_path, "rb");
                    if (fp) {
                        idx = file_alloc();
                        if (idx < 0) fclose(fp);
                        else {
                            g_extraido_served++;
                            g_files[idx].kind = F_STDIO;
                            g_files[idx].fp = fp;
                            setvbuf(fp, NULL, _IOFBF, 256 * 1024);
                            if (fseek(fp, 0, SEEK_END) == 0) {
                                long sz = ftell(fp);
                                g_files[idx].size =
                                    sz >= 0 ? (int32_t)sz : -1;
                                fseek(fp, 0, SEEK_SET);
                            }
                        }
                    }
                }
            }
        }
        if (idx < 0)
            idx = user_open(path);
        if (idx < 0 && resolve_read(path, host_path, sizeof host_path) == 0 &&
            g_data_dir &&
            strncmp(host_path, g_data_dir, strlen(g_data_dir)) == 0) {
            /* leve5: arquivo solto do pacote (fonte, plist, png)
             * tambem pelo cache RAM; .dz/.mp3 ficam fora (lidos em
             * fluxo/1x, encheriam o cache). */
            const char *ext2 = strrchr(host_path, '.');
            if (ext2 && (ci_equal(ext2, ".ttf") || ci_equal(ext2, ".otf") ||
                         ci_equal(ext2, ".png") || ci_equal(ext2, ".plist") ||
                         ci_equal(ext2, ".xml") || ci_equal(ext2, ".jpg") ||
                         ci_equal(ext2, ".fnt")))
                idx = ramcache_serve(host_path);
        }
        if (idx < 0 && resolve_read(path, host_path, sizeof host_path) == 0) {
            FILE *fp = fopen(host_path, "rb");
            if (fp) {
                idx = file_alloc();
                if (idx < 0) {
                    fclose(fp);
                } else {
                    g_files[idx].kind = F_STDIO;
                    g_files[idx].fp = fp;
                    setvbuf(fp, NULL, _IOFBF, 256 * 1024);
                    if (fseek(fp, 0, SEEK_END) == 0) {
                        long sz = ftell(fp);
                        g_files[idx].size = sz >= 0 ? (int32_t)sz : -1;
                        fseek(fp, 0, SEEK_SET);
                    }
                }
            }
        }
    } else if (font_write_sink(path)) {
        idx = file_alloc();
        if (idx >= 0) {
            g_files[idx].kind = F_SINK;
            g_files[idx].pos = 0;
            slog("s3e360: escrita %s descartada (fonte ja extraida)", path);
        }
    } else if (resolve_write(path, host_path, sizeof host_path) == 0) {
        char m[4] = {mode[0], 0, 0, 0};
        int n = 1;
        if (strchr(mode, '+'))
            m[n++] = '+';
        m[n++] = 'b';
        m[n] = 0;
        FILE *fp = fopen(host_path, m);
        if (fp) {
            idx = file_alloc();
            if (idx < 0) {
                fclose(fp);
            } else {
                g_files[idx].kind = F_STDIO;
                g_files[idx].fp = fp;
                setvbuf(fp, NULL, _IOFBF, 256 * 1024);
            }
        }
    } else {
        slog("s3e360: escrita recusada p/ %s", path);
    }
    if (idx < 0) {
        slog("s3e360: open %s (%s) falhou", path, mode);
        return 0;
    }
    if (!g_menu_ready || strstr(path, "Records.dat") ||
        g_in_game)
        slog("s3e360: open %s (%s) -> handle %d", path, mode, idx + 1);
    return (uint32_t)(idx + 1);
}

static int file_close_idx(int idx)
{
    if (g_files[idx].kind == F_STDIO && g_files[idx].fp)
        fclose(g_files[idx].fp);
    else if (g_files[idx].kind == F_USER)
        s3e360_call_guest(g_files[idx].fs[5], g_files[idx].uh, 0, 0, 0);
    if (!g_files[idx].host_mem_shared)
        free(g_files[idx].host_mem);
    g_files[idx].host_mem = NULL;
    g_files[idx].host_mem_shared = 0;
    g_files[idx].used = 0;
    g_files[idx].fp = NULL;
    return S3E_OK;
}

static int32_t file_tell_idx(int idx);
/* Leitura crua p/ buffer host (read-ahead/GetChar), sem malloc guest
 * por bloco: F_USER usa um scratch guest unico de 16 KB. */
static uint32_t file_read_raw_host(int idx, uint8_t *dst, uint32_t bytes)
{
    switch (g_files[idx].kind) {
    case F_STDIO:
        return (uint32_t)fread(dst, 1, bytes, g_files[idx].fp);
    case F_USER: {
        static uint32_t scratch_g;
        if (!scratch_g)
            scratch_g = guest_malloc(65536);
        if (!scratch_g || bytes > 65536)
            return 0;
        uint32_t got = s3e360_call_guest(g_files[idx].fs[1], scratch_g, 1,
                                         bytes, g_files[idx].uh);
        if (got > bytes)
            got = bytes;
        if (got)
            memcpy(dst, guest_ptr(scratch_g), got);
        return got;
    }
    default: { /* F_MEM */
        int32_t avail = g_files[idx].size - g_files[idx].pos;
        if (avail < 0)
            avail = 0;
        uint32_t n = bytes < (uint32_t)avail ? bytes : (uint32_t)avail;
        if (n && g_files[idx].host_mem)
            memcpy(dst, g_files[idx].host_mem + g_files[idx].pos, n);
        else if (n && guest_ok(g_files[idx].mem +
                                   (uint32_t)g_files[idx].pos, n))
            memcpy(dst,
                   guest_ptr(g_files[idx].mem + (uint32_t)g_files[idx].pos),
                   n);
        else
            n = 0;
        g_files[idx].pos += (int32_t)n;
        return n;
    }
    }
}

/* Enche o bloco gc a partir da posicao logica atual. */
static int file_gc_refill(int idx)
{
    g_files[idx].gc_base = file_tell_idx(idx);
    uint32_t got = file_read_raw_host(idx, g_files[idx].gc_buf,
                                      sizeof g_files[idx].gc_buf);
    LP_INC(g_lp_gc_refill);
    LP_ADD(g_lp_gc_refill_bytes, got);
    g_files[idx].gc_len = (int)got;
    g_files[idx].gc_pos = 0;
    return got > 0;
}

static uint32_t file_read_idx(int idx, uint32_t buf_g, uint32_t elem,
                              uint32_t count)
{
    if (!elem || !count || count > 0xFFFFFFFFu / elem)
        return 0;
    uint32_t bytes = elem * count;
    LP_INC(g_lp_read_calls);
#ifdef S3E360_LOAD_PROFILE
    if (bytes > 8192) { static int n; if (n++ < 12)
        slog("loadprof bigread idx=%d kind=%d elem=%u count=%u gc=%d/%d",
             idx, g_files[idx].kind, elem, count, g_files[idx].gc_pos,
             g_files[idx].gc_len); }
#endif
    LP_ADD(g_lp_read_bytes, bytes);
#ifdef S3E360_LOAD_PROFILE
    g_lp_read_hist[bytes <= 4 ? 0 : bytes <= 16 ? 1 : bytes <= 64 ? 2 :
                   bytes <= 256 ? 3 : bytes <= 1024 ? 4 :
                   bytes <= 8192 ? 5 : 6]++;
#endif
    if (!guest_ok(buf_g, bytes))
        return 0;
    /* Read-ahead: leituras pequenas do derbh (.dz) viram bloco de
     * 16 KB host; sem isto cada s3eFileRead pequeno era um callback
     * guest com decompressao (loading das animacoes). */
    if (g_files[idx].gc_pos >= g_files[idx].gc_len &&
        (g_files[idx].kind == F_USER || g_files[idx].kind == F_STDIO) &&
        bytes <= 8192 && ++g_files[idx].seq_small_reads >= 4)
        file_gc_refill(idx); /* leve5: stdio tambem (parser le 4B) */
    if (g_files[idx].gc_pos < g_files[idx].gc_len) {
        /* Serve primeiro o bloco do GetChar/read-ahead. */
        uint32_t avail = (uint32_t)(g_files[idx].gc_len -
                                    g_files[idx].gc_pos);
        uint32_t take = bytes < avail ? bytes : avail;
        memcpy(guest_ptr(buf_g), g_files[idx].gc_buf + g_files[idx].gc_pos,
               take);
        g_files[idx].gc_pos += (int)take;
        if (take == bytes)
            return count;
        uint32_t rest = file_read_idx(idx, buf_g + take, 1, bytes - take);
        return (take + rest) / elem;
    }
    switch (g_files[idx].kind) {
    case F_STDIO:
        return (uint32_t)fread(guest_ptr(buf_g), elem, count,
                               g_files[idx].fp);
    case F_USER:
        LP_INC(g_lp_read_user_cb);
        return s3e360_call_guest(g_files[idx].fs[1], buf_g, elem, count,
                                 g_files[idx].uh);
    default: { /* F_MEM */
        int32_t avail = g_files[idx].size - g_files[idx].pos;
        if (avail < 0)
            avail = 0;
        uint32_t can = (uint32_t)avail / elem;
        if (count > can)
            count = can;
        if (count && g_files[idx].host_mem)
            memcpy(guest_ptr(buf_g),
                   g_files[idx].host_mem + g_files[idx].pos, count * elem);
        else if (count && guest_ok(g_files[idx].mem +
                                       (uint32_t)g_files[idx].pos,
                                   count * elem))
            memcpy(guest_ptr(buf_g),
                   guest_ptr(g_files[idx].mem + (uint32_t)g_files[idx].pos),
                   count * elem);
        else
            count = 0;
        g_files[idx].pos += (int32_t)(count * elem);
        return count;
    }
    }
}

static uint32_t file_write_idx(int idx, uint32_t buf_g, uint32_t elem,
                               uint32_t count)
{
    if (g_files[idx].kind == F_SINK) {
        g_files[idx].pos += (int32_t)(elem * count);
        return count;
    }
    if (g_files[idx].kind != F_STDIO || !elem || !count ||
        count > 0xFFFFFFFFu / elem || !guest_ok(buf_g, elem * count))
        return 0;
    return (uint32_t)fwrite(guest_ptr(buf_g), elem, count, g_files[idx].fp);
}

static int file_seek_raw(int idx, int32_t offset, int32_t origin)
{
    switch (g_files[idx].kind) {
    case F_STDIO: {
        int whence = origin == 0 ? SEEK_SET : origin == 1 ? SEEK_CUR
                                                          : SEEK_END;
        return fseek(g_files[idx].fp, offset, whence) == 0 ? S3E_OK
                                                           : S3E_ERR;
    }
    case F_USER:
        return (int)s3e360_call_guest(g_files[idx].fs[3], g_files[idx].uh,
                                      (uint32_t)offset, (uint32_t)origin, 0);
    default: {
        int32_t base = origin == 0 ? 0
                       : origin == 1 ? g_files[idx].pos
                                     : g_files[idx].size;
        if (base + offset < 0 || base + offset > g_files[idx].size)
            return S3E_ERR;
        g_files[idx].pos = base + offset;
        return S3E_OK;
    }
    }
}
static int file_seek_idx(int idx, int32_t offset, int32_t origin)
{
    if (origin < 0 || origin > 2)
        return S3E_ERR;
    g_files[idx].seq_small_reads = 0;
    if (g_files[idx].kind == F_SINK) {
        g_files[idx].pos = origin == 0 ? offset : g_files[idx].pos + offset;
        return S3E_OK;
    }
    if (g_files[idx].gc_len > 0) {
        int32_t logical = g_files[idx].gc_base + g_files[idx].gc_pos;
        int32_t target = origin == 0 ? offset
                         : origin == 1 ? logical + offset
                                       : -1; /* END: cai p/ raw */
        if (target >= g_files[idx].gc_base &&
            target <= g_files[idx].gc_base + g_files[idx].gc_len) {
            g_files[idx].gc_pos = target - g_files[idx].gc_base;
            return S3E_OK;
        }
        g_files[idx].gc_len = g_files[idx].gc_pos = 0;
        if (target >= 0)
            return file_seek_raw(idx, target, 0);
    }
    return file_seek_raw(idx, offset, origin);
}

static int32_t file_tell_idx(int idx)
{
    if (g_files[idx].gc_len > 0)
        return g_files[idx].gc_base + g_files[idx].gc_pos;
    switch (g_files[idx].kind) {
    case F_STDIO: {
        long p = ftell(g_files[idx].fp);
        return p >= 0 ? (int32_t)p : -1;
    }
    case F_USER:
        return (int32_t)s3e360_call_guest(g_files[idx].fs[4],
                                          g_files[idx].uh, 0, 0, 0);
    default:
        return g_files[idx].pos;
    }
}

static int32_t file_size_idx(int idx)
{
    if (g_files[idx].kind == F_USER)
        return user_size_idx(idx);
    if (g_files[idx].kind == F_STDIO && g_files[idx].size < 0) {
        long pos = ftell(g_files[idx].fp);
        if (fseek(g_files[idx].fp, 0, SEEK_END) != 0)
            return -1;
        long size = ftell(g_files[idx].fp);
        fseek(g_files[idx].fp, pos, SEEK_SET);
        return size >= 0 ? (int32_t)size : -1;
    }
    return g_files[idx].size;
}

static int file_eof_idx(int idx)
{
    if (g_files[idx].gc_pos < g_files[idx].gc_len)
        return 0;
    if (g_files[idx].kind == F_USER)
        return (int)s3e360_call_guest(g_files[idx].fs[2], g_files[idx].uh,
                                      0, 0, 0);
    int32_t size = file_size_idx(idx);
    if (size < 0)
        return g_files[idx].kind == F_STDIO ? feof(g_files[idx].fp) != 0 : 1;
    return file_tell_idx(idx) >= size;
}

static int file_check_exists(const char *path)
{
    char host_path[1024];
    if (resolve_read(path, host_path, sizeof host_path) == 0 &&
        !host_is_dir(host_path))
        return 1;
    int idx = user_open(path);
    if (idx >= 0) {
        file_close_idx(idx);
        return 1;
    }
    return 0;
}

/* prop: 1 = diretorio, 4 = tamanho (-1 se nao existe), 5 = mtime ms. */
static int64_t file_get_file_int(const char *path, int32_t prop)
{
    char host_path[1024];
    int on_disk = resolve_read(path, host_path, sizeof host_path) == 0;
    struct stat st;
    int have_stat = on_disk && host_stat(host_path, &st);
    switch (prop) {
    case 1:
        return have_stat && S_ISDIR(st.st_mode) ? 1 : 0;
    case 4: {
        if (have_stat)
            return S_ISDIR(st.st_mode) ? 0 : (int64_t)st.st_size;
        if (on_disk) { /* sem stat: mede pelo fopen */
            FILE *fp = fopen(host_path, "rb");
            if (fp) {
                long size = -1;
                if (fseek(fp, 0, SEEK_END) == 0)
                    size = ftell(fp);
                fclose(fp);
                if (size >= 0)
                    return size;
            }
        }
        int idx = user_open(path);
        if (idx < 0)
            return -1;
        int32_t size = user_size_idx(idx);
        file_close_idx(idx);
        return size;
    }
    case 5:
        return have_stat ? (int64_t)st.st_mtime * 1000 : 0;
    default: {
        static int seen;
        if (!seen++)
            slog("s3e360: GetFileInt prop %d nao implementada", (int)prop);
        return -1;
    }
    }
}

static int delete_tree(const char *dir, int depth)
{
#ifdef S3E360_HAVE_DIRENT
    if (depth > 16)
        return -1;
    DIR *d = opendir(dir);
    if (!d)
        return remove(dir);
    struct dirent *ent;
    char sub[1024];
    while ((ent = readdir(d)) != NULL) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
            continue;
        if (snprintf(sub, sizeof sub, "%s/%s", dir, ent->d_name) >=
            (int)sizeof sub)
            continue;
        if (host_is_dir(sub))
            delete_tree(sub, depth + 1);
        else
            remove(sub);
    }
    closedir(d);
    return remove(dir);
#else
    (void)depth;
    return remove(dir); /* sem dirent: so diretorio vazio (ver cabecalho) */
#endif
}

static int file_delete_directory(const char *path)
{
    /* Cache de fontes: nao apagar ./Fonts ja extraido (loading). */
    if (strstr(path, "Fonts")) {
        slog("s3e360: DeleteDirectory %s ignorado (cache de fontes)", path);
        return S3E_OK;
    }
    char host_path[1024];
    if (resolve_write(path, host_path, sizeof host_path) < 0)
        return S3E_ERR;
    size_t n = strlen(host_path);
    while (n && host_path[n - 1] == '/')
        host_path[--n] = 0;
    while (n >= 2 && host_path[n - 2] == '/' && host_path[n - 1] == '.') {
        n -= 2;
        host_path[n] = 0;
    }
    /* Nunca a raiz do save (nem acima dela). */
    size_t save_len = strlen(g_save_dir);
    while (save_len && g_save_dir[save_len - 1] == '/')
        save_len--;
    if (n <= save_len)
        return S3E_ERR;
    return delete_tree(host_path, 0) == 0 ? S3E_OK : S3E_ERR;
}

static int file_make_directory(const char *path)
{
    char host_path[1024];
    char norm[1024];
    path_normalize(norm, sizeof norm, path);
    int drive;
    const char *rest = split_drive(norm, &drive);
    if ((!*rest || !strcmp(rest, ".")) &&
        (drive == DRIVE_NONE || drive == DRIVE_RAM)) {
        make_dirs(g_save_dir); /* a propria raiz do save */
        return host_is_dir(g_save_dir) || host_exists(g_save_dir) ? S3E_OK
                                                                  : S3E_ERR;
    }
    if (resolve_write(path, host_path, sizeof host_path) < 0)
        return S3E_ERR;
    char with_slash[1040];
    snprintf(with_slash, sizeof with_slash, "%s/", host_path);
    make_dirs(with_slash);
    return host_is_dir(host_path) ? S3E_OK : S3E_ERR;
}

static int file_add_userfs(uint32_t table_g)
{
    if (!guest_ok(table_g, 40))
        return S3E_ERR;
    uint32_t fns[10];
    for (int i = 0; i < 10; i++)
        fns[i] = guest_rd32(table_g + (uint32_t)i * 4);
    for (int i = 0; i < 9; i++)
        if (!fns[i])
            return S3E_ERR;
    if (g_userfs_n >= MAX_USERFS)
        return S3E_ERR;
    /* Mais recente e perguntado primeiro. */
    memmove(&g_userfs[1], &g_userfs[0],
            (size_t)g_userfs_n * sizeof g_userfs[0]);
    memcpy(g_userfs[0], fns, sizeof fns);
    g_userfs_n++;
    slog("s3e360: user file system adicionado (%d)", g_userfs_n);
    return S3E_OK;
}

/* ---------------- s3eCompression (LZMA alone one-shot) ---------------- */
/* DecompInit(alg, readCB, user) -> handle 1..4.
 * readCB(&{void *buf; uint32 size}, user) -> bytes lidos.
 * Como lzma_alone.h e one-shot, a entrada e acumulada em blocos e a
 * saida inteira fica em RAM host (limite documentado); com tamanho
 * declarado, para de ler assim que o stream descomprime (ver
 * decomp_fill: drenar ate o EOF lia o .dz inteiro por arquivo). */

#define DECOMP_MAX 4
#define DECOMP_IN_CAP (64u * 1024u * 1024u)
#define DECOMP_OUT_CAP (128u * 1024u * 1024u)
static struct {
    int used, done, failed;
    uint32_t cb, user;
    uint8_t *out;
    uint32_t out_len, out_pos;
} g_decomp[DECOMP_MAX];

static int decomp_fill(int idx)
{
    if (g_decomp[idx].done)
        return !g_decomp[idx].failed;
    g_decomp[idx].done = 1;
    g_decomp[idx].failed = 1;

    uint8_t *in = NULL;
    size_t in_len = 0, in_cap = 0;
    uint8_t *out_buf = NULL;
    long declared = -2; /* -2 = cabecalho ainda nao lido */
    size_t next_try = 0; /* agenda de tentativas (ver abaixo) */
    uint32_t req_g = guest_malloc(8);
    uint32_t buf_g = guest_malloc(16 * 1024);
    if (!req_g || !buf_g)
        goto out;
    for (;;) {
        guest_wr32(req_g, buf_g);
        guest_wr32(req_g + 4, 16 * 1024);
        LP_INC(g_lp_decomp_cb);
        int32_t n = (int32_t)s3e360_call_guest(g_decomp[idx].cb, req_g,
                                               g_decomp[idx].user, 0, 0);
        if (n <= 0)
            break;
        if (n > 16 * 1024) {
            slog("s3e360: compression callback devolveu %d > buffer", n);
            goto out;
        }
        if (in_len + (size_t)n > DECOMP_IN_CAP) {
            slog("s3e360: compression entrada acima do teto de %u bytes",
                 DECOMP_IN_CAP);
            goto out;
        }
        if (in_len + (size_t)n > in_cap) {
            size_t ncap = in_cap ? in_cap * 2 : 64 * 1024;
            while (ncap < in_len + (size_t)n)
                ncap *= 2;
            uint8_t *nb = (uint8_t *)realloc(in, ncap);
            if (!nb)
                goto out;
            in = nb;
            in_cap = ncap;
        }
        memcpy(in + in_len, guest_ptr(buf_g), (size_t)n);
        in_len += (size_t)n;
        /* Parada no fim do stream (loading): o callback do jogo le do
         * .dz aberto e NAO para no fim do LZMA -- drenar ate o EOF
         * lia o arquivo inteiro a cada .bin (medido no host: 252
         * fills, 1,07 GB de entrada p/ 11,5 MB de saida; no console
         * isso e leitura de USB repetida). O Marmalade real e
         * streaming e para no fim do stream. Com tamanho declarado
         * no cabecalho, tenta descomprimir a cada bloco: sucesso do
         * decoder implica que nenhum byte alem do acumulado foi
         * consumido (truncado vira -1), entao a saida e exata e o
         * callback nao e chamado de novo. A posicao do arquivo fica
         * no bloco atual; o jogo ja lidava com ela no EOF (seek por
         * entrada no derbh), entao nao depende dela. */
        if (declared == -2 && in_len >= 13) {
            declared = lzma_alone_declared_size(in, in_len);
            if (declared > (long)DECOMP_OUT_CAP) {
                slog("s3e360: compression saida declarada %ld acima "
                     "do teto", declared);
                goto out;
            }
            if (declared >= 0) {
                out_buf = (uint8_t *)malloc(declared ? (size_t)declared
                                                      : 1);
                if (!out_buf)
                    goto out;
                /* Primeira tentativa perto do tamanho comprimido
                 * esperado (~metade do declarado, medido: mediana
                 * in=32 KB p/ declared=37 KB); tentar a cada bloco
                 * de 16 KB re-descomprimia do zero varias vezes. */
                next_try = (size_t)declared / 2;
                if (next_try < 16 * 1024)
                    next_try = 16 * 1024;
                if (next_try > 256 * 1024)
                    next_try = 256 * 1024;
            }
        }
        if (declared >= 0 && in_len >= 18 &&
            (in_len >= next_try || n < 16 * 1024)) {
            long produced = lzma_alone_decompress(
                in, in_len, out_buf, (size_t)declared);
            if (produced != declared)
                next_try = in_len * 2; /* dobra: custo total ~2x */
            if (produced == declared) {
                g_decomp[idx].out = out_buf;
                out_buf = NULL;
                g_decomp[idx].out_len = (uint32_t)produced;
                LP_ADD(g_lp_decomp_out, (uint64_t)produced);
                g_decomp[idx].out_pos = 0;
                g_decomp[idx].failed = 0;
                LP_ADD(g_lp_decomp_in, in_len);
                goto out;
            }
        }
    }

    LP_ADD(g_lp_decomp_in, in_len);
    if (declared == -2)
        declared = lzma_alone_declared_size(in, in_len);
    if (declared > (long)DECOMP_OUT_CAP) {
        slog("s3e360: compression saida declarada %ld acima do teto",
             declared);
        goto out;
    }
    size_t cap = declared > 0 ? (size_t)declared
                              : (in_len * 4 > 1024 * 1024 ? in_len * 4
                                                          : 1024 * 1024);
    for (;;) {
        uint8_t *out = out_buf && cap == (size_t)declared
                           ? out_buf
                           : (uint8_t *)malloc(cap ? cap : 1);
        if (!out)
            goto out;
        long produced = lzma_alone_decompress(in, in_len, out, cap);
        if (produced >= 0) {
            g_decomp[idx].out = out;
            if (out == out_buf)
                out_buf = NULL;
            g_decomp[idx].out_len = (uint32_t)produced;
            LP_ADD(g_lp_decomp_out, (uint64_t)produced);
            g_decomp[idx].out_pos = 0;
            g_decomp[idx].failed = 0;
            break;
        }
        if (out != out_buf)
            free(out);
        if (declared > 0 || cap >= DECOMP_OUT_CAP) {
            slog("s3e360: compression LZMA falhou (%lu bytes de entrada)",
                 (unsigned long)in_len);
            goto out;
        }
        cap = cap * 2 > DECOMP_OUT_CAP ? DECOMP_OUT_CAP : cap * 2;
    }
out:
    guest_free(req_g);
    guest_free(buf_g);
    free(out_buf);
    free(in);
    return !g_decomp[idx].failed;
}

/* ---------------- s3eThread (extensao 0xcc0b4a28) ---------------- */
/* Tabela de 20 entradas como no s3e_thread.c do Vita; aqui as entradas
 * sao enderecos sinteticos 0x4E000000+idx*16 despachados abaixo.
 * Locks recursivos e semaforos cooperativos single-thread (ver limite
 * no cabecalho do arquivo): handles 5000+n (lock) e 6000+n (sem). */

#define THREAD_OBJS 256
#define LOCK_BASE 5000
#define SEM_BASE 6000
static struct {
    int used;
    int32_t count;
} g_locks[THREAD_OBJS], g_sems[THREAD_OBJS];

static int thread_obj_index(int32_t h, int base)
{
    return (h >= base && h < base + THREAD_OBJS) ? h - base : -1;
}

static uint32_t thread_dispatch(int idx, const uint32_t *a)
{
    switch (idx) {
    case 0: case 1:
        return 0;
    case 2:
        return 1; /* thread count */
    case 4:
        return 4000; /* current thread */
    case 9: case 10: { /* lock create (recursivo) */
        for (int i = 0; i < THREAD_OBJS; i++)
            if (!g_locks[i].used) {
                g_locks[i].used = 1;
                g_locks[i].count = 0;
                return (uint32_t)(LOCK_BASE + i);
            }
        return 0;
    }
    case 11: { /* lock destroy */
        int i = thread_obj_index((int32_t)a[0], LOCK_BASE);
        if (i < 0 || !g_locks[i].used)
            return S3E_ERR;
        g_locks[i].used = 0;
        g_locks[i].count = 0;
        return S3E_OK;
    }
    case 12: { /* lock acquire(lock, timeout_ms) -- recursivo, mesma
                * thread sempre: nunca bloqueia */
        int i = thread_obj_index((int32_t)a[0], LOCK_BASE);
        if (i < 0 || !g_locks[i].used)
            return S3E_ERR;
        g_locks[i].count++;
        return S3E_OK;
    }
    case 13: { /* lock release */
        int i = thread_obj_index((int32_t)a[0], LOCK_BASE);
        if (i < 0 || !g_locks[i].used || g_locks[i].count <= 0)
            return S3E_ERR;
        g_locks[i].count--;
        return S3E_OK;
    }
    case 14: { /* semaphore create(initial) */
        for (int i = 0; i < THREAD_OBJS; i++)
            if (!g_sems[i].used) {
                g_sems[i].used = 1;
                g_sems[i].count = (int32_t)a[0] > 0 ? (int32_t)a[0] : 0;
                return (uint32_t)(SEM_BASE + i);
            }
        return 0;
    }
    case 15: { /* semaphore destroy */
        int i = thread_obj_index((int32_t)a[0], SEM_BASE);
        if (i < 0 || !g_sems[i].used)
            return S3E_ERR;
        g_sems[i].used = 0;
        g_sems[i].count = 0;
        return S3E_OK;
    }
    case 16: { /* semaphore wait(sem, timeout_ms; 0=try, -1=forever) */
        int i = thread_obj_index((int32_t)a[0], SEM_BASE);
        if (i < 0 || !g_sems[i].used)
            return S3E_ERR;
        if (g_sems[i].count > 0) {
            g_sems[i].count--;
            return S3E_OK;
        }
        int32_t timeout = (int32_t)a[1];
        if (timeout == 0)
            return S3E_ERR;
        /* Sem outra thread p/ postar, so um callback de timer/input
         * pode liberar: bombeia ate o timeout (infinito tem teto de
         * 5 s) e depois vira erro logado em vez de travar o console. */
        uint32_t wait_ms = timeout < 0 ? 5000u : (uint32_t)timeout;
        uint64_t deadline = now_ms() + wait_ms;
        while (now_ms() < deadline) {
            sleep_ms(1);
            timers_fire();
            input_pump();
            check_limits();
            if (!g_sems[i].used)
                return S3E_ERR;
            if (g_sems[i].count > 0) {
                g_sems[i].count--;
                return S3E_OK;
            }
        }
        slog("s3e360: sem wait(%d, %d) estourou o timeout cooperativo",
             (int)a[0], (int)timeout);
        return S3E_ERR;
    }
    case 17: { /* semaphore post */
        int i = thread_obj_index((int32_t)a[0], SEM_BASE);
        if (i < 0 || !g_sems[i].used)
            return S3E_ERR;
        g_sems[i].count++;
        return S3E_OK;
    }
    case 18: { /* semaphore get value(sem, int32 *out) */
        int i = thread_obj_index((int32_t)a[0], SEM_BASE);
        if (i < 0 || !g_sems[i].used || !guest_ok(a[1], 4))
            return S3E_ERR;
        guest_wr32(a[1], (uint32_t)g_sems[i].count);
        return S3E_OK;
    }
    default: /* 3 create, 7 join e demais: nao usados no boot */
        slog("s3e360: s3eThread[%d](0x%08X, 0x%08X) nao implementado "
             "(thread create/join fora do boot)",
             idx, a[0], a[1]);
        return 0;
    }
}

static int ext_get_hash(uint32_t hash, uint32_t table_g, int32_t size)
{
    if (hash != 0xcc0b4a28u) { /* "s3eThread" */
        slog("s3e360: extensao 0x%08X nao disponivel", hash);
        return S3E_ERR;
    }
    if (!guest_ok(table_g, 4) || size < 4)
        return S3E_ERR;
    int n = size / 4 < 20 ? size / 4 : 20;
    for (int i = 0; i < n; i++)
        guest_wr32(table_g + (uint32_t)i * 4,
                   S3E360_THREAD_BASE + (uint32_t)i * S3E360_SYNTHETIC_STRIDE);
    return S3E_OK;
}

/* ---------------- som (stubs com semantica do s3e_sound.c) ---------------- */
/* Nada toca ainda: canal/musica marcam ocupado e liberam pelo tempo
 * estimado (samples/rate; MP3 assumido ~128 kbps). */

#define NUM_CHANNELS 16
#define MAX_VOLUME 256
#define MAX_RATE 0x40000
static struct {
    int playing;
    uint64_t end_ms; /* 0 = infinito */
    int32_t rate, volume, user;
} g_channels[NUM_CHANNELS];
static int32_t g_sound_volume = MAX_VOLUME, g_default_rate = 22050;
static int g_sound_paused;
static uint64_t g_sound_pause_start;
static int32_t g_sound_error;
static struct {
    int state; /* 0 parado, 1 tocando, 2 pausado */
    int32_t volume;
    uint64_t end_ms;
    uint64_t pause_start;
} g_music;

static void sound_update(void)
{
    uint64_t now = now_ms();
    if (!g_sound_paused)
        for (int i = 0; i < NUM_CHANNELS; i++)
            if (g_channels[i].playing && g_channels[i].end_ms &&
                now >= g_channels[i].end_ms)
                g_channels[i].playing = 0;
    if (g_music.state == 1 && g_music.end_ms && now >= g_music.end_ms)
        g_music.state = 0;
}

static int sound_get_int(int32_t prop)
{
    sound_update();
    switch (prop) {
    case 0: return g_sound_volume;
    case 1: return 44100; /* frequencia de saida (assumido, como no Vita) */
    case 2: return g_default_rate;
    case 3: return NUM_CHANNELS;
    case 4: { /* canais em uso, bits >= NUM_CHANNELS setados */
        int32_t mask = (int32_t)(~0u << NUM_CHANNELS);
        for (int i = 0; i < NUM_CHANNELS; i++)
            if (g_channels[i].playing)
                mask |= 1 << i;
        return mask;
    }
    case 5: return 1; /* som disponivel */
    default: return 0;
    }
}

static int sound_set_int(int32_t prop, int32_t value)
{
    switch (prop) {
    case 0:
        g_sound_volume = value < 0 ? 0 : value > MAX_VOLUME ? MAX_VOLUME
                                                            : value;
        return S3E_OK;
    case 2:
        if (value > 0 && value <= MAX_RATE) {
            g_default_rate = value;
            return S3E_OK;
        }
        break;
    }
    g_sound_error = 1;
    return S3E_ERR;
}

static int sound_channel_set_int(int32_t ch, int32_t prop, int32_t value)
{
    if (ch < 0 || ch >= NUM_CHANNELS)
        goto bad;
    switch (prop) {
    case 0: /* pitch: rate = default * v / 65536 */
        if (value <= 0)
            goto bad;
        g_channels[ch].rate =
            (int32_t)((int64_t)g_default_rate * value / 65536);
        return S3E_OK;
    case 1:
        if (value <= 0 || value > MAX_RATE)
            goto bad;
        g_channels[ch].rate = value;
        return S3E_OK;
    case 2:
        g_channels[ch].user = value;
        return S3E_OK;
    case 3:
        if (value < 0 || value > MAX_VOLUME)
            goto bad;
        g_channels[ch].volume = value;
        return S3E_OK;
    }
bad:
    g_sound_error = 1;
    return S3E_ERR;
}

static int sound_channel_play(int32_t ch, uint32_t samples_g, uint32_t num,
                              int32_t repeat, uint32_t loop_from)
{
    if (ch < 0 || ch >= NUM_CHANNELS || !samples_g || !num ||
        loop_from >= num || repeat < 0) {
        g_sound_error = 1;
        return S3E_ERR;
    }
    int32_t rate = g_channels[ch].rate > 0 ? g_channels[ch].rate
                                           : g_default_rate;
    g_channels[ch].playing = 1;
    if (repeat == 0) {
        g_channels[ch].end_ms = 0; /* para sempre */
    } else {
        uint64_t samples = num + (uint64_t)(repeat - 1) * (num - loop_from);
        g_channels[ch].end_ms = now_ms() + samples * 1000u / (uint32_t)rate;
    }
    return S3E_OK;
}

static int music_start(uint32_t bytes, int32_t repeat)
{
    g_music.state = 1;
    /* ~128 kbps: bytes/16 = ms por passada. */
    g_music.end_ms = repeat == 0
                         ? 0
                         : now_ms() + (uint64_t)(bytes / 16) *
                                          (uint32_t)(repeat > 0 ? repeat : 1);
    return S3E_OK;
}

/* ---------------- superficie / EGL falso / GL stub ---------------- */

static uint64_t g_swap_deadline_us;
static uint64_t g_first_frame_ms;

static int surface_get_int(int32_t prop)
{
    switch (prop) {
    case 0: case 4: return S3E360_SCREEN_W;
    case 1: case 5: return S3E360_SCREEN_H;
    case 2: return S3E360_SCREEN_W * 2; /* pitch */
    case 3: return 0;                   /* pixel type */
    case 11: return 0;                  /* blit direction: nenhuma */
    default: return -1;
    }
}

static int gl_get_int(int32_t prop)
{
    switch (prop) {
    case 0: return 0x200; /* GL 2.0: jogo pega o caminho GLES2 */
    case 1: return 0x104; /* EGL 1.4 (assumido) */
    case 2: return 0;
    default: return -1;
    }
}

/* eglGetProcAddress: tabela nome -> endereco sintetico despachavel. */
#define GLPROC_MAX 512
static char *g_glproc_names[GLPROC_MAX];
static int g_glproc_n;

static uint32_t glproc_address(const char *name)
{
    if (!name || !*name)
        return 0;
    for (int i = 0; i < g_glproc_n; i++)
        if (strcmp(g_glproc_names[i], name) == 0)
            return S3E360_GLPROC_BASE + (uint32_t)i * S3E360_SYNTHETIC_STRIDE;
    if (g_glproc_n >= GLPROC_MAX)
        return 0;
    char *copy = dup_str(name);
    if (!copy)
        return 0;
    g_glproc_names[g_glproc_n] = copy;
    return S3E360_GLPROC_BASE +
           (uint32_t)(g_glproc_n++) * S3E360_SYNTHETIC_STRIDE;
}

static int egl_swap_buffers(void)
{
    uint64_t swap_t0 = now_us();
    if (g_prof_frame_start_us && s3e360_frames > 3) {
        uint64_t work = swap_t0 - g_prof_frame_start_us;
        /* trabalho real sem o sono do yield: base do orcamento de
         * sono do proximo frame (leve6). EMA p/ nao oscilar. */
        uint64_t work_excl = work > g_slept_frame_us
                                 ? work - g_slept_frame_us
                                 : 0u;
        if (work_excl > 50000u)
            work_excl = 50000u;
        /* BETA1.1: menu em spin de yield (milhares/fr) inflava o
         * trabalho, zerava o sono permitido e girava mais -- ciclo
         * que derrubava o menu p/ 20fps. Spin nao e trabalho pos-
         * yield: teto de 3ms na estimativa quando ha spin. */
        if (!g_in_game && g_yield_calls_frame > 20 && work_excl > 3000u)
            work_excl = 3000u;
        g_yield_calls_frame = 0;
        g_prev_work_us = g_prev_work_us
                             ? (g_prev_work_us + work_excl) / 2u
                             : work_excl;
        g_prof_work_sum += work;
        g_prof_gl_sum += g_prof_gl_us;
        if (work > g_prof_worst_us)
            g_prof_worst_us = work;
        if (g_prof_frames < 300)
            g_prof_work_us[g_prof_frames] =
                work > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)work;
        /* Engasgo: frame de gameplay muito acima do orcamento, com
         * contexto p/ cacar a causa (sem logar em loading/transicao). */
        if (work > 34000 && g_menu_ready &&
            g_in_game) {
            static uint32_t last_spike_log_frame;
            g_prof_spikes++;
            if (s3e360_frames - last_spike_log_frame >= 60) {
                last_spike_log_frame = s3e360_frames;
                slog("s3e360: engasgo frame %u trabalho %.1f ms GL %.1f "
                     "draws %u verts %u tela %s",
                     s3e360_frames, (double)work / 1000.0,
                     (double)g_prof_gl_us / 1000.0, gl360_stat_draws,
                     gl360_stat_verts, mode_name());
            }
        }
        g_prof_frames++;
        if (g_prof_frames >= 300) {
            /* p95/p99 da janela (ordenacao de 300 a cada 300 frames) */
            uint32_t sorted[300];
            memcpy(sorted, g_prof_work_us, sizeof sorted);
            for (int i = 1; i < 300; i++) {
                uint32_t v = sorted[i];
                int j = i - 1;
                while (j >= 0 && sorted[j] > v) {
                    sorted[j + 1] = sorted[j];
                    j--;
                }
                sorted[j + 1] = v;
            }
            /* trabalho inclui o sono do yield do jogo; cpu = trabalho
             * sem esse sono (o custo real nosso+traduzido por frame).
             * yield real x pedido mostra overshoot do sleep. */
            double cpu_ms = ((double)g_prof_work_sum -
                             (double)g_prof_yield_real_us) /
                            g_prof_frames / 1000.0;
            slog("s3e360: perfil %u frames: trabalho %.2f ms/fr "
                 "p95 %.2f p99 %.2f pior %.2f, cpu %.2f, GL %.2f, "
                 "present %.2f, imports %u/fr, yield %u chamadas/"
                 "%llu ms (real %llu), pacing %llu ms, engasgos %u, "
                 "estado GPU %u applies/%u skips/%u grupos, malloc "
                 "%u (scan %u blocos) free %u, tela %s",
                 g_prof_frames,
                 (double)g_prof_work_sum / g_prof_frames / 1000.0,
                 sorted[284] / 1000.0, sorted[296] / 1000.0,
                 (double)g_prof_worst_us / 1000.0, cpu_ms,
                 (double)g_prof_gl_sum / g_prof_frames / 1000.0,
                 (double)g_prof_present_sum / g_prof_frames / 1000.0,
                 (s3e360_import_calls - g_prof_imports_start) /
                     g_prof_frames,
                 g_prof_yield_calls,
                 (unsigned long long)g_prof_yield_nap_ms,
                 (unsigned long long)(g_prof_yield_real_us / 1000u),
                 (unsigned long long)g_prof_pacing_ms, g_prof_spikes,
                 gl360_stat_state_applies, gl360_stat_state_skips,
                 gl360_stat_state_groups,
                 g_malloc_calls, g_malloc_scan_blocks, g_free_calls,
                 mode_name());
            slog("s3e360: cache RAM %u KiB hits %u miss %u fase %s",
                 g_ramcache_bytes / 1024, g_ramcache_hits,
                 g_ramcache_miss, g_last_level[0] ? g_last_level : "-");
            {
                /* top 3 chamadores por bytes vivos (vazamento) */
                int t0 = -1, t1 = -1, t2 = -1;
                for (int i = 0; i < CALLER_SLOTS; i++) {
                    if (!g_caller_tab[i].lr || g_caller_tab[i].bytes <= 0)
                        continue;
                    if (t0 < 0 || g_caller_tab[i].bytes > g_caller_tab[t0].bytes) { t2 = t1; t1 = t0; t0 = i; }
                    else if (t1 < 0 || g_caller_tab[i].bytes > g_caller_tab[t1].bytes) { t2 = t1; t1 = i; }
                    else if (t2 < 0 || g_caller_tab[i].bytes > g_caller_tab[t2].bytes) { t2 = i; }
                }
                slog("s3e360: heap usado %u de %u, blocos vivos %d, "
                     "top LR %08X:%lldB/%d %08X:%lldB/%d %08X:%lldB/%d",
                     g_mem_used, g_heap_hi - g_heap_lo, g_heap_live_blocks,
                     t0 >= 0 ? g_caller_tab[t0].lr : 0,
                     t0 >= 0 ? (long long)g_caller_tab[t0].bytes : 0LL,
                     t0 >= 0 ? g_caller_tab[t0].blocks : 0,
                     t1 >= 0 ? g_caller_tab[t1].lr : 0,
                     t1 >= 0 ? (long long)g_caller_tab[t1].bytes : 0LL,
                     t1 >= 0 ? g_caller_tab[t1].blocks : 0,
                     t2 >= 0 ? g_caller_tab[t2].lr : 0,
                     t2 >= 0 ? (long long)g_caller_tab[t2].bytes : 0LL,
                     t2 >= 0 ? g_caller_tab[t2].blocks : 0);
                /* leve7: top por BLOCOS (o vazamento e bloco pequeno
                 * em massa; por bytes ele some atras dos atlas) */
                int b0 = -1, b1 = -1, b2 = -1, b3 = -1;
                for (int i = 0; i < CALLER_SLOTS; i++) {
                    if (!g_caller_tab[i].lr || g_caller_tab[i].blocks <= 0)
                        continue;
                    if (b0 < 0 || g_caller_tab[i].blocks > g_caller_tab[b0].blocks) { b3 = b2; b2 = b1; b1 = b0; b0 = i; }
                    else if (b1 < 0 || g_caller_tab[i].blocks > g_caller_tab[b1].blocks) { b3 = b2; b2 = b1; b1 = i; }
                    else if (b2 < 0 || g_caller_tab[i].blocks > g_caller_tab[b2].blocks) { b3 = b2; b2 = i; }
                    else if (b3 < 0 || g_caller_tab[i].blocks > g_caller_tab[b3].blocks) { b3 = i; }
                }
                slog("s3e360: heap blocos top LR %08X:%d/%lldB "
                     "%08X:%d/%lldB %08X:%d/%lldB %08X:%d/%lldB",
                     b0 >= 0 ? g_caller_tab[b0].lr : 0,
                     b0 >= 0 ? g_caller_tab[b0].blocks : 0,
                     b0 >= 0 ? (long long)g_caller_tab[b0].bytes : 0LL,
                     b1 >= 0 ? g_caller_tab[b1].lr : 0,
                     b1 >= 0 ? g_caller_tab[b1].blocks : 0,
                     b1 >= 0 ? (long long)g_caller_tab[b1].bytes : 0LL,
                     b2 >= 0 ? g_caller_tab[b2].lr : 0,
                     b2 >= 0 ? g_caller_tab[b2].blocks : 0,
                     b2 >= 0 ? (long long)g_caller_tab[b2].bytes : 0LL,
                     b3 >= 0 ? g_caller_tab[b3].lr : 0,
                     b3 >= 0 ? g_caller_tab[b3].blocks : 0,
                     b3 >= 0 ? (long long)g_caller_tab[b3].bytes : 0LL);
                /* leve7: quem CRESCEU nesta janela (vazamento ativo) */
                int d0 = -1, d1 = -1, d2 = -1;
                for (int i = 0; i < CALLER_SLOTS; i++) {
                    if (!g_caller_tab[i].lr)
                        continue;
                    int32_t d = g_caller_tab[i].blocks -
                                g_caller_tab[i].prev_blocks;
                    if (d <= 0)
                        continue;
                    if (d0 < 0 || d > g_caller_tab[d0].blocks - g_caller_tab[d0].prev_blocks) { d2 = d1; d1 = d0; d0 = i; }
                    else if (d1 < 0 || d > g_caller_tab[d1].blocks - g_caller_tab[d1].prev_blocks) { d2 = d1; d1 = i; }
                    else if (d2 < 0 || d > g_caller_tab[d2].blocks - g_caller_tab[d2].prev_blocks) { d2 = i; }
                }
                slog("s3e360: heap crescimento LR %08X:+%d %08X:+%d "
                     "%08X:+%d",
                     d0 >= 0 ? g_caller_tab[d0].lr : 0,
                     d0 >= 0 ? g_caller_tab[d0].blocks - g_caller_tab[d0].prev_blocks : 0,
                     d1 >= 0 ? g_caller_tab[d1].lr : 0,
                     d1 >= 0 ? g_caller_tab[d1].blocks - g_caller_tab[d1].prev_blocks : 0,
                     d2 >= 0 ? g_caller_tab[d2].lr : 0,
                     d2 >= 0 ? g_caller_tab[d2].blocks - g_caller_tab[d2].prev_blocks : 0);
                for (int i = 0; i < CALLER_SLOTS; i++)
                    g_caller_tab[i].prev_blocks = g_caller_tab[i].blocks;
            }
            g_prof_work_sum = g_prof_gl_sum = g_prof_present_sum = 0;
            g_prof_worst_us = 0;
            g_prof_frames = 0;
            g_prof_imports_start = s3e360_import_calls;
            g_prof_yield_calls = 0;
            g_prof_yield_nap_ms = 0;
            g_prof_yield_real_us = 0;
            g_prof_pacing_ms = 0;
            g_prof_spikes = 0;
            gl360_stat_state_applies = gl360_stat_state_skips =
                gl360_stat_state_groups = 0;
            g_malloc_calls = g_malloc_scan_blocks = g_free_calls = 0;
        }
    }
    g_prof_gl_us = 0;
    s3e360_frames++;
    if (s3e360_frames == 1) {
        slog("s3e360: primeiro frame (eglSwapBuffers)");
        g_first_frame_ms = now_ms();
        g_swap_deadline_us = now_us() + pace_period_us();
    } else if (s3e360_frames % 600 == 0) {
        uint64_t elapsed = now_ms() - g_first_frame_ms;
        slog("s3e360: frame %u, media %llu.%03llu ms/frame desde o "
             "primeiro",
             s3e360_frames,
             (unsigned long long)(elapsed / s3e360_frames),
             (unsigned long long)((elapsed % s3e360_frames) * 1000u /
                                  s3e360_frames));
        int top_idx[8];
        for (int rank = 0; rank < 8; rank++) {
            int best = -1;
            for (int i = 0; i < g_seen_n; i++) {
                int skip = 0;
                for (int r = 0; r < rank; r++)
                    if (i == top_idx[r])
                        skip = 1;
                if (!skip && (best < 0 ||
                              g_seen[i].count > g_seen[best].count))
                    best = i;
            }
            if (best < 0)
                break;
            top_idx[rank] = best;
            slog("s3e360: top%d %s x%u", rank + 1, g_seen[best].name,
                 g_seen[best].count);
        }
    }
    /* leve9/BETA1.1: SEM pacing no swap. Era a 3a espera somando
     * (yield do guest + pacing aqui + vblank do present): menu com
     * trabalho 3,4ms dormia 11,9ms aqui, sleep estourava o vblank
     * e o present esperava o proximo = frame de 33-50ms (20-30fps
     * no menu do comeco, missed 6442/17758 no log leve8). Quem
     * paceia e o yield (orcamento) + present/vblank. */
    {
        uint64_t pt0 = now_us();
        gl360_swap_buffers();
        uint64_t pdt = now_us() - pt0;
        g_prof_present_sum += pdt;
        if (pdt > 20000u)
            pdt = 20000u;
        g_prev_present_us = g_prev_present_us
                                ? (g_prev_present_us + pdt) / 2u
                                : pdt;
    }
    if (g_hooks.frame_present &&
        g_hooks.frame_present(s3e360_frames, s3e360_last_import) != 0) {
        slog("s3e360: frame_present pediu saida limpa");
        exit_longjmp(S3E360_EXIT_STOP);
        return 1;
    }
    /* Paceia p/ ~16,7 ms: deadline acumulado em us, sleep em ms
     * (piso), entao os periodos alternam 16/17 ms na media certa. */
    /* Sem pacing nosso no swap: o jogo ja paceia no s3eDeviceYield
     * (e o present do console sincroniza no vblank). Somar os dois
     * dava frame ~22 ms (~45 fps) no console mesmo com trabalho
     * menor; no loading eram ~119 frames de logo dormindo a toa.
     * Deadline so p/ referencia de perfil. */
    g_swap_deadline_us = now_us() + pace_period_us();
    (void)g_pacing_total_ms;
    (void)g_prof_pacing_ms;

    vt_frame_done(); /* dt do guest = 16 ms/frame (ver timer virtual) */
    g_slept_frame_us = 0;
    input_pump();
    timers_fire();
    check_limits();
    g_prof_frame_start_us = now_us();
    return 1; /* EGL_TRUE */
}

/* ---- cutscene flipbook (v1.0): MP4 da copia do Hent convertido
 * offline p/ DXT1 640x360 @12,5fps + MP3 (arquivos .v360 em Video no pacote).
 * Toca bloqueando no s3eVideoPlay, pulavel com A/B/Start; Back sai.
 * Sem arquivo convertido, retorna erro como antes (jogo segue). */
static int video_play(const char *guest_name)
{
    const char *base = strrchr(guest_name, '/');
    base = base ? base + 1 : guest_name;
    char stem[64];
    snprintf(stem, sizeof stem, "%s", base);
    char *dot = strrchr(stem, '.');
    if (dot)
        *dot = 0;
    char path[1024], mp3[1024];
    snprintf(path, sizeof path, "%sVideo/%s.v360", g_data_dir, stem);
    snprintf(mp3, sizeof mp3, "%sVideo/%s.mp3", g_data_dir, stem);
    FILE *f = fopen(path, "rb");
    if (!f) {
        slog("s3e360: cutscene %s sem flipbook (%s)", guest_name, path);
        return S3E_ERR;
    }
    uint8_t hdr[18]; /* 4s + 3xH + 2xI, sem padding */
    if (fread(hdr, 1, sizeof hdr, f) != sizeof hdr ||
        memcmp(hdr, "V360", 4) != 0) {
        fclose(f);
        return S3E_ERR;
    }
    int w = hdr[4] | hdr[5] << 8;
    int h = hdr[6] | hdr[7] << 8;
    int fps100 = hdr[8] | hdr[9] << 8;
    uint32_t frame_bytes = (uint32_t)hdr[10] | (uint32_t)hdr[11] << 8 |
                           (uint32_t)hdr[12] << 16 | (uint32_t)hdr[13] << 24;
    uint32_t frames = (uint32_t)hdr[14] | (uint32_t)hdr[15] << 8 |
                      (uint32_t)hdr[16] << 16 | (uint32_t)hdr[17] << 24;
    uint8_t *buf = (uint8_t *)malloc(frame_bytes);
    if (!buf || !w || !h || !fps100) {
        free(buf);
        fclose(f);
        return S3E_ERR;
    }
    setvbuf(f, NULL, _IOFBF, 1024 * 1024);
    slog("s3e360: cutscene %s tocando (%dx%d, %u frames; A/B/Start pula)",
         stem, w, h, frames);
#if SOUND360_ENABLE
    sound360_audio_play_file(mp3, 1);
#endif
    uint32_t prev = g_hooks.input_held ? g_hooks.input_held() : 0;
    uint64_t t0 = now_ms();
    int skipped = 0;
    for (uint32_t i = 0; i < frames; i++) {
        if (fread(buf, 1, frame_bytes, f) != frame_bytes)
            break;
        gl360_video_frame_dxt1(buf, w, h);
        gl360_swap_buffers();
        uint64_t due = t0 + (uint64_t)(i + 1) * 100000u / (uint32_t)fps100;
        while (now_ms() < due) {
            uint32_t held = g_hooks.input_held ? g_hooks.input_held() : 0;
            uint32_t pressed = held & ~prev;
            prev = held;
            if ((pressed & (S3E360_IN_A | S3E360_IN_B | S3E360_IN_START)) ||
                (i > 6 && (held & (S3E360_IN_A | S3E360_IN_B |
                                   S3E360_IN_START)))) {
                skipped = 1;
                break;
            }
            if (pressed & S3E360_IN_BACK) {
                free(buf);
                fclose(f);
#if SOUND360_ENABLE
                sound360_audio_stop();
#endif
                exit_longjmp(S3E360_EXIT_BACK);
            }
            sleep_ms(4);
        }
        if (skipped)
            break;
    }
#if SOUND360_ENABLE
    sound360_audio_stop();
#endif
    free(buf);
    fclose(f);
    slog("s3e360: cutscene %s %s", stem, skipped ? "pulada" : "terminou");
    return S3E_OK;
}

static uint32_t handle_egl(const char *name, const uint32_t *a)
{
    if (!strcmp(name, "eglSwapBuffers"))
        return (uint32_t)egl_swap_buffers();
    if (!strcmp(name, "eglGetError"))
        return 0x3000; /* EGL_SUCCESS */
    if (!strcmp(name, "eglInitialize")) {
        guest_wr32(a[1], 1);
        guest_wr32(a[2], 4);
        return 1;
    }
    if (!strcmp(name, "eglGetConfigs") || !strcmp(name, "eglChooseConfig")) {
        /* GetConfigs(dpy, configs, size, num);
         * ChooseConfig(dpy, attrs, configs, size, num) */
        int base = !strcmp(name, "eglChooseConfig") ? 1 : 0;
        if (guest_ok(a[base + 1], 4) && (int32_t)a[base + 2] > 0)
            guest_wr32(a[base + 1], 1);
        guest_wr32(a[base + 3], 1);
        return 1;
    }
    if (!strcmp(name, "eglGetConfigAttrib")) {
        static const int32_t attrs[][2] = {
            {0x3020, 32}, {0x3021, 0}, {0x3022, 8}, {0x3023, 8},
            {0x3024, 8},  {0x3025, 24}, {0x3026, 8}, {0x3027, 0x3038},
            {0x3028, 1},  {0x302E, 0},  {0x3031, 0}, {0x3032, 0},
            {0x3033, 4},  {0x3040, 4},  {0x3038, 0}, {0x302F, 0},
            {0x3039, 1},  {0x303A, 1},  {0x303B, S3E360_SCREEN_W},
            {0x303C, S3E360_SCREEN_H},
        };
        int32_t value = 0;
        for (size_t i = 0; i < sizeof attrs / sizeof attrs[0]; i++)
            if (attrs[i][0] == (int32_t)a[2])
                value = attrs[i][1];
        guest_wr32(a[3], (uint32_t)value);
        return 1;
    }
    if (!strcmp(name, "eglQueryContext")) {
        int32_t value;
        switch (a[2]) {
        case 0x3098: value = 2; break;      /* CLIENT_VERSION */
        case 0x3028: value = 1; break;      /* CONFIG_ID */
        case 0x3086: value = 0x3084; break; /* RENDER_BUFFER: back */
        default: value = 2; break;
        }
        guest_wr32(a[3], (uint32_t)value);
        return 1;
    }
    if (!strcmp(name, "eglQuerySurface")) {
        int32_t value = a[2] == 0x3057   ? S3E360_SCREEN_W
                        : a[2] == 0x3056 ? S3E360_SCREEN_H
                                         : 0;
        guest_wr32(a[3], (uint32_t)value);
        return 1;
    }
    if (!strcmp(name, "eglQueryString")) {
        const char *s = a[1] == 0x3054 ? ""        /* EXTENSIONS */
                        : a[1] == 0x3053 ? "OpenGL_ES" /* CLIENT_APIS */
                        : a[1] == 0x3055 ? "Vector360" /* VENDOR */
                                         : "1.4";      /* VERSION */
        return guest_fixed_str(s);
    }
    if (!strcmp(name, "eglGetProcAddress")) {
        char proc[128];
        if (!guest_read_str(a[0], proc, sizeof proc))
            return 0;
        uint32_t addr = glproc_address(proc);
        slog("s3e360: eglGetProcAddress(%s) -> 0x%08X", proc, addr);
        return addr;
    }
    if (!strcmp(name, "eglGetDisplay") ||
        !strcmp(name, "eglGetCurrentDisplay") ||
        !strcmp(name, "eglGetCurrentContext") ||
        !strcmp(name, "eglGetCurrentSurface") ||
        !strcmp(name, "eglCreateContext") ||
        !strcmp(name, "eglCreateWindowSurface") ||
        !strcmp(name, "eglCreatePbufferSurface"))
        return 1; /* handle falso */
    /* BindAPI, MakeCurrent, Destroy*, Terminate, SwapInterval, ... */
    return 1; /* EGL_TRUE */
}

/* GL: camada gl360 (ver gl360.h). */
static uint32_t handle_gl(const char *name, const uint32_t *a)
{
    /* So glGet* passa pela cadeia abaixo; sem a guarda, todo import
     * GL quente (~750/fr no menu) pagava 10 strcmp aqui antes do
     * dispatch do gl360. */
    if (name[2] != 'G')
        return gl360_handle(name, a);
    if (!strcmp(name, "glGetString")) {
        const char *str = a[0] == 0x1F00   ? "Vector360"
                          : a[0] == 0x1F01 ? "Xbox 360 Xenos"
                          : a[0] == 0x1F02 ? "OpenGL ES 2.0"
                          : a[0] == 0x8B8C ? "OpenGL ES GLSL ES 1.00"
                          : a[0] == 0x1F03
                              ? "GL_OES_texture_npot "
                                "GL_OES_compressed_ETC1_RGB8_texture"
                              : "";
        return guest_fixed_str(str);
    }
    if (!strcmp(name, "glGetShaderSource")) {
        guest_wr32(a[2], 0);
        guest_write_str(a[3], "", 1);
        return 0;
    }
    if (!strcmp(name, "glGetFramebufferAttachmentParameteriv") ||
        !strcmp(name, "glGetBufferParameteriv") ||
        !strcmp(name, "glGetRenderbufferParameteriv") ||
        !strcmp(name, "glGetTexParameteriv") ||
        !strcmp(name, "glGetVertexAttribiv") ||
        !strcmp(name, "glGetUniformiv") ||
        !strcmp(name, "glGetQueryiv") ||
        !strcmp(name, "glGetQueryObjectuiv")) {
        guest_wr32(a[2], 0);
        return 0;
    }
    return gl360_handle(name, a);
}

/* ---------------- device / debug / timer / yield ---------------- */

static int64_t utc_ms(void)
{
    time_t t = time(NULL);
    if (t > 0)
        return (int64_t)t * 1000 + (int64_t)(now_ms() % 1000u);
    return (int64_t)now_ms();
}

static int64_t tm_as_utc_seconds(const struct tm *tm)
{
    /* Dias desde 1970-01-01 (algoritmo civil de Howard Hinnant). */
    int y = tm->tm_year + 1900;
    int m = tm->tm_mon + 1;
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m > 2 ? m - 3 : m + 9) + 2u) / 5u +
                   (unsigned)tm->tm_mday - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    return days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec;
}

static int64_t localtime_offset_ms(void)
{
    time_t t = time(NULL);
    if (t <= 0)
        return 0;
    struct tm *lt = localtime(&t);
    if (!lt)
        return 0;
    struct tm local_copy = *lt;
    struct tm *gt = gmtime(&t);
    if (!gt)
        return 0;
    struct tm utc_copy = *gt;
    return (tm_as_utc_seconds(&local_copy) - tm_as_utc_seconds(&utc_copy)) *
           1000;
}

static void device_yield(int32_t ms, int until_event)
{
    /* leve7: no spin do menu o guest chama yield dezenas de vezes
     * por frame e cada uma rodava input_pump inteiro (som, gestos,
     * cursor, FPS). Pump no maximo a cada 2 ms reais; timers e
     * limites continuam em toda chamada. */
    {
        static uint64_t last_pump_us;
        uint64_t t = now_us();
        if (t - last_pump_us >= 2000u) {
            last_pump_us = t;
            input_pump();
            /* leve8: timers/limites tambem so aqui -- no spin do
             * menu eram 25-82 mil yields/300 frames no console,
             * cada um varrendo timers e lendo o controle. */
            timers_fire();
            check_limits();
        }
    }
    /* O yield E o pacing do jogo (espera o proximo frame; sem sono
     * ele gira milhoes de chamadas - medido no host). Quem nao pode
     * somar e o pacing do nosso swap: ver egl_swap_buffers. */
    uint32_t want = until_event
                        ? (ms > 0 && ms < 16 ? (uint32_t)ms : 16u)
                        : (ms > 0 ? (uint32_t)ms : 0u);
    uint32_t nap = want > 100 ? 100u : want;
    /* Relogio virtual: o tempo que o jogo pediu p/ esperar passa
     * no relogio dele mesmo se o sono real for encurtado abaixo
     * (loading) ou o trabalho ja tiver estourado o frame. */
    vt_advance(nap ? nap : 1u);
    /* Sono real: com o relogio virtual o jogo sempre pede ~16 ms
     * (o trabalho nao avanca o relogio dele), entao dormir o pedido
     * somaria trabalho+16 e desaceleraria ate frame leve. Dorme so
     * o que falta p/ 16 ms reais desde o swap anterior -- o mesmo
     * pacing de antes, medido no relogio real. Pedido >16 ms nao
     * e pacing de frame: mantem o sono pedido. */
    if (want && want <= VT_FRAME_MS && g_menu_ready &&
        gl360_stat_draws >= 12 && g_prev_work_us) {
        /* leve7 (menu ~20fps no comeco): desconta tambem a espera de
         * vblank do present -- sono do yield + trabalho + present
         * somando passava de 16,67 e perdia o vblank (frame de
         * 33 ms). Pacing unico: periodo total mira 16,67. */
        uint64_t busy_us = g_prev_work_us + g_prev_present_us;
        uint64_t period_us = pace_period_us() - 2000u; /* margem vblank+overshoot sleep */
        uint64_t allowed_us = busy_us < period_us ? period_us - busy_us : 0u;
        uint64_t remain_us = allowed_us > g_slept_frame_us
                                 ? allowed_us - g_slept_frame_us
                                 : 0u;
        uint32_t cap_ms = (uint32_t)(remain_us / 1000u);
        if (nap > cap_ms)
            nap = cap_ms; /* leve9: pacing so limita, nunca soma */
    }
    /* BETA1.1: yield(0) em spin no menu (milhares/fr esperando o
     * relogio real) vira sono de 1ms: guest acorda, confere o
     * prazo e dorme de novo, sem queimar CPU nem atrasar o swap
     * alem do vblank. So com tela pronta desenhando. */
    if (!nap && !g_in_game && g_menu_ready && gl360_stat_draws >= 12 &&
        g_prof_frame_start_us &&
        now_us() - g_prof_frame_start_us < 14000u)
        nap = 1;
    /* leve4: dormindo durante loading e tempo morto (152 yields/909ms
     * na janela da fase). Pacing normal so com tela pronta desenhando. */
    if ((!g_menu_ready || gl360_stat_draws < 20) && nap > 1)
        nap = 1;
    g_yield_calls_total++;
    g_yield_calls_frame++;
    g_yield_nap_total_ms += nap;
    g_prof_yield_calls++;
    g_prof_yield_nap_ms += nap;
    /* Compensacao de overshoot do sleep: se o sono real passa do
     * pedido de forma consistente (>=0,9 ms de media movel, medido
     * aqui e no perfil), dorme 1 ms a menos em naps >=4 ms p/ acordar
     * no prazo do jogo em vez de estourar o vblank. Sem overshoot
     * provado, nao mexe: acordar cedo demais faria o jogo girar em
     * yield curto. */
    static int32_t overshoot_ema_us;
    uint32_t nap_adj = nap;
    if (nap >= 4 && overshoot_ema_us >= 900)
        nap_adj = nap - 1;
#ifndef __XSDK__
    if (getenv("VECTOR360_FAST")) nap_adj = 0; /* host: sem sono real */
#endif
    uint64_t sleep_t0 = now_us();
    sleep_ms(nap_adj);
    uint64_t slept_us = now_us() - sleep_t0;
    g_prof_yield_real_us += slept_us;
    g_slept_frame_us += slept_us;
    if (nap_adj > 0) {
        int32_t sample = (int32_t)slept_us - (int32_t)nap_adj * 1000;
        if (sample > 8000)
            sample = 8000;
        if (sample < -2000)
            sample = -2000;
        overshoot_ema_us += (sample - overshoot_ema_us) / 8;
        timers_fire();
        check_limits();
    }
}

/* Dono real do malloc: o LR imediato e quase sempre o wrapper
 * generico do IwMem (fn_4a3452b0 malloc / fn_4a3452e8 realloc, que
 * chamam o mgr via vtable) -- top LR do perfil era sempre ele e nao
 * dizia quem vaza. O retorno p/ o dono esta na pilha guest:
 * malloc push {r4,lr} -> [sp+4]; realloc push {r3,r4,r5,lr} ->
 * [sp+12]. Fora do wrapper, LR direto. */
static uint32_t malloc_caller_of(Cpu *c)
{
    uint32_t lr = c->r[14], sp = c->r[13];
    if (lr == 0x4A3452C8u && guest_ok(sp + 4u, 4))
        return guest_rd32(sp + 4u);
    if (lr == 0x4A345308u && guest_ok(sp + 12u, 4))
        return guest_rd32(sp + 12u);
    return lr;
}

/* ---------------- dispatch ---------------- */

#define EQ(s) (strcmp(name, (s)) == 0)

/* Cache addr -> nome normalizado (teste7): sem ele cada import pagava
 * snprintf + 2x strstr + scan linear do seen_note (~350 entradas);
 * na gameplay sao ~2000 imports/frame.
 * Hash: os slots de import sao contiguos de 4 em 4 bytes; o indice
 * antigo (addr>>4) fazia 4 imports vizinhos dividirem o slot --
 * s3eMallocBase e s3eFileRead colidiam, s3eFreeBase e s3eReallocBase
 * idem, DecompRead com glUniformMatrix4fv: 458 mil misses em 810 mil
 * imports de boot (medido), cada miss com snprintf+strstr+seen_note.
 * Multiplicativo sobre addr>>2 espalha os slots contiguos.
 * kind: imports quentes do loading despacham por enum, sem varrer a
 * cadeia de ~60 strcmp ate s3eFileRead/GetChar/DecompRead. */
#define DCACHE_SIZE 4096
enum {
    DK_NONE, DK_MALLOC, DK_FREE, DK_REALLOC, DK_FILEREAD, DK_GETCHAR,
    DK_DECOMPREAD, DK_FILESEEK, DK_FILETELL, DK_FILEEOF, DK_FILESIZE,
    DK_FILECLOSE, DK_TIMERMS
};
static struct {
    uint32_t addr;
    const char *name; /* estavel (dup do seen_note) */
    int seen_idx;
    int kind;
} g_dcache[DCACHE_SIZE];
static int dispatch_kind(const char *name)
{
    if (name[0] != 's' || name[1] != '3' || name[2] != 'e' || !name[3])
        return DK_NONE;
    switch (name[3]) { /* "s3eX..." */
    case 'M':
        if (!strcmp(name, "s3eMallocBase")) return DK_MALLOC;
        break;
    case 'F':
        if (!strcmp(name, "s3eFreeBase")) return DK_FREE;
        if (!strcmp(name, "s3eFileRead")) return DK_FILEREAD;
        if (!strcmp(name, "s3eFileGetChar")) return DK_GETCHAR;
        if (!strcmp(name, "s3eFileSeek")) return DK_FILESEEK;
        if (!strcmp(name, "s3eFileTell")) return DK_FILETELL;
        if (!strcmp(name, "s3eFileEOF")) return DK_FILEEOF;
        if (!strcmp(name, "s3eFileGetSize")) return DK_FILESIZE;
        if (!strcmp(name, "s3eFileClose")) return DK_FILECLOSE;
        break;
    case 'R':
        if (!strcmp(name, "s3eReallocBase")) return DK_REALLOC;
        break;
    case 'C':
        if (!strcmp(name, "s3eCompressionDecompRead"))
            return DK_DECOMPREAD;
        break;
    case 'T':
        if (!strcmp(name, "s3eTimerGetMs")) return DK_TIMERMS;
        break;
    }
    return DK_NONE;
}

int s3e360_dispatch(Cpu *c, uint32_t addr, const char *import_name)
{
    if (!c)
        return 0;

    /* Enderecos sinteticos primeiro. */
    int thread_idx = -1, glproc_idx = -1;
    if (addr >= S3E360_THREAD_BASE && addr < S3E360_GLPROC_BASE) {
        uint32_t off = addr - S3E360_THREAD_BASE;
        if (off % S3E360_SYNTHETIC_STRIDE == 0 &&
            off / S3E360_SYNTHETIC_STRIDE < 20)
            thread_idx = (int)(off / S3E360_SYNTHETIC_STRIDE);
        else
            return 0;
    } else if (addr >= S3E360_GLPROC_BASE) {
        uint32_t off = addr - S3E360_GLPROC_BASE;
        if (off % S3E360_SYNTHETIC_STRIDE == 0 &&
            off / S3E360_SYNTHETIC_STRIDE < (uint32_t)g_glproc_n)
            glproc_idx = (int)(off / S3E360_SYNTHETIC_STRIDE);
        else
            return 0;
    }

    /* oficial1.1 caminho quente: thread[4] (id, chamado a cada
     * malloc pelo IwMem), locks e malloc/free/realloc/timer com
     * kind em cache despacham direto, sem snprintf/seen/last8/
     * buffers de pilha. Log Beta Final: churn malloc/free/thread
     * repetido, imports 2400-4400/fr. Heartbeat/limites mantidos. */
    if (g_inited && (thread_idx >= 0 ||
                     g_dcache[(((addr >> 2) * 2654435761u) >> 20)].addr == addr)) {
        int fslot = (int)(((addr >> 2) * 2654435761u) >> 20);
        int fkind = thread_idx >= 0 ? -1 : g_dcache[fslot].kind;
        if (thread_idx >= 0 || fkind == DK_MALLOC || fkind == DK_FREE ||
            fkind == DK_REALLOC || fkind == DK_TIMERMS) {
            s3e360_import_calls++;
            if ((s3e360_import_calls & 8191u) == 0) {
                check_limits();
                if (g_menu_ready &&
                    (s3e360_import_calls & 131071u) == 0)
                    log_summary("heartbeat");
            }
            if (g_running && g_run_max_imports &&
                s3e360_import_calls - g_run_start_imports >
                    g_run_max_imports) {
                slog("s3e360: orcamento de %u imports atingido",
                     g_run_max_imports);
                exit_longjmp(S3E360_EXIT_BUDGET);
            }
            if (thread_idx >= 0) {
                uint32_t ta[4] = {c->r[0], c->r[1], c->r[2], c->r[3]};
                c->r[0] = thread_dispatch(thread_idx, ta);
            } else if (fkind == DK_MALLOC) {
                g_malloc_caller = malloc_caller_of(c);
                c->r[0] = guest_malloc(c->r[0]);
                g_malloc_caller = 0;
            } else if (fkind == DK_FREE) {
                guest_free(c->r[0]);
                c->r[0] = 0;
            } else if (fkind == DK_REALLOC) {
                g_malloc_caller = malloc_caller_of(c);
                c->r[0] = guest_realloc(c->r[0], c->r[1]);
                g_malloc_caller = 0;
            } else { /* DK_TIMERMS: retorno 64-bit em r0/r1 */
                uint64_t t = guest_timer_ms();
                c->r[0] = (uint32_t)t;
                c->r[1] = (uint32_t)(t >> 32);
            }
            return 1;
        }
    }

    char name_buf[128];
    const char *raw = import_name;
    const char *name_fast = NULL;
    int dcache_slot =
        (int)(((addr >> 2) * 2654435761u) >> (32 - 12));
    /* O addr e a identidade do import (slot/sintetico); o cache vale
     * tambem quando o chamador passa o nome -- recomp_call_external
     * passa sempre, e exigir NULL aqui fazia o cache nunca acertar
     * no caminho do codigo traduzido (458 mil misses/810 mil). */
    int dcache_hit = g_dcache[dcache_slot].addr == addr &&
                     g_dcache[dcache_slot].name;
    if (dcache_hit)
        LP_INC(g_lp_dcache_hit);
    else
        LP_INC(g_lp_dcache_miss);
    if (dcache_hit) {
        name_fast = g_dcache[dcache_slot].name;
    } else if (thread_idx >= 0) {
        snprintf(name_buf, sizeof name_buf, "s3eThread[%d]", thread_idx);
    } else if (glproc_idx >= 0) {
        snprintf(name_buf, sizeof name_buf, "%s", g_glproc_names[glproc_idx]);
    } else {
        if (!raw)
            raw = recomp_import_name(addr);
        if (!raw || !*raw)
            return 0; /* nao e import nem sintetico conhecido */
        /* Fast path: nome ja normalizado (sem '_' inicial nem
         * "__slotN") usa o ponteiro cru, sem snprintf por import --
         * sao ~870 mil imports so no loading. (Antes o snprintf e o
         * strstr rodavam mesmo no fast path.) */
        if (raw[0] != '_' && !strstr(raw, "__slot")) {
            name_fast = raw;
            name_buf[0] = 0;
        } else
            snprintf(name_buf, sizeof name_buf, "%s", raw);
        /* Normaliza sufixo "__slotN". */
        char *slot = strstr(name_buf, "__slot");
        if (slot && slot[6]) {
            int digits = 1;
            for (const char *p = slot + 6; *p; p++)
                if (!isdigit((unsigned char)*p))
                    digits = 0;
            if (digits)
                *slot = 0;
        }
        if (name_buf[0] == '_' &&
            (!strncmp(name_buf + 1, "s3e", 3) ||
             !strncmp(name_buf + 1, "gl", 2) ||
             !strncmp(name_buf + 1, "egl", 3)))
            memmove(name_buf, name_buf + 1, strlen(name_buf));
        if (!name_fast && !name_buf[0])
            return 0;
    }
    const char *name = name_fast ? name_fast : name_buf;
    int dkind = dcache_hit ? g_dcache[dcache_slot].kind : DK_NONE;

    uint32_t a[10] = {0};
    for (int i = 0; i < 4; i++)
        a[i] = c->r[i];
    /* Args de pilha (5o+) so gl* e s3eSoundChannelPlay usam; ler os
     * 6 com byte-swap em TODO import custava no caminho quente
     * (~2000 imports/frame: thread/malloc/free nao usam pilha). */
    if (thread_idx < 0 && dkind == DK_NONE) {
        if (name[0] == 'g' && name[1] == 'l')
            for (int i = 4; i < 10; i++)
                a[i] = guest_rd32(c->r[13] + (uint32_t)(i - 4) * 4u);
        else if (name[0] == 's' && name[3] == 'S' &&
                 strcmp(name, "s3eSoundChannelPlay") == 0)
            a[4] = guest_rd32(c->r[13]);
    }

    s3e360_import_calls++;
    int first = 0;
    const char *stable;
    if (dcache_hit) {
        stable = name_fast;
        if (g_dcache[dcache_slot].seen_idx >= 0)
            g_seen[g_dcache[dcache_slot].seen_idx].count++;
    } else {
        stable = seen_note(name, &first);
        if (stable && g_seen_last_idx >= 0) {
            g_dcache[dcache_slot].addr = addr;
            g_dcache[dcache_slot].name = stable;
            g_dcache[dcache_slot].seen_idx = g_seen_last_idx;
            g_dcache[dcache_slot].kind = dispatch_kind(stable);
            dkind = g_dcache[dcache_slot].kind;
        }
    }
    s3e360_last_import = stable;
    g_last8[g_last8_pos] = stable;
    g_last8_pos = (g_last8_pos + 1) & 7;
    if (first)
        slog("s3e360: import %s(r0=0x%08X r1=0x%08X r2=0x%08X r3=0x%08X) "
             "@0x%08X",
             name, a[0], a[1], a[2], a[3], addr);
    /* Heartbeat espacado (flush no USB a cada linha nao pode custar
     * o loading) + Back checado durante o loading sincrono, que nao
     * passa por yield/swap: sem isto o console parecia travado e nem
     * o Back respondia. input_held le o controle direto, sem pump. */
    {
        static uint32_t hb_left = 10000;
        if (--hb_left == 0) {
            hb_left = g_menu_ready ? 200000u : 10000u;
            log_summary("heartbeat");
        }
    }
    if ((s3e360_import_calls & 8191u) == 0)
        check_limits();

    if (g_running && g_run_max_imports &&
        s3e360_import_calls - g_run_start_imports > g_run_max_imports) {
        slog("s3e360: orcamento de %u imports atingido", g_run_max_imports);
        exit_longjmp(S3E360_EXIT_BUDGET);
    }

    if (!g_inited) {
        c->r[0] = 0;
        return 1;
    }

    uint32_t ret = 0;
    uint64_t ret64 = 0;
    int is64 = 0;
    char s0[1024], s1[256];

    if (thread_idx >= 0) {
        ret = thread_dispatch(thread_idx, a);
    } else if (dkind == DK_MALLOC) {
        g_malloc_caller = malloc_caller_of(c);
        ret = guest_malloc(a[0]);
        g_malloc_caller = 0;
    }
    else if (dkind == DK_FREE)
        guest_free(a[0]);
    else if (dkind == DK_REALLOC) {
        g_malloc_caller = malloc_caller_of(c);
        ret = guest_realloc(a[0], a[1]);
        g_malloc_caller = 0;
    }
    else if (dkind == DK_FILEREAD) {
        int idx = file_index(a[3]);
        ret = idx >= 0 ? file_read_idx(idx, a[0], a[1], a[2]) : 0;
    } else if (dkind == DK_GETCHAR) {
        LP_INC(g_lp_getchar);
        int idx = file_index(a[0]);
        if (idx < 0 || g_files[idx].kind == F_SINK) {
            ret = (uint32_t)-1;
        } else {
            if (g_files[idx].gc_pos >= g_files[idx].gc_len)
                file_gc_refill(idx);
            ret = g_files[idx].gc_pos < g_files[idx].gc_len
                      ? g_files[idx].gc_buf[g_files[idx].gc_pos++]
                      : (uint32_t)-1;
        }
    } else if (dkind == DK_DECOMPREAD) {
        int idx = (int)a[0] - 1;
        uint32_t want = guest_rd32(a[2]);
        LP_INC(g_lp_decomp_read);
#ifdef S3E360_LOAD_PROFILE
        g_lp_decomp_hist[want <= 4 ? 0 : want <= 16 ? 1 : want <= 64 ? 2 :
                         want <= 256 ? 3 : want <= 1024 ? 4 :
                         want <= 8192 ? 5 : 6]++;
#endif
        if (idx < 0 || idx >= DECOMP_MAX || !g_decomp[idx].used ||
            !guest_ok(a[1], 1) || !guest_ok(a[2], 4) || !want ||
            !decomp_fill(idx)) {
            if (guest_ok(a[2], 4))
                guest_wr32(a[2], 0);
            ret = S3E_ERR;
        } else {
            uint32_t avail = g_decomp[idx].out_len - g_decomp[idx].out_pos;
            uint32_t n = want < avail ? want : avail;
            if (n && guest_ok(a[1], n))
                memcpy(guest_ptr(a[1]),
                       g_decomp[idx].out + g_decomp[idx].out_pos, n);
            else
                n = 0;
            g_decomp[idx].out_pos += n;
            guest_wr32(a[2], n);
            ret = n ? S3E_OK : S3E_ERR;
        }
    } else if (dkind == DK_FILESEEK) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_seek_idx(idx, (int32_t)a[1],
                                                 (int32_t)a[2])
                       : S3E_ERR;
    } else if (dkind == DK_FILETELL) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_tell_idx(idx) : (uint32_t)-1;
    } else if (dkind == DK_FILEEOF) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_eof_idx(idx) : 1u;
    } else if (dkind == DK_FILESIZE) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_size_idx(idx) : (uint32_t)-1;
    } else if (dkind == DK_FILECLOSE) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_close_idx(idx) : S3E_ERR;
    } else if (dkind == DK_TIMERMS) {
        is64 = 1;
        ret64 = guest_timer_ms();
    } else if (EQ("s3eMallocBase")) {
        g_malloc_caller = malloc_caller_of(c);
        ret = guest_malloc(a[0]);
        g_malloc_caller = 0;
    }
    else if (EQ("s3eFreeBase"))
        guest_free(a[0]);
    else if (EQ("s3eReallocBase")) {
        g_malloc_caller = malloc_caller_of(c);
        ret = guest_realloc(a[0], a[1]);
        g_malloc_caller = 0;
    }
    else if (!strncmp(name, "egl", 3)) {
        ret = handle_egl(name, a);
    } else if (!strncmp(name, "gl", 2)) {
        /* leve4: cronometrar todo import GL custava 2x now_us por
         * chamada (~1200/fr). Amostra 1/32 e escala; GL do perfil
         * vira estimativa, trabalho/cpu continuam exatos. */
        static uint32_t gl_sample;
        int timed = ((++gl_sample & 31u) == 0);
        uint64_t gt0 = timed ? now_us() : 0;
        ret = handle_gl(name, a);
        uint64_t gdt = timed ? (now_us() - gt0) * 32u : 0;
        g_prof_gl_us += gdt;
        if (timed && gdt > 256000 && g_menu_ready) {
            static uint32_t last_gl_spike_frame;
            if (s3e360_frames - last_gl_spike_frame >= 60) {
                last_gl_spike_frame = s3e360_frames;
                slog("s3e360: GL lento %s %.1f ms frame %u tela %s",
                     name, (double)gdt / 1000.0, s3e360_frames,
                     mode_name());
            }
        }
    }
    /* --- callbacks register/unregister --- */
    else if (EQ("s3eDeviceRegister"))
        ret = (uint32_t)cb_register(CB_DEVICE, (int32_t)a[0], a[1], a[2]);
    else if (EQ("s3eDeviceUnRegister"))
        ret = (uint32_t)cb_unregister(CB_DEVICE, (int32_t)a[0], a[1]);
    else if (EQ("s3eSurfaceRegister"))
        ret = (uint32_t)cb_register(CB_SURFACE, (int32_t)a[0], a[1], a[2]);
    else if (EQ("s3eSurfaceUnRegister"))
        ret = (uint32_t)cb_unregister(CB_SURFACE, (int32_t)a[0], a[1]);
    else if (EQ("s3ePointerRegister"))
        ret = (uint32_t)cb_register(CB_POINTER, (int32_t)a[0], a[1], a[2]);
    else if (EQ("s3ePointerUnRegister"))
        ret = (uint32_t)cb_unregister(CB_POINTER, (int32_t)a[0], a[1]);
    else if (EQ("s3eKeyboardRegister"))
        ret = (uint32_t)cb_register(CB_KEYBOARD, (int32_t)a[0], a[1], a[2]);
    else if (EQ("s3eKeyboardUnRegister"))
        ret = (uint32_t)cb_unregister(CB_KEYBOARD, (int32_t)a[0], a[1]);
    else if (EQ("s3eGLRegister"))
        ret = (uint32_t)cb_register(CB_GL, (int32_t)a[0], a[1], a[2]);
    else if (EQ("s3eGLUnRegister"))
        ret = (uint32_t)cb_unregister(CB_GL, (int32_t)a[0], a[1]);
    else if (EQ("s3eVideoRegister"))
        ret = (uint32_t)cb_register(CB_VIDEO, (int32_t)a[0], a[1], a[2]);
    else if (EQ("s3eVideoUnRegister"))
        ret = (uint32_t)cb_unregister(CB_VIDEO, (int32_t)a[0], a[1]);
    /* --- memoria (malloc/free/realloc no topo da cadeia) --- */
    else if (EQ("s3eMemoryGetInt")) {
        /* leve4: heap_stats varria ~220 mil blocos por chamada.
         * Livre sai de usado/total; maior bloco e o conhecido das
         * free lists (validado), limitado ao livre reportado. */
        uint32_t largest = g_heap_largest_total > HEAP_HDR
                           ? g_heap_largest_total - HEAP_HDR : 0;
        if (g_heap_largest_blk < g_heap_lo ||
            guest_rd32(g_heap_largest_blk + 8) != HEAP_MAGIC ||
            !heap_block_free(g_heap_largest_blk))
            largest = 0;
        uint32_t reported_free =
            g_mem_reported > g_mem_used ? g_mem_reported - g_mem_used : 0;
        switch ((int32_t)a[0]) {
        case 0: ret = (uint32_t)g_cur_heap; break;
        case 1: ret = g_mem_reported; break;
        case 2: ret = reported_free; break;
        case 3: ret = g_mem_used; break;
        case 4: ret = largest < reported_free ? largest : reported_free;
            break;
        default:
            if (first)
                slog("s3e360: MemoryGetInt(%d) desconhecido", (int)a[0]);
            ret = 0;
            break;
        }
    } else if (EQ("s3eMemorySetInt")) {
        if ((int32_t)a[0] == 0 && (int32_t)a[1] >= 0 && (int32_t)a[1] <= 7) {
            g_cur_heap = (int32_t)a[1];
            ret = S3E_OK;
        } else {
            ret = S3E_ERR;
        }
    } else if (EQ("s3eMemorySetUserMemMgr")) {
        ret = S3E_OK; /* alocador do jogo p/ uso interno: ignorado */
    }
    /* --- config --- */
    else if (EQ("s3eConfigGetString")) {
        guest_read_str(a[0], s0, sizeof s0);
        guest_read_str(a[1], s1, sizeof s1);
        const char *v = config_get(s0, s1);
        if (!v || !guest_ok(a[2], 1)) {
            ret = S3E_ERR;
        } else {
            guest_write_str(a[2], v, 1024);
            ret = S3E_OK;
        }
    } else if (EQ("s3eConfigGetInt")) {
        guest_read_str(a[0], s0, sizeof s0);
        guest_read_str(a[1], s1, sizeof s1);
        const char *v = config_get(s0, s1);
        char *end = NULL;
        long n = v && *v ? strtol(v, &end, 0) : 0;
        if (!v || !*v || !end || *end || !guest_ok(a[2], 4)) {
            ret = S3E_ERR;
        } else {
            guest_wr32(a[2], (uint32_t)n);
            ret = S3E_OK;
        }
    }
    /* --- device / debug / timer --- */
    else if (EQ("s3eDeviceGetInt")) {
        switch ((int32_t)a[0]) {
        case 0: ret = 18; break; /* OS: Android */
        case 8: ret = 12; break; /* arquitetura: ARMv7-A */
        default: ret = (uint32_t)-1; break;
        }
    } else if (EQ("s3eDeviceGetString")) {
        const char *s;
        switch ((int32_t)a[0]) {
        case 0: s = "ANDROID"; break;
        case 1: s = "ANDROID_EMBED"; break;
        case 8: s = "ARMv7-A"; break;
        case 9: s = "4.40.0"; break;
        case 19: s = "8.8.1 [487551]"; break;
        case 31: case 36: case 37: s = "UTC"; break;
        case 38: s = "ART"; break;
        default: s = ""; break;
        }
        ret = guest_fixed_str(s);
    } else if (EQ("s3eDeviceSetInt")) {
        ret = S3E_OK;
    } else if (EQ("s3eDeviceExit")) {
        slog("s3e360: s3eDeviceExit(%d)", (int)a[0]);
        s3e360_exit_code = (int)a[0];
        g_quit_requested = 1;
        exit_longjmp(S3E360_EXIT_DEVICE_EXIT);
        ret = 0; /* so chega aqui sem run em andamento */
    } else if (EQ("s3eDeviceAbort")) {
        slog("s3e360: s3eDeviceAbort (jogo chama Exit em seguida)");
        ret = 0;
    } else if (EQ("s3eDeviceRequestQuit")) {
        g_quit_requested = 1;
        ret = 0;
    } else if (EQ("s3eDeviceCheckQuitRequest")) {
        ret = g_quit_requested ? 1u : 0u;
    } else if (EQ("s3eDeviceYield")) {
        device_yield((int32_t)a[0], 0);
    } else if (EQ("s3eDeviceYieldUntilEvent")) {
        device_yield((int32_t)a[0], 1);
    } else if (EQ("s3eDebugTraceLine")) {
        guest_read_str(a[0], s0, sizeof s0);
        slog("trace: %s", s0);
    } else if (EQ("s3eDebugOutputString")) {
        guest_read_str(a[0], s0, sizeof s0);
        slog("game: %s", s0);
    } else if (EQ("s3eDebugErrorShow")) {
        guest_read_str(a[1], s0, sizeof s0);
        slog("game error (%d): %s", (int)a[0], s0);
        ret = 0;
    } else if (EQ("s3eDebugAssertShow")) {
        guest_read_str(a[1], s0, sizeof s0);
        slog("game assert (%d): %s", (int)a[0], s0);
        ret = 0;
    } else if (EQ("s3eDebugIsDebuggerPresent") || EQ("s3eDebugGetInt") ||
               EQ("s3eDebugPrint")) {
        ret = 0;
    } else if (EQ("s3eTimerGetMs") || EQ("s3eTimerGetUST")) {
        is64 = 1;
        ret64 = guest_timer_ms();
    } else if (EQ("s3eTimerGetUTC")) {
        is64 = 1;
        ret64 = (uint64_t)utc_ms();
    } else if (EQ("s3eTimerGetLocaltimeOffset")) {
        is64 = 1;
        ret64 = (uint64_t)localtime_offset_ms();
    } else if (EQ("s3eTimerSetTimer")) {
        ret = (uint32_t)timer_set(a[0], a[1], a[2]);
    } else if (EQ("s3eTimerCancelTimer")) {
        ret = (uint32_t)timer_cancel(a[0], a[1]);
    } else if (EQ("s3eExtGetHash")) {
        ret = (uint32_t)ext_get_hash(a[0], a[1], (int32_t)a[2]);
    }
    /* --- arquivos --- */
    else if (EQ("s3eFileOpen")) {
        guest_read_str(a[0], s0, sizeof s0);
        guest_read_str(a[1], s1, sizeof s1);
        ret = file_open(s0, s1);
    } else if (EQ("s3eFileOpenFromMemory")) {
        int idx = a[0] ? file_alloc() : -1;
        if (idx >= 0) {
            g_files[idx].kind = F_MEM;
            g_files[idx].mem = a[0];
            g_files[idx].size = (int32_t)a[1];
            g_files[idx].pos = 0;
            ret = (uint32_t)(idx + 1);
        }
    } else if (EQ("s3eFileClose")) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_close_idx(idx) : S3E_ERR;
    } else if (EQ("s3eFileRead")) {
        int idx = file_index(a[3]);
        ret = idx >= 0 ? file_read_idx(idx, a[0], a[1], a[2]) : 0;
    } else if (EQ("s3eFileWrite")) {
        int idx = file_index(a[3]);
        ret = idx >= 0 ? file_write_idx(idx, a[0], a[1], a[2]) : 0;
    } else if (EQ("s3eFileGetChar")) {
        LP_INC(g_lp_getchar);
        int idx = file_index(a[0]);
        if (idx < 0) {
            ret = (uint32_t)-1;
        } else if (g_files[idx].kind == F_SINK) {
            ret = (uint32_t)-1;
        } else {
            /* Em bloco de 16 KB p/ stdio/user/mem: Moves_new.xml
             * (491 KB) era fgetc+import por caractere. */
            if (g_files[idx].gc_pos >= g_files[idx].gc_len)
                file_gc_refill(idx);
            ret = g_files[idx].gc_pos < g_files[idx].gc_len
                      ? g_files[idx].gc_buf[g_files[idx].gc_pos++]
                      : (uint32_t)-1;
        }
    } else if (EQ("s3eFileSeek")) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_seek_idx(idx, (int32_t)a[1],
                                                 (int32_t)a[2])
                       : S3E_ERR;
    } else if (EQ("s3eFileTell")) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_tell_idx(idx) : (uint32_t)-1;
    } else if (EQ("s3eFileGetSize")) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_size_idx(idx) : (uint32_t)-1;
    } else if (EQ("s3eFileEOF")) {
        int idx = file_index(a[0]);
        ret = idx >= 0 ? (uint32_t)file_eof_idx(idx) : 1u;
    } else if (EQ("s3eFileCheckExists")) {
        guest_read_str(a[0], s0, sizeof s0);
        ret = (uint32_t)file_check_exists(s0);
    } else if (EQ("s3eFileGetFileInt")) {
        guest_read_str(a[0], s0, sizeof s0);
        is64 = 1;
        ret64 = (uint64_t)file_get_file_int(s0, (int32_t)a[1]);
    } else if (EQ("s3eFileDelete")) {
        guest_read_str(a[0], s0, sizeof s0);
        char host_path[1024];
        ret = resolve_write(s0, host_path, sizeof host_path) == 0 &&
                      remove(host_path) == 0
                  ? S3E_OK
                  : S3E_ERR;
    } else if (EQ("s3eFileDeleteDirectory")) {
        guest_read_str(a[0], s0, sizeof s0);
        ret = (uint32_t)file_delete_directory(s0);
    } else if (EQ("s3eFileMakeDirectory")) {
        guest_read_str(a[0], s0, sizeof s0);
        ret = (uint32_t)file_make_directory(s0);
    } else if (EQ("s3eFileAddUserFileSys")) {
        ret = (uint32_t)file_add_userfs(a[0]);
    } else if (EQ("s3eFileGetError")) {
        ret = 0;
    }
    /* --- compressao --- */
    else if (EQ("s3eCompressionDecompInit")) {
        LP_INC(g_lp_decomp_init);
        if ((int32_t)a[0] != 0 || !a[1]) {
            slog("s3e360: compression algoritmo %d nao implementado",
                 (int)a[0]);
            ret = 0;
        } else {
            ret = 0;
            for (int i = 0; i < DECOMP_MAX; i++)
                if (!g_decomp[i].used) {
                    memset(&g_decomp[i], 0, sizeof g_decomp[i]);
                    g_decomp[i].used = 1;
                    g_decomp[i].cb = a[1];
                    g_decomp[i].user = a[2];
                    ret = (uint32_t)(i + 1);
                    break;
                }
        }
    } else if (EQ("s3eCompressionDecompRead")) {
        int idx = (int)a[0] - 1;
        uint32_t want = guest_rd32(a[2]);
        LP_INC(g_lp_decomp_read);
#ifdef S3E360_LOAD_PROFILE
        g_lp_decomp_hist[want <= 4 ? 0 : want <= 16 ? 1 : want <= 64 ? 2 :
                         want <= 256 ? 3 : want <= 1024 ? 4 :
                         want <= 8192 ? 5 : 6]++;
#endif
        if (idx < 0 || idx >= DECOMP_MAX || !g_decomp[idx].used ||
            !guest_ok(a[1], 1) || !guest_ok(a[2], 4) || !want ||
            !decomp_fill(idx)) {
            if (guest_ok(a[2], 4))
                guest_wr32(a[2], 0);
            ret = S3E_ERR;
        } else {
            uint32_t avail = g_decomp[idx].out_len - g_decomp[idx].out_pos;
            uint32_t n = want < avail ? want : avail;
            if (n && guest_ok(a[1], n))
                memcpy(guest_ptr(a[1]),
                       g_decomp[idx].out + g_decomp[idx].out_pos, n);
            else
                n = 0;
            g_decomp[idx].out_pos += n;
            guest_wr32(a[2], n);
            ret = n ? S3E_OK : S3E_ERR;
        }
    } else if (EQ("s3eCompressionDecompFinal")) {
        int idx = (int)a[0] - 1;
        if (idx < 0 || idx >= DECOMP_MAX || !g_decomp[idx].used) {
            ret = S3E_ERR;
        } else {
            free(g_decomp[idx].out);
            memset(&g_decomp[idx], 0, sizeof g_decomp[idx]);
            ret = S3E_OK;
        }
    }
    /* --- superficie / GL s3e / pointer / keyboard --- */
    else if (EQ("s3eSurfaceGetInt")) {
        ret = (uint32_t)surface_get_int((int32_t)a[0]);
    } else if (EQ("s3eSurfaceSetup")) {
        ret = S3E_OK;
    } else if (EQ("s3eSurfacePtr") || EQ("s3eSurfaceShow")) {
        ret = 0;
    } else if (EQ("s3eGLGetInt")) {
        ret = (uint32_t)gl_get_int((int32_t)a[0]);
    } else if (EQ("s3eGLGetNativeWindow")) {
        ret = 1;
    } else if (EQ("s3ePointerGetInt")) {
        ret = 0; /* sem multi-touch: jogo registra so single-pointer */
    } else if (EQ("s3ePointerSetInt") || EQ("s3ePointerUpdate") ||
               EQ("s3eKeyboardSetInt") || EQ("s3eKeyboardUpdate")) {
        ret = S3E_OK;
    } else if (EQ("s3ePointerGetX")) {
        ret = (uint32_t)g_ptr_x;
    } else if (EQ("s3ePointerGetY")) {
        ret = (uint32_t)g_ptr_y;
    }
    /* --- som / musica --- */
    else if (EQ("s3eSoundGetInt")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_sound_get_int((int32_t)a[0]);
#else
        ret = (uint32_t)sound_get_int((int32_t)a[0]);
#endif
    } else if (EQ("s3eSoundSetInt")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_sound_set_int((int32_t)a[0], (int32_t)a[1]);
#else
        ret = (uint32_t)sound_set_int((int32_t)a[0], (int32_t)a[1]);
#endif
    } else if (EQ("s3eSoundChannelSetInt")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_channel_set_int((int32_t)a[0], (int32_t)a[1],
                                                 (int32_t)a[2]);
#else
        ret = (uint32_t)sound_channel_set_int((int32_t)a[0], (int32_t)a[1],
                                              (int32_t)a[2]);
#endif
    } else if (EQ("s3eSoundChannelPlay")) {
#if SOUND360_ENABLE
        ret = a[2] <= 0x40000000u && guest_ok(a[1], a[2] * 2u)
                  ? (uint32_t)sound360_channel_play_le(
                        (int32_t)a[0], guest_ptr(a[1]), a[2],
                        (int32_t)a[3], a[4])
                  : S3E_ERR;
#else
        ret = (uint32_t)sound_channel_play((int32_t)a[0], a[1], a[2],
                                           (int32_t)a[3], a[4]);
#endif
    } else if (EQ("s3eSoundGetFreeChannel")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_get_free_channel();
#else
    } else if (EQ("s3eSoundGetFreeChannel")) {
        sound_update();
        ret = (uint32_t)-1;
        for (int i = 0; i < NUM_CHANNELS; i++)
            if (!g_channels[i].playing) {
                ret = (uint32_t)i;
                break;
            }
#endif
    } else if (EQ("s3eSoundGetError")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_get_error();
#else
    } else if (EQ("s3eSoundGetError")) {
        ret = (uint32_t)g_sound_error;
        g_sound_error = 0;
#endif
    } else if (EQ("s3eSoundStopAllChannels")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_stop_all_channels();
#else
    } else if (EQ("s3eSoundStopAllChannels")) {
        for (int i = 0; i < NUM_CHANNELS; i++)
            g_channels[i].playing = 0;
        ret = S3E_OK;
#endif
    } else if (EQ("s3eSoundPauseAllChannels")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_pause_all_channels();
#else
    } else if (EQ("s3eSoundPauseAllChannels")) {
        if (!g_sound_paused) {
            g_sound_paused = 1;
            g_sound_pause_start = now_ms();
        }
        ret = S3E_OK;
#endif
    } else if (EQ("s3eSoundResumeAllChannels")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_resume_all_channels();
#else
    } else if (EQ("s3eSoundResumeAllChannels")) {
        if (g_sound_paused) {
            uint64_t shift = now_ms() - g_sound_pause_start;
            for (int i = 0; i < NUM_CHANNELS; i++)
                if (g_channels[i].playing && g_channels[i].end_ms)
                    g_channels[i].end_ms += shift;
            g_sound_paused = 0;
        }
        ret = S3E_OK;
#endif
    } else if (EQ("s3eAudioPlay")) {
#if SOUND360_ENABLE
        guest_read_str(a[0], s0, sizeof s0);
        {
            char host_path[1024];
            ret = resolve_read(s0, host_path, sizeof host_path) == 0
                      ? (uint32_t)sound360_audio_play_file(host_path, a[1])
                      : S3E_ERR;
            if (ret)
                slog("s3e360: audio nao tocou %s", s0);
        }
#else
    } else if (EQ("s3eAudioPlay")) {
        guest_read_str(a[0], s0, sizeof s0);
        uint32_t handle = file_open(s0, "rb");
        if (!handle) {
            slog("s3e360: audio nao leu %s", s0);
            ret = S3E_ERR;
        } else {
            int32_t size = file_size_idx((int)handle - 1);
            file_close_idx((int)handle - 1);
            slog("s3e360: audio tocando (stub) %s (%d bytes, repeat %u)",
                 s0, (int)size, a[1]);
            ret = (uint32_t)music_start(size > 0 ? (uint32_t)size : 2880000u,
                                        (int32_t)a[1]);
        }
#endif
    } else if (EQ("s3eAudioPlayFromBuffer")) {
#if SOUND360_ENABLE
        ret = (!a[0] || !a[1] || !guest_ok(a[0], a[1]))
                  ? S3E_ERR
                  : (uint32_t)sound360_audio_play_buffer(guest_ptr(a[0]),
                                                         a[1], a[2]);
#else
    } else if (EQ("s3eAudioPlayFromBuffer")) {
        /* Buffer vazio falha p/ o jogo cair no s3eAudioPlay (Vita). */
        ret = (!a[0] || !a[1])
                  ? S3E_ERR
                  : (uint32_t)music_start(a[1], (int32_t)a[2]);
#endif
    } else if (EQ("s3eAudioStop")) {
#if SOUND360_ENABLE
        sound360_audio_stop();
        ret = 0;
#else
    } else if (EQ("s3eAudioStop")) {
        g_music.state = 0;
        ret = 0;
#endif
    } else if (EQ("s3eAudioPause")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_audio_pause();
#else
    } else if (EQ("s3eAudioPause")) {
        if (g_music.state == 1) {
            g_music.state = 2;
            g_music.pause_start = now_ms();
            ret = S3E_OK;
        } else {
            ret = S3E_ERR;
        }
#endif
    } else if (EQ("s3eAudioResume")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_audio_resume();
#else
    } else if (EQ("s3eAudioResume")) {
        if (g_music.state == 2) {
            if (g_music.end_ms)
                g_music.end_ms += now_ms() - g_music.pause_start;
            g_music.state = 1;
            ret = S3E_OK;
        } else {
            ret = S3E_ERR;
        }
#endif
    } else if (EQ("s3eAudioIsPlaying")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_audio_is_playing();
#else
    } else if (EQ("s3eAudioIsPlaying")) {
        sound_update();
        ret = g_music.state == 1 ? 1u : 0u;
#endif
    } else if (EQ("s3eAudioSetInt")) {
#if SOUND360_ENABLE
        ret = (uint32_t)sound360_audio_set_int((int32_t)a[0], (int32_t)a[1]);
#else
        if ((int32_t)a[0] == 0) {
            int32_t v = (int32_t)a[1];
            g_music.volume = v < 0 ? 0 : v > MAX_VOLUME ? MAX_VOLUME : v;
            ret = S3E_OK;
        } else {
            ret = (int32_t)a[0] == 4 ? S3E_OK : S3E_ERR;
        }
#endif
    /* --- video: cutscene flipbook pulavel (v1.0) --- */
    } else if (EQ("s3eVideoPlay")) {
        guest_read_str(a[0], s0, sizeof s0);
        ret = (uint32_t)video_play(s0);
    } else if (EQ("s3eVideoGetError")) {
        ret = 1;
    } else if (EQ("s3eVideoIsPlaying") || EQ("s3eVideoStop")) {
        ret = 0;
    }
    /* --- resto: stub logado uma vez, erro plausivel --- */
    else if (!strncmp(name, "s3eSocket", 9)) {
        if (EQ("s3eSocketGetString"))
            ret = guest_fixed_str("");
        else if (EQ("s3eSocketGetError") || EQ("s3eSocketGetInt"))
            ret = 0;
        else
            ret = (uint32_t)-1;
    } else if (!strncmp(name, "s3eInet", 7)) {
        if (EQ("s3eInetHtons"))
            ret = ((a[0] & 0xFFu) << 8) | ((a[0] >> 8) & 0xFFu);
        else if (EQ("s3eInetAton"))
            ret = (uint32_t)-1;
        else
            ret = S3E_ERR;
    } else if (!strncmp(name, "s3eAccelerometer", 16) ||
               EQ("s3eVibraVibrate")) {
        ret = 0; /* GetX/Y/Z: float 0.0 nos bits */
    } else {
        if (first)
            slog("s3e360: import %s sem implementacao, stub retorna 0", name);
        ret = 0;
    }

    if (is64) {
        c->r[0] = (uint32_t)ret64;
        c->r[1] = (uint32_t)(ret64 >> 32);
    } else {
        c->r[0] = ret;
    }
    return 1;
}

#undef EQ

/* ---------------- init / run_entry ---------------- */

static void reset_state(void)
{
    for (int i = 0; i < MAX_FILES; i++) {
        if (g_files[i].used && g_files[i].kind == F_STDIO && g_files[i].fp)
            fclose(g_files[i].fp);
        g_files[i].used = 0;
        g_files[i].fp = NULL;
    }
    g_userfs_n = 0;
    for (int i = 0; i < DECOMP_MAX; i++) {
        free(g_decomp[i].out);
        memset(&g_decomp[i], 0, sizeof g_decomp[i]);
    }
    config_free();
    for (int i = 0; i < g_seen_n; i++)
        free(g_seen[i].name);
    g_seen_n = 0;
    memset(g_dcache, 0, sizeof g_dcache); /* nomes do seen foram liberados */
    for (int i = 0; i < g_glproc_n; i++)
        free(g_glproc_names[i]);
    g_glproc_n = 0;
    memset(g_callbacks, 0, sizeof g_callbacks);
    memset(g_timers, 0, sizeof g_timers);
    memset(g_locks, 0, sizeof g_locks);
    memset(g_sems, 0, sizeof g_sems);
    memset(g_channels, 0, sizeof g_channels);
    for (int i = 0; i < NUM_CHANNELS; i++)
        g_channels[i].volume = MAX_VOLUME;
    memset(&g_music, 0, sizeof g_music);
    g_music.volume = MAX_VOLUME;
    g_sound_volume = MAX_VOLUME;
    g_default_rate = 22050;
    g_sound_paused = 0;
    g_sound_error = 0;
    g_ptr_x = S3E360_SCREEN_W / 2;
    g_ptr_y = S3E360_SCREEN_H / 2;
    g_prev_held = 0;
    g_key_back_held = 0;
    g_gesture_dir = DIR_NONE;
    g_gesture_step = 0;
    g_gesture_q_head = g_gesture_q_tail = 0;
    g_quit_requested = 0;
    g_call_depth = 0;
    g_cur_heap = 0;
    g_str_slot_next = 0;
    g_swap_deadline_us = 0;
    g_first_frame_ms = 0;
    g_vt_ms = 0;
    g_vt_since_swap = 0;
    g_vt_active = 0;
    s3e360_frames = 0;
    s3e360_import_calls = 0;
    s3e360_last_import = "";
    s3e360_exit_code = 0;
    memset(g_last8, 0, sizeof g_last8);
    g_last8_pos = 0;
}

static char *dup_dir(const char *s, const char *fallback)
{
    if (!s || !*s)
        s = fallback;
    size_t n = strlen(s);
    int need_slash = n && s[n - 1] != '/' && s[n - 1] != '\\';
    char *p = (char *)malloc(n + (need_slash ? 2 : 1));
    if (!p)
        return dup_str(fallback);
    memcpy(p, s, n);
    if (need_slash)
        p[n++] = '/';
    p[n] = 0;
    return p;
}


/* Dinheiro infinito (pedido do Hent 2026-12-26): a cada abertura,
 * repoe as moedas do save (Records.dat, XML do proprio jogo) para
 * 999999 antes do entry rodar. Gastar na loja baixa o saldo durante
 * a sessao, mas na proxima abertura volta cheio = nunca acaba.
 * Nao apaga progresso: so troca o numero do primeiro <Coins> (o do
 * GameStats; o de Statistics e contador historico e fica intacto).
 * Se o save nao existe, cria o Records.dat inicial no formato que o
 * jogo grava. Desligar: criar "sem-dinheiro-infinito.txt" na pasta
 * do jogo. So na copia dele, nada publico. */
static void coins_infinite_patch(void)
{
    char path[1024];
    snprintf(path, sizeof path, "%ssem-dinheiro-infinito.txt", g_data_dir);
    FILE *off = fopen(path, "rb");
    if (off) {
        fclose(off);
        slog("s3e360: dinheiro infinito desligado (sem-dinheiro-infinito.txt)");
        return;
    }
    snprintf(path, sizeof path, "%sRecords.dat", g_save_dir);
    FILE *f = fopen(path, "rb");
    if (!f) {
        f = fopen(path, "wb");
        if (!f) {
            slog("s3e360: dinheiro infinito: sem save e nao consegui criar %s", path);
            return;
        }
        fputs("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<Root Version=\"5\">\n"
              "  <User Name=\"\">\n"
              "    <Settings Intro=\"-1627242810\" VolMusic=\"1\" VolSound=\"1\" "
              "MuteMusic=\"false\" MuteSound=\"false\" CurrentLocal=\"7\" "
              "SteamLocal=\"-2064\" ShowRating=\"false\" IsUnlock=\"false\" "
              "showDialog=\"true\" />\n"
              "    <GameStats>\n"
              "      <Rating Value=\"0\" />\n"
              "      <Coins Value=\"999999\" />\n"
              "      <PointsRecord />\n"
              "      <TimeRecord />\n"
              "      <StarsRecord />\n"
              "      <QuestRecord />\n"
              "    </GameStats>\n"
              "    <ShopData />\n"
              "    <Statistics>\n"
              "      <Distance Value=\"0\" />\n"
              "      <Jumps Value=\"0\" />\n"
              "      <Slides Value=\"0\" />\n"
              "      <Bonuses Value=\"0\" />\n"
              "      <Coins Value=\"0\" />\n"
              "      <Tricks Value=\"0\" />\n"
              "      <Deaths Value=\"0\" />\n"
              "      <DeathsFromHunter Value=\"0\" />\n"
              "      <KilledHunter Value=\"0\" />\n"
              "      <GlassBroken Value=\"0\" />\n"
              "      <SpendMoney Value=\"0\" />\n"
              "      <DeathBoneBreak Value=\"0\" />\n"
              "    </Statistics>\n"
              "    <GadgetsData />\n"
              "    <ClothesData />\n"
              "  </User>\n"
              "</Root>\n", f);
        fclose(f);
        slog("s3e360: dinheiro infinito: save inicial criado com 999999 moedas");
        return;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 1048576) { fclose(f); return; }
    char *buf = malloc((size_t)n + 64);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf); fclose(f); return;
    }
    fclose(f);
    buf[n] = 0;
    char *coins = strstr(buf, "<Coins Value=\"");
    if (!coins) { free(buf); return; }
    char *val = coins + strlen("<Coins Value=\"");
    char *end = strchr(val, '"');
    if (!end) { free(buf); return; }
    long before = strtol(val, NULL, 10);
    if (before >= 999999) {
        slog("s3e360: dinheiro infinito: saldo ja esta %ld", before);
        free(buf);
        return;
    }
    FILE *w = fopen(path, "wb");
    if (!w) { free(buf); return; }
    fwrite(buf, 1, (size_t)(val - buf), w);
    fputs("999999", w);
    fputs(end, w);
    fclose(w);
    free(buf);
    slog("s3e360: dinheiro infinito: moedas %ld -> 999999", before);
}

static const char *const g_all_tricks[] = {
    "GADGET_FORCEBLASTER","TRICK_360WALLCLING","TRICK_AIRBOMB","TRICK_AIRSPIN","TRICK_BACKFLIP",
    "TRICK_BARJUMP","TRICK_BARJUMPSALTOLESS","TRICK_BARRELVAULT",
    "TRICK_BOOMBOOMSHHUH","TRICK_CHEATGAINER","TRICK_COOLSWING",
    "TRICK_DASHTOFRONTFLIP","TRICK_DASHVAULT","TRICK_DESCENTVAULT",
    "TRICK_DIVEDOWN","TRICK_DIVEROLL","TRICK_DOUBLEBACK",
    "TRICK_DOUBLEJUMPROLL","TRICK_DOUBLEKONG","TRICK_DOUBLESPINTOROLL",
    "TRICK_DOUBLESPINVAULT","TRICK_FLIPANDROLL","TRICK_FLYINGARROW",
    "TRICK_FOLDFLIP","TRICK_FRONTFLIPLEGSUP","TRICK_GATEVAULT",
    "TRICK_HANDSPRING","TRICK_HANDSPRINGTOROLL","TRICK_JUMPDOWNROLL",
    "TRICK_JUMPOBSTACLE","TRICK_JUMPSPINVAULT","TRICK_JUMPTUMBLE",
    "TRICK_JUMPWHEEL","TRICK_KINGKONGJUMP","TRICK_KINGKONGTOBEND",
    "TRICK_LONGCIRCLE","TRICK_LONGJUMPTOBARREL","TRICK_MONKEYTOBACKFLIP",
    "TRICK_MONKEYTOBOMB","TRICK_MONKEYVAULT","TRICK_OBSTACLEFRONTFLIP",
    "TRICK_RAILFLIP","TRICK_REVERSEVAULT","TRICK_ROCKETVAULT",
    "TRICK_ROLLTOSTRAIGHTLEGSFLIP","TRICK_SCREWDRIVER","TRICK_SIDEBOMB",
    "TRICK_SIDEFLIP","TRICK_SLOWSPIN","TRICK_SPIN360","TRICK_SPINBICYCLE",
    "TRICK_SPINNINGVAULT","TRICK_SPINVAULT","TRICK_SPLITONE",
    "TRICK_STRAIGHTLEGSFLIP","TRICK_SWALLOW","TRICK_THIEFVAULT",
    "TRICK_TRIPLEHIT","TRICK_TRIPLESWING","TRICK_TRIPLETRICKTOSWALLOW",
    "TRICK_UNDERBAR","TRICK_VERTVAULT","TRICK_WALLBACKROLL",
    "TRICK_WALLHOP360","TRICK_WEBSTER","TRICK_WEBSTERWITHSALTO"
};
#define N_ALL_TRICKS ((int)(sizeof g_all_tricks / sizeof g_all_tricks[0]))

/* Todas as manobras desbloqueadas sempre (pedido do Hent): repoe
 * os 65 truques do Moves_new.xml no ShopData do save a cada
 * abertura, mesmo padrao das moedas infinitas. Merge: item que ja
 * existe fica, progresso/recordes byte a byte intactos; so escreve
 * se faltava algum (idempotente). Desligar:
 * "sem-truques-desbloqueados.txt" na pasta do jogo. */
static void tricks_unlock_patch(void)
{
    char path[1024];
    snprintf(path, sizeof path, "%ssem-truques-desbloqueados.txt",
             g_data_dir);
    FILE *off = fopen(path, "rb");
    if (off) {
        fclose(off);
        slog("s3e360: truques desbloqueados desligado "
             "(sem-truques-desbloqueados.txt)");
        return;
    }
    snprintf(path, sizeof path, "%sRecords.dat", g_save_dir);
    FILE *f = fopen(path, "rb");
    if (!f)
        return; /* save inicial das moedas ja nasce e a proxima
                 * abertura repoe; sem save nao inventa nada */
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 1048576) { fclose(f); return; }
    char *buf = malloc((size_t)n + 1);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf); fclose(f); return;
    }
    fclose(f);
    buf[n] = 0;
    if (!strstr(buf, "</Root>")) { free(buf); return; }
    /* Quais faltam (ou estao com Count<1)? */
    char missing[80][48];
    int nmiss = 0, have = 0;
    for (int i = 0; i < N_ALL_TRICKS; i++) {
        char needle[80];
        snprintf(needle, sizeof needle, "<Item ID=\"%s\" Count=\"",
                 g_all_tricks[i]);
        char *hit = strstr(buf, needle);
        if (hit && strtol(hit + strlen(needle), NULL, 10) >= 1)
            have++;
        else if (!hit) {
            snprintf(missing[nmiss], sizeof missing[nmiss], "%s",
                     g_all_tricks[i]);
            nmiss++;
        } else
            have++; /* Count 0: raro; nao reescreve item existente */
    }
    if (!nmiss) {
        slog("s3e360: truques desbloqueados: %d/%d ja estavam",
             have, N_ALL_TRICKS);
        free(buf);
        return;
    }
    /* Monta o bloco de itens que faltam. */
    size_t cap = (size_t)n + (size_t)nmiss * 80 + 256;
    char *items = malloc(cap);
    if (!items) { free(buf); return; }
    size_t ilen = 0;
    for (int i = 0; i < nmiss; i++)
        ilen += (size_t)snprintf(items + ilen, cap - ilen,
            "      <Item ID=\"%s\" Count=\"1\" />\n", missing[i]);
    /* Ponto de insercao: dentro de <Group ID="TRICK"> existente,
     * senao cria grupo no ShopData, senao expande <ShopData />,
     * senao insere ShopData antes de <Statistics>. */
    char *anchor = strstr(buf, "<Group ID=\"TRICK\">");
    const char *pre = "", *post = "";
    size_t skip = 0;
    if (anchor) {
        anchor += strlen("<Group ID=\"TRICK\">");
        pre = "\n";
    } else if ((anchor = strstr(buf, "<ShopData>")) != NULL) {
        anchor += strlen("<ShopData>");
        pre = "\n    <Group ID=\"TRICK\">\n";
        post = "    </Group>\n  ";
    } else if ((anchor = strstr(buf, "<ShopData />")) != NULL) {
        skip = strlen("<ShopData />");
        pre = "<ShopData>\n    <Group ID=\"TRICK\">\n";
        post = "    </Group>\n  </ShopData>";
    } else if ((anchor = strstr(buf, "<Statistics>")) != NULL) {
        pre = "<ShopData>\n    <Group ID=\"TRICK\">\n";
        post = "    </Group>\n  </ShopData>\n  ";
    } else {
        free(items); free(buf); return;
    }
    /* Backup uma vez antes da primeira escrita. */
    char bak[1024];
    snprintf(bak, sizeof bak, "%sRecords.dat.bak", g_save_dir);
    FILE *bf = fopen(bak, "rb");
    if (bf) fclose(bf);
    else {
        bf = fopen(bak, "wb");
        if (bf) { fwrite(buf, 1, (size_t)n, bf); fclose(bf); }
    }
    FILE *w = fopen(path, "wb");
    if (!w) { free(items); free(buf); return; }
    fwrite(buf, 1, (size_t)(anchor - buf), w);
    fputs(pre, w);
    fwrite(items, 1, ilen, w);
    fputs(post, w);
    fputs(anchor + skip, w);
    fclose(w);
    slog("s3e360: truques desbloqueados: %d/%d ja estavam, %d repostos",
         have, N_ALL_TRICKS, nmiss);
    free(items);
    free(buf);
}

/* leve8: gadget ForceBlaster (X mata o cacador). Item no grupo
 * TRICK nao conta como dispositivo na loja (provado no host:
 * preco 400/Comprar); garante grupos GADGET/GADGETS no ShopData. */
static void gadget_unlock_patch(void)
{
    char path[1024];
    snprintf(path, sizeof path, "%sRecords.dat", g_save_dir);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 1048576) { fclose(f); return; }
    char *buf = malloc((size_t)n + 1);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf); fclose(f); return;
    }
    fclose(f);
    buf[n] = 0;
    if (strstr(buf, "<Group ID=\"GADGET")) { free(buf); return; }
    char *anchor = strstr(buf, "</ShopData>");
    if (!anchor) { free(buf); return; }
    FILE *w = fopen(path, "wb");
    if (!w) { free(buf); return; }
    fwrite(buf, 1, (size_t)(anchor - buf), w);
    fputs("    <Group ID=\"GADGET\">\n"
          "      <Item ID=\"GADGET_FORCEBLASTER\" Count=\"1\" />\n"
          "    </Group>\n"
          "    <Group ID=\"GADGETS\">\n"
          "      <Item ID=\"GADGET_FORCEBLASTER\" Count=\"1\" />\n"
          "    </Group>\n  ", w);
    fputs(anchor, w);
    fclose(w);
    slog("s3e360: gadget ForceBlaster desbloqueado no save");
    free(buf);
}

void s3e360_init(const S3E360Hooks *hooks, const char *config_text,
                 uint32_t config_len, uint32_t heap_start_guest,
                 uint32_t heap_end_guest)
{
    reset_state();
    gl360_init(slog);
    memset(&g_hooks, 0, sizeof g_hooks);
    if (hooks)
        g_hooks = *hooks;
    free(g_data_dir);
    free(g_save_dir);
    g_data_dir = dup_dir(g_hooks.data_dir, "./");
    g_save_dir = dup_dir(g_hooks.save_dir, "./save/");
    g_hooks.data_dir = g_data_dir;
    g_hooks.save_dir = g_save_dir;
    coins_infinite_patch();
    tricks_unlock_patch();
    gadget_unlock_patch();
    g_start_ms = now_ms_raw();

    /* Layout da faixa: [strings|eventos|pilhas de callback|heap]. */
    uint32_t start = (heap_start_guest + 15u) & ~15u;
    uint32_t end = heap_end_guest & ~15u;
    if (end > S3E360_THREAD_BASE)
        end = S3E360_THREAD_BASE;
    if (end <= start || end - start < 16384u || !guest_ok(start, 16)) {
        slog("s3e360: heap guest invalido 0x%08X..0x%08X (recomp_mem %s)",
             heap_start_guest, heap_end_guest,
             recomp_mem ? "ok" : "NULL");
        g_heap_start = g_heap_end = g_reserve_end = 0;
        g_heap_lo = g_heap_hi = 0;
        g_cb_stack_base = 0;
        g_cb_stack_size = 0;
        g_cb_max_depth = 0;
        g_mem_reported = 0;
    } else {
        uint32_t total = end - start;
        uint32_t reserve;
        int depth;
        if (total >= 8u * 1024u * 1024u) {
            reserve = 1024u * 1024u;
            depth = 16;
        } else if (total >= 2u * 1024u * 1024u) {
            reserve = 512u * 1024u;
            depth = 12;
        } else if (total >= 512u * 1024u) {
            reserve = 128u * 1024u;
            depth = 8;
        } else if (total >= 32768u) {
            reserve = total / 4;
            if (reserve < STR_AREA_SIZE + EVENT_AREA_SIZE + 16u * 1024u)
                reserve = STR_AREA_SIZE + EVENT_AREA_SIZE + 16u * 1024u;
            if (reserve > total / 2)
                reserve = total / 2;
            depth = 4;
        } else { /* heap pequeno de host-test: reserva minima viavel */
            reserve = 8192u;
            depth = 2;
        }
        g_heap_start = start;
        g_heap_end = end;
        g_reserve_end = start + reserve;
        g_heap_lo = g_reserve_end;
        g_heap_hi = end;
        g_cb_stack_base = start + STR_AREA_SIZE + EVENT_AREA_SIZE;
        g_cb_max_depth = depth;
        g_cb_stack_size =
            ((reserve - STR_AREA_SIZE - EVENT_AREA_SIZE) / (uint32_t)depth) &
            ~15u;
        memset(guest_ptr(start), 0, STR_AREA_SIZE + EVENT_AREA_SIZE);
        heap_init();
#if !defined(__XSDK__)
        if (getenv("VECTOR360_HEAP_TEST"))
            heap_selftest();
#endif
    }

    config_init(config_text, config_len);

    uint32_t usable = g_heap_hi > g_heap_lo ? g_heap_hi - g_heap_lo : 0;
    const char *mem_size = config_get("s3e", "MemSize");
    long cfg = mem_size ? strtol(mem_size, NULL, 0) : 0;
    uint32_t want = cfg > 0 ? (uint32_t)cfg : 60000000u;
    g_mem_reported = want < usable ? want : usable;
    if (g_mem_reported > 60000000u) /* leve4: heap real maior nao
        induz o jogo a cachear mais; excedente e reserva */
        g_mem_reported = 60000000u;

    make_dirs(g_save_dir);
    g_inited = 1;
    slog("s3e360: init heap guest 0x%08X..0x%08X (reserva %u, alocavel "
         "%u, MemSize reportado %u), pilhas de callback %dx%u, tela "
         "%dx%d, data=%s save=%s",
         g_heap_start, g_heap_end,
         g_reserve_end > g_heap_start ? g_reserve_end - g_heap_start : 0,
         usable, g_mem_reported, g_cb_max_depth, g_cb_stack_size,
         S3E360_SCREEN_W, S3E360_SCREEN_H, g_data_dir, g_save_dir);
}

int s3e360_run_entry(uint32_t entry_addr, uint32_t stack_top_guest,
                     uint32_t max_frames, uint32_t max_import_calls,
                     S3E360ExitReason *reason)
{
    S3E360ExitReason why = S3E360_EXIT_STOP;
    if (!g_inited) {
        slog("s3e360: run_entry sem init");
        if (reason)
            *reason = why;
        return 1;
    }
    GuestFn entry = recomp_lookup(entry_addr);
    if (!entry) {
        slog("s3e360: entry 0x%08X nao resolve (sem funcao traduzida)",
             entry_addr);
        s3e360_exit_code = 1;
        if (reason)
            *reason = why;
        return 1;
    }

    g_run_max_frames = max_frames;
    g_run_max_imports = max_import_calls;
    g_run_start_frames = s3e360_frames;
    g_run_start_imports = s3e360_import_calls;
    g_exit_reason = S3E360_EXIT_RETURNED;
    slog("s3e360: run_entry 0x%08X sp=0x%08X max_frames=%u "
         "max_imports=%u (0=sem limite)",
         entry_addr, stack_top_guest, max_frames, max_import_calls);

    Cpu c;
    memset(&c, 0, sizeof c);
    c.r[13] = stack_top_guest & ~15u;
    c.r[14] = 0;
    c.r[15] = entry_addr;

    g_running = 1;
    if (setjmp(g_exit_jmp) == 0) {
        entry(&c);
        why = c.stop ? S3E360_EXIT_STOP : S3E360_EXIT_RETURNED;
        if (why == S3E360_EXIT_RETURNED)
            slog("s3e360: entry retornou");
    } else {
        why = (S3E360ExitReason)g_exit_reason;
    }
    g_running = 0;
    g_run_max_frames = 0;
    g_run_max_imports = 0;
    g_call_depth = 0;

    log_summary("fim do run_entry");
    slog("s3e360: run_entry fim: motivo=%d exit=%d frames=%u imports=%u "
         "ultimo=%s",
         (int)why, s3e360_exit_code, s3e360_frames, s3e360_import_calls,
         s3e360_last_import);
    if (reason)
        *reason = why;
    return s3e360_exit_code;
}
