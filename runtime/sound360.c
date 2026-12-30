/*
 * sound360 -- ver sound360.h. Mixer adaptado do s3e_sound.c do
 * VectorVita (MIT, Copyright (c) 2026 PKpro4), com as diferencas:
 * saida 48 kHz (xsdk) em vez de 44,1 kHz, PCM guest copiado e
 * convertido de little-endian, MP3 via minimp3 (CC0) em vez de
 * mpg123, pan interno e backend nulo p/ host.
 */
#include "sound360.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if SOUND360_XSDK
#include "xsdk/audio.h"
#include "xsdk/terminate.h"
#endif

/* minimp3 (CC0) se o header estiver no include path; ver SOUND360.md
 * p/ a copia a partir do Xpotify. Implementacao so aqui. */
#if defined(__has_include)
#if __has_include("minimp3.h")
#define SOUND360_HAVE_MINIMP3 1
#endif
#endif
#ifndef SOUND360_HAVE_MINIMP3
#define SOUND360_HAVE_MINIMP3 0
#endif
#if SOUND360_HAVE_MINIMP3
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_STDIO
#include "minimp3.h"
#endif

#define MAX_RATE 0x40000
#define MAX_SFX_SAMPLES (8u * 1024u * 1024u)
#define MAX_MUSIC_BYTES (32u * 1024u * 1024u)
#define MIX_MAX_FRAMES 4096u
/* Buffer de PCM da musica: 2 frames MP3 (1152 amostras/canal cada). */
#define MUSIC_PCM_FRAMES 2304u
/* Cache de PCM de efeitos (ver sound360.h): repetir o mesmo buffer
 * guest nao pode custar malloc+copia+byte-swap de novo. */
#define SFX_CACHE_MAX_ENTRIES 64u
#define SFX_CACHE_MAX_BYTES (16u * 1024u * 1024u)
#define SFX_CACHE_MAX_ENTRY_BYTES (4u * 1024u * 1024u)
#define SFX_CACHE_PROBES 64u /* amostras-sonda do hash de validacao */

static sound360_log_fn g_log;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_inited;
static Sound360Stats g_stats;

static void slog(const char *fmt, ...)
{
    if (!g_log)
        return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_log("%s", buf);
}

int sound360_enabled(void) { return SOUND360_ENABLE ? 1 : 0; }
int sound360_have_mp3(void) { return SOUND360_HAVE_MINIMP3; }

/* ---------------- canais s3eSound ---------------- */

/* Entrada do cache de efeitos. refs = canais usando + 1 se ainda
 * esta no cache; despejar do cache nao mata quem esta tocando (o
 * mixer so le data, nunca escreve -- compartilhar e seguro). Toda
 * manipulacao de refs/lista e com g_lock segurado; o free final
 * acontece fora do lock (quem solta a ultima ref recebe a entrada). */
typedef struct SfxCacheEntry {
    struct SfxCacheEntry *next;
    const void *src; /* ponteiro guest (chave) */
    uint32_t num;    /* amostras (chave) */
    int fmt_le;      /* 1 = LE guest, 0 = host int16 (chave) */
    uint64_t hash;   /* sondas do conteudo (validacao) */
    int16_t *data;   /* copia host ja convertida, mono */
    uint32_t refs;
    int in_cache;
    uint64_t last_use; /* tick LRU */
} SfxCacheEntry;

static SfxCacheEntry *g_sfx_cache;
static uint32_t g_sfx_cache_entries;
static uint32_t g_sfx_cache_bytes; /* so entradas ainda no cache */
static uint64_t g_sfx_cache_tick;

typedef struct {
    int16_t *data;      /* copia host, mono */
    SfxCacheEntry *cache; /* != NULL: data e do cache (nao dar free) */
    uint32_t len;       /* amostras */
    uint32_t loop_from; /* amostra onde a repeticao recomeca */
    int32_t plays_left; /* 0 = p/ sempre */
    uint64_t pos;       /* 32.32 fixo, em amostras */
    int32_t rate;       /* 0 = rate padrao */
    int32_t volume;     /* 0..256 */
    int32_t pan;        /* -256..256, interno */
    int32_t user;
    int playing;
} Channel;

static Channel g_ch[SOUND360_CHANNELS];
static int32_t g_sound_volume = SOUND360_MAX_VOLUME;
static int32_t g_default_rate = 22050;
static int g_sound_paused;
static int32_t g_sound_error;

/* Solta uma ref (g_lock segurado). Retorna a entrada se era a ultima
 * ref -- o chamador da free fora do lock -- ou NULL. */
static SfxCacheEntry *sfx_cache_unref_locked(SfxCacheEntry *e)
{
    return e && --e->refs == 0 ? e : NULL;
}

static void sfx_cache_entry_free(SfxCacheEntry *e)
{
    if (e) {
        free(e->data);
        free(e);
    }
}

static SfxCacheEntry *sfx_cache_find_locked(const void *src, uint32_t num,
                                            int fmt_le, uint64_t hash)
{
    for (SfxCacheEntry *e = g_sfx_cache; e; e = e->next)
        if (e->src == src && e->num == num && e->fmt_le == fmt_le &&
            e->hash == hash)
            return e;
    return NULL;
}

/* Tira a entrada da lista do cache e solta a ref do cache. */
static SfxCacheEntry *sfx_cache_unlink_locked(SfxCacheEntry **pp)
{
    SfxCacheEntry *e = *pp;
    *pp = e->next;
    e->next = NULL;
    e->in_cache = 0;
    g_sfx_cache_entries--;
    g_sfx_cache_bytes -= e->num * (uint32_t)sizeof(int16_t);
    return sfx_cache_unref_locked(e);
}

/* Abre espaco p/ uma entrada nova de new_bytes: primeiro despeja
 * entradas velhas do mesmo buffer com outro conteudo (endereco
 * reusado pelo guest), depois as menos usadas (LRU) ate caber nos
 * limites. Entradas despejadas que ninguem esta tocando vao p/
 * dead[] (capacidade >= SFX_CACHE_MAX_ENTRIES) p/ free fora do lock.
 * Retorna quantas foram p/ dead[]. g_lock segurado. */
static uint32_t sfx_cache_evict_locked(const void *src, uint32_t num,
                                       int fmt_le, uint64_t hash,
                                       uint32_t new_bytes,
                                       SfxCacheEntry **dead)
{
    uint32_t ndead = 0;
    SfxCacheEntry **pp = &g_sfx_cache;
    while (*pp) {
        SfxCacheEntry *e = *pp;
        if (e->src == src && e->num == num && e->fmt_le == fmt_le &&
            e->hash != hash) {
            SfxCacheEntry *d = sfx_cache_unlink_locked(pp);
            if (d)
                dead[ndead++] = d;
        } else {
            pp = &e->next;
        }
    }
    while (g_sfx_cache_entries >= SFX_CACHE_MAX_ENTRIES ||
           g_sfx_cache_bytes + new_bytes > SFX_CACHE_MAX_BYTES) {
        SfxCacheEntry **lru = NULL;
        for (pp = &g_sfx_cache; *pp; pp = &(*pp)->next)
            if (!lru || (*pp)->last_use < (*lru)->last_use)
                lru = pp;
        if (!lru)
            break; /* cache vazio e mesmo assim nao cabe: nao ocorre
                      (entrada <= 4 MiB < teto), mas nao travar */
        SfxCacheEntry *d = sfx_cache_unlink_locked(lru);
        if (d)
            dead[ndead++] = d;
    }
    return ndead;
}

/* Esvazia o cache (init/shutdown). dead[] precisa caber
 * SFX_CACHE_MAX_ENTRIES. g_lock segurado. */
static uint32_t sfx_cache_clear_locked(SfxCacheEntry **dead)
{
    uint32_t ndead = 0;
    while (g_sfx_cache) {
        SfxCacheEntry *d = sfx_cache_unlink_locked(&g_sfx_cache);
        if (d)
            dead[ndead++] = d;
    }
    return ndead;
}

/* Hash de validacao: FNV-1a sobre ate SFX_CACHE_PROBES amostras
 * espalhadas pelo buffer inteiro (primeira, meio, ultima e o que
 * houver entre elas), sempre na forma canonica LE. Buffer com
 * <= PROBES amostras e conferido inteiro. Roda fora do lock, sobre
 * a memoria guest, na thread de quem chamou o play -- mesmo
 * pressuposto da copia de hoje (buffer estavel durante a chamada). */
static uint64_t sfx_probe_hash(const void *src, int fmt_le, uint32_t num)
{
    uint64_t h = 1469598103934665603ULL ^ num ^
                 (fmt_le ? 0x6c652d6c652d6c65ULL : 0x686f7374686f7374ULL);
    uint32_t probes = num < SFX_CACHE_PROBES ? num : SFX_CACHE_PROBES;
    for (uint32_t i = 0; i < probes; i++) {
        uint32_t idx = probes == 1
                           ? 0
                           : (uint32_t)(((uint64_t)i * (num - 1)) /
                                        (probes - 1));
        uint16_t v;
        if (fmt_le) {
            const uint8_t *s = (const uint8_t *)src;
            v = (uint16_t)(s[idx * 2] | ((uint16_t)s[idx * 2 + 1] << 8));
        } else {
            v = (uint16_t)((const int16_t *)src)[idx];
        }
        h ^= v & 0xffu;
        h *= 1099511628211ULL;
        h ^= v >> 8;
        h *= 1099511628211ULL;
    }
    return h;
}

/* Desliga o PCM atual do canal (g_lock segurado): copia propria vai
 * p/ *owned_out, entrada de cache solta a ref do canal e pode ir p/
 * *dead_out. Ambos p/ free fora do lock. */
static void channel_detach_locked(Channel *c, int16_t **owned_out,
                                  SfxCacheEntry **dead_out)
{
    *owned_out = NULL;
    *dead_out = NULL;
    if (c->cache)
        *dead_out = sfx_cache_unref_locked(c->cache);
    else
        *owned_out = c->data;
    c->data = NULL;
    c->cache = NULL;
    c->playing = 0;
}

static void channel_set_locked(Channel *c, int16_t *data,
                               SfxCacheEntry *cache, uint32_t num,
                               int32_t repeat, uint32_t loop_from)
{
    c->data = data;
    c->cache = cache;
    c->len = num;
    c->loop_from = loop_from;
    c->plays_left = repeat;
    c->pos = 0;
    c->playing = 1;
    g_stats.sfx_plays++;
}

/* ---------------- musica s3eAudio ---------------- */

static struct {
    uint8_t *data; /* arquivo MP3 inteiro */
    uint32_t len;
    uint32_t byte_pos;
    int32_t plays_left; /* 0 = p/ sempre */
    int state;          /* 0 parado, 1 tocando, 2 pausado */
    int32_t volume;     /* 0..256 */
    int eof;            /* decoder esgotou; falta drenar o PCM */
    int decoded_any;    /* ja produziu PCM nesta passada */
    int hz, channels;   /* formato da fonte (do 1o frame) */
    int16_t pcm[MUSIC_PCM_FRAMES * 2]; /* stereo interleaved */
    uint32_t pcm_frames;               /* frames validos em pcm */
    uint64_t pos;                      /* 32.32, em frames da fonte */
#if SOUND360_HAVE_MINIMP3
    mp3dec_t dec;
#endif
} g_music;

/* Pre-leitura de musica (sound360_music_preread): um slot. */
static struct {
    char *path;    /* host_path exato esperado no play */
    uint8_t *data; /* arquivo MP3 inteiro */
    uint32_t len;
} g_preread;

/* Decodifica mais um frame MP3 p/ o fim do buffer de PCM.
 * Chamado com g_lock segurado. Retorna 1 se entrou PCM novo. */
static int music_decode_more_locked(void)
{
#if SOUND360_HAVE_MINIMP3
    if (g_music.eof || !g_music.data)
        return 0;
    /* Compacta: descarta o ja consumido p/ caber outro frame. */
    uint32_t consumed = (uint32_t)(g_music.pos >> 32);
    if (consumed > 0) {
        if (consumed >= g_music.pcm_frames) {
            g_music.pcm_frames = 0;
        } else {
            memmove(g_music.pcm, g_music.pcm + consumed * 2,
                    (g_music.pcm_frames - consumed) * 2 * sizeof(int16_t));
            g_music.pcm_frames -= consumed;
        }
        g_music.pos -= (uint64_t)consumed << 32;
    }
    if (MUSIC_PCM_FRAMES - g_music.pcm_frames < 1152u)
        return 0; /* ainda tem PCM de sobra */
    for (;;) {
        if (g_music.byte_pos >= g_music.len) {
            g_music.eof = 1;
            return 0;
        }
        static int16_t raw[1152 * 2];
        mp3dec_frame_info_t info;
        memset(&info, 0, sizeof info);
        int samples = mp3dec_decode_frame(
            &g_music.dec, g_music.data + g_music.byte_pos,
            (int)(g_music.len - g_music.byte_pos), raw, &info);
        if (info.frame_bytes > 0)
            g_music.byte_pos += (uint32_t)info.frame_bytes;
        if (samples <= 0) {
            if (info.frame_bytes <= 0) {
                /* Sem frame achavel no resto: fim (ou arquivo quebrado;
                 * decoded_any distingue no chamador). */
                g_music.eof = 1;
                return 0;
            }
            continue; /* pulou ID3/lixo, tenta o proximo */
        }
        if (info.channels < 1 || info.channels > 2 || info.hz <= 0) {
            g_music.eof = 1;
            return 0;
        }
        g_music.hz = info.hz;
        g_music.channels = info.channels;
        int16_t *dst = g_music.pcm + g_music.pcm_frames * 2;
        for (int i = 0; i < samples; i++) {
            int16_t l = raw[i * info.channels];
            int16_t r = info.channels == 2 ? raw[i * 2 + 1] : l;
            dst[i * 2] = l;
            dst[i * 2 + 1] = r;
        }
        g_music.pcm_frames += (uint32_t)samples;
        g_music.decoded_any = 1;
        g_stats.music_source_frames += (uint64_t)samples;
        return 1;
    }
#else
    return 0;
#endif
}

static void music_restart_locked(void)
{
    g_music.byte_pos = 0;
    g_music.eof = 0;
    g_music.decoded_any = 0;
    g_music.pcm_frames = 0;
    g_music.pos = 0;
#if SOUND360_HAVE_MINIMP3
    mp3dec_init(&g_music.dec);
    memset(&g_music.dec, 0, sizeof g_music.dec);
    mp3dec_init(&g_music.dec);
#endif
    g_stats.music_restarts++;
}

static void music_stop_locked(void)
{
    free(g_music.data);
    g_music.data = NULL;
    g_music.len = 0;
    g_music.state = 0;
    g_music.pcm_frames = 0;
    g_music.pos = 0;
    g_music.eof = 0;
#if SOUND360_HAVE_MINIMP3
    mp3dec_init(&g_music.dec); /* zera o estado do decoder */
#endif
}

/* Assume a posse de `data` (malloc) mesmo em erro. */
static int music_start(uint8_t *data, uint32_t len, uint32_t repeat)
{
    if (!data || !len) {
        free(data);
        return 1;
    }
#if !SOUND360_HAVE_MINIMP3
    (void)repeat;
    free(data);
    slog("sound360: sem minimp3.h nesta compilacao; musica nao toca");
    return 1;
#else
    pthread_mutex_lock(&g_lock);
    music_stop_locked();
    g_music.data = data;
    g_music.len = len;
    g_music.plays_left = (int32_t)repeat;
    music_restart_locked();
    g_stats.music_restarts--; /* o start nao e repeticao */
    /* Decodifica ja o 1o frame: valida o arquivo e da hz/channels. */
    int ok = music_decode_more_locked();
    if (!ok || !g_music.decoded_any) {
        slog("sound360: MP3 nao decodificou (%u bytes)", (unsigned)len);
        music_stop_locked();
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    g_music.state = 1;
    slog("sound360: musica %u bytes, %d Hz, %d canal(is), repeat %u",
         (unsigned)len, g_music.hz, g_music.channels, (unsigned)repeat);
    pthread_mutex_unlock(&g_lock);
    return 0;
#endif
}

int sound360_audio_play_buffer(const uint8_t *buf, uint32_t len,
                               uint32_t repeat)
{
    if (!buf || !len || len > MAX_MUSIC_BYTES)
        return 1; /* vazio: jogo cai p/ s3eAudioPlay(file), como no Vita */
    uint8_t *copy = (uint8_t *)malloc(len);
    if (!copy)
        return 1;
    memcpy(copy, buf, len);
    return music_start(copy, len, repeat);
}

/* Le o arquivo inteiro p/ RAM (malloc; posse do chamador). NULL em
 * erro, com log. Fora do lock: I/O nao pode segurar o feeder. */
static uint8_t *music_read_file(const char *host_path, uint32_t *len_out)
{
    FILE *f = fopen(host_path, "rb");
    if (!f) {
        slog("sound360: nao abriu musica %s", host_path);
        return NULL;
    }
    uint8_t *buf = NULL;
    uint32_t len = 0, cap = 0;
    for (;;) {
        if (len == cap) {
            uint32_t ncap = cap ? cap * 2 : 256u * 1024u;
            if (ncap > MAX_MUSIC_BYTES + 1u)
                ncap = MAX_MUSIC_BYTES + 1u;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                fclose(f);
                return NULL;
            }
            buf = nb;
            cap = ncap;
        }
        size_t got = fread(buf + len, 1, cap - len, f);
        len += (uint32_t)got;
        if (got == 0)
            break;
        if (len > MAX_MUSIC_BYTES) {
            slog("sound360: musica %s grande demais (>32 MiB)", host_path);
            free(buf);
            fclose(f);
            return NULL;
        }
    }
    fclose(f);
    if (!len) {
        free(buf);
        slog("sound360: musica %s vazia", host_path);
        return NULL;
    }
    *len_out = len;
    return buf;
}

#if SOUND360_HAVE_MINIMP3
/* Decodifica o 1o frame num decoder temporario (pula ID3/lixo como
 * o music_decode_more_locked) so p/ validar e pegar hz/canais.
 * Nao toca em g_music. */
static int music_probe_first_frame(const uint8_t *data, uint32_t len,
                                   int *hz_out, int *channels_out)
{
    mp3dec_t dec;
    mp3dec_init(&dec);
    int16_t *raw = (int16_t *)malloc(1152 * 2 * sizeof(int16_t));
    if (!raw)
        return 0;
    uint32_t pos = 0;
    int ok = 0;
    while (pos < len) {
        mp3dec_frame_info_t info;
        memset(&info, 0, sizeof info);
        int samples = mp3dec_decode_frame(&dec, data + pos,
                                          (int)(len - pos), raw, &info);
        if (info.frame_bytes > 0)
            pos += (uint32_t)info.frame_bytes;
        if (samples > 0 && info.hz > 0 && info.channels >= 1 &&
            info.channels <= 2) {
            *hz_out = info.hz;
            *channels_out = info.channels;
            ok = 1;
            break;
        }
        if (info.frame_bytes <= 0)
            break;
    }
    free(raw);
    return ok;
}
#endif

int sound360_music_preread(const char *host_path)
{
    if (!host_path || !*host_path)
        return 1;
#if !SOUND360_HAVE_MINIMP3
    slog("sound360: sem minimp3.h nesta compilacao; pre-leitura nao");
    return 1;
#else
    pthread_mutex_lock(&g_lock);
    int same = g_preread.path && strcmp(g_preread.path, host_path) == 0;
    pthread_mutex_unlock(&g_lock);
    if (same)
        return 0; /* ja esta na RAM */
    uint32_t len = 0;
    uint8_t *buf = music_read_file(host_path, &len);
    if (!buf)
        return 1;
    int hz = 0, channels = 0;
    if (!music_probe_first_frame(buf, len, &hz, &channels)) {
        slog("sound360: pre-leitura %s: MP3 nao decodificou", host_path);
        free(buf);
        return 1;
    }
    size_t path_len = strlen(host_path) + 1;
    char *path_copy = (char *)malloc(path_len);
    if (!path_copy) {
        free(buf);
        return 1;
    }
    memcpy(path_copy, host_path, path_len);
    pthread_mutex_lock(&g_lock);
    char *old_path = g_preread.path;
    uint8_t *old_data = g_preread.data;
    g_preread.path = path_copy;
    g_preread.data = buf;
    g_preread.len = len;
    pthread_mutex_unlock(&g_lock);
    free(old_path);
    free(old_data);
    slog("sound360: pre-leitura %s (%u bytes, %d Hz, %d canal(is))",
         host_path, (unsigned)len, hz, channels);
    return 0;
#endif
}

int sound360_audio_play_file(const char *host_path, uint32_t repeat)
{
    if (!host_path || !*host_path)
        return 1;
    /* Pre-leitura do mesmo caminho: usa os bytes da RAM e pula o
     * disco. Consome o slot (o music_start assume a posse). */
    pthread_mutex_lock(&g_lock);
    if (g_preread.path && g_preread.data &&
        strcmp(g_preread.path, host_path) == 0) {
        uint8_t *buf = g_preread.data;
        uint32_t len = g_preread.len;
        char *path = g_preread.path;
        g_preread.path = NULL;
        g_preread.data = NULL;
        g_preread.len = 0;
        pthread_mutex_unlock(&g_lock);
        free(path);
        slog("sound360: tocando %s (pre-leitura)", host_path);
        return music_start(buf, len, repeat);
    }
    pthread_mutex_unlock(&g_lock);
    uint32_t len = 0;
    uint8_t *buf = music_read_file(host_path, &len);
    if (!buf)
        return 1;
    slog("sound360: tocando %s", host_path);
    return music_start(buf, len, repeat);
}

void sound360_audio_stop(void)
{
    pthread_mutex_lock(&g_lock);
    music_stop_locked();
    pthread_mutex_unlock(&g_lock);
}

int sound360_audio_pause(void)
{
    pthread_mutex_lock(&g_lock);
    int rc = g_music.state == 1 ? (g_music.state = 2, 0) : 1;
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int sound360_audio_resume(void)
{
    pthread_mutex_lock(&g_lock);
    /* O jogo chama Resume sem Pause antes (log teste6, na largada):
     * erro plausivel, como no Vita; nao inventar estado. */
    int rc = g_music.state == 2 ? (g_music.state = 1, 0) : 1;
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sound360_audio_is_playing(void)
{
    pthread_mutex_lock(&g_lock);
    int32_t rc = g_music.state == 1;
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int sound360_audio_set_int(int32_t prop, int32_t value)
{
    if (prop == 0) {
        pthread_mutex_lock(&g_lock);
        g_music.volume = value < 0 ? 0
                         : value > SOUND360_MAX_VOLUME
                             ? SOUND360_MAX_VOLUME
                             : value;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    return prop == 4 ? 0 : 1; /* 4 = selecao de canal, ignorado */
}

/* ---------------- imports s3eSound ---------------- */

int32_t sound360_sound_get_int(int32_t prop)
{
    pthread_mutex_lock(&g_lock);
    int32_t rc;
    switch (prop) {
    case 0: rc = g_sound_volume; break;
    case 1: rc = SOUND360_RATE; break; /* freq. de saida (assumido) */
    case 2: rc = g_default_rate; break;
    case 3: rc = SOUND360_CHANNELS; break;
    case 4: { /* canais em uso; bits >= 16 setados, como no Vita */
        rc = (int32_t)(~0u << SOUND360_CHANNELS);
        for (int i = 0; i < SOUND360_CHANNELS; i++)
            if (g_ch[i].playing)
                rc |= 1 << i;
        break;
    }
    case 5: rc = 1; break; /* som disponivel */
    default: rc = 0; break;
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int sound360_sound_set_int(int32_t prop, int32_t value)
{
    pthread_mutex_lock(&g_lock);
    int rc = 1;
    switch (prop) {
    case 0:
        g_sound_volume = value < 0 ? 0
                         : value > SOUND360_MAX_VOLUME
                             ? SOUND360_MAX_VOLUME
                             : value;
        rc = 0;
        break;
    case 2:
        if (value > 0 && value <= MAX_RATE) {
            g_default_rate = value;
            rc = 0;
        }
        break;
    }
    if (rc)
        g_sound_error = 1;
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int sound360_channel_set_int(int32_t ch, int32_t prop, int32_t value)
{
    pthread_mutex_lock(&g_lock);
    int rc = 1;
    if (ch >= 0 && ch < SOUND360_CHANNELS) {
        Channel *c = &g_ch[ch];
        switch (prop) {
        case 0: /* pitch */
            if (value > 0) {
                c->rate = (int32_t)((int64_t)g_default_rate * value / 65536);
                rc = 0;
            }
            break;
        case 1: /* rate */
            if (value > 0 && value <= MAX_RATE) {
                c->rate = value;
                rc = 0;
            }
            break;
        case 2:
            c->user = value;
            rc = 0;
            break;
        case 3: /* volume */
            if (value >= 0 && value <= SOUND360_MAX_VOLUME) {
                c->volume = value;
                rc = 0;
            }
            break;
        }
    }
    if (rc)
        g_sound_error = 1;
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int sound360_channel_set_pan(int32_t ch, int32_t pan)
{
    if (ch < 0 || ch >= SOUND360_CHANNELS || pan < -256 || pan > 256)
        return 1;
    pthread_mutex_lock(&g_lock);
    g_ch[ch].pan = pan;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* Liga uma copia propria (cache == NULL) ao canal. A copia ja vem
 * alocada/preenchida fora do lock; a posse passa p/ o canal. */
static int channel_play_attach(int32_t ch, int16_t *copy, uint32_t num,
                               int32_t repeat, uint32_t loop_from)
{
    int16_t *owned;
    SfxCacheEntry *dead;
    pthread_mutex_lock(&g_lock);
    channel_detach_locked(&g_ch[ch], &owned, &dead);
    channel_set_locked(&g_ch[ch], copy, NULL, num, repeat, loop_from);
    pthread_mutex_unlock(&g_lock);
    free(owned);
    sfx_cache_entry_free(dead);
    return 0;
}

static int channel_play_check(int32_t ch, uint32_t num, int32_t repeat,
                              uint32_t loop_from)
{
    if (ch < 0 || ch >= SOUND360_CHANNELS || !num ||
        num > MAX_SFX_SAMPLES || loop_from >= num || repeat < 0) {
        pthread_mutex_lock(&g_lock);
        g_sound_error = 1;
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    return 0;
}

/* Play com cache: hit = so sondas + troca de ponteiro no canal (sem
 * malloc/copia/conversao, e o lock fica segurado por microssegundos,
 * sem segurar o feeder). Miss = copia/converte fora do lock como
 * antes e guarda a copia no cache p/ a proxima repeticao. */
static int channel_play_common(int32_t ch, const void *src, int fmt_le,
                               uint32_t num, int32_t repeat,
                               uint32_t loop_from)
{
    if (channel_play_check(ch, num, repeat, loop_from))
        return 1;
    uint32_t bytes = num * (uint32_t)sizeof(int16_t);
    int cacheable = bytes <= SFX_CACHE_MAX_ENTRY_BYTES;
    uint64_t hash = cacheable ? sfx_probe_hash(src, fmt_le, num) : 0;

    if (cacheable) {
        pthread_mutex_lock(&g_lock);
        SfxCacheEntry *e = sfx_cache_find_locked(src, num, fmt_le, hash);
        if (e) {
            int16_t *owned;
            SfxCacheEntry *dead;
            e->last_use = ++g_sfx_cache_tick;
            e->refs++; /* ref do canal */
            g_stats.sfx_cache_hits++;
            channel_detach_locked(&g_ch[ch], &owned, &dead);
            channel_set_locked(&g_ch[ch], e->data, e, num, repeat,
                               loop_from);
            pthread_mutex_unlock(&g_lock);
            free(owned);
            sfx_cache_entry_free(dead);
            return 0;
        }
        g_stats.sfx_cache_misses++;
        pthread_mutex_unlock(&g_lock);
    }

    int16_t *copy = (int16_t *)malloc(bytes);
    if (!copy)
        return 1;
    if (fmt_le) {
        const uint8_t *s = (const uint8_t *)src;
        for (uint32_t i = 0; i < num; i++)
            copy[i] = (int16_t)((uint16_t)s[i * 2] |
                                ((uint16_t)s[i * 2 + 1] << 8));
    } else {
        memcpy(copy, src, bytes);
    }

    SfxCacheEntry *e =
        cacheable ? (SfxCacheEntry *)malloc(sizeof *e) : NULL;
    if (!e) /* grande demais p/ cache ou sem memoria p/ a entrada */
        return channel_play_attach(ch, copy, num, repeat, loop_from);
    memset(e, 0, sizeof *e);
    e->src = src;
    e->num = num;
    e->fmt_le = fmt_le;
    e->hash = hash;
    e->data = copy;
    e->refs = 2; /* cache + canal */
    e->in_cache = 1;

    SfxCacheEntry *dead[SFX_CACHE_MAX_ENTRIES + 1];
    uint32_t ndead = 0;
    int16_t *owned = NULL;
    pthread_mutex_lock(&g_lock);
    SfxCacheEntry *dup = sfx_cache_find_locked(src, num, fmt_le, hash);
    if (dup) {
        /* Outra thread inseriu o mesmo efeito enquanto copiavamos:
         * usa o dela e descarta a nossa copia. */
        SfxCacheEntry *dead1;
        dup->last_use = ++g_sfx_cache_tick;
        dup->refs++;
        channel_detach_locked(&g_ch[ch], &owned, &dead1);
        channel_set_locked(&g_ch[ch], dup->data, dup, num, repeat,
                           loop_from);
        pthread_mutex_unlock(&g_lock);
        free(copy);
        free(e);
        free(owned);
        sfx_cache_entry_free(dead1);
        return 0;
    }
    e->last_use = ++g_sfx_cache_tick;
    ndead = sfx_cache_evict_locked(src, num, fmt_le, hash, bytes, dead);
    e->next = g_sfx_cache;
    g_sfx_cache = e;
    g_sfx_cache_entries++;
    g_sfx_cache_bytes += bytes;
    channel_detach_locked(&g_ch[ch], &owned, &dead[ndead]);
    if (dead[ndead])
        ndead++;
    channel_set_locked(&g_ch[ch], copy, e, num, repeat, loop_from);
    pthread_mutex_unlock(&g_lock);
    free(owned);
    for (uint32_t i = 0; i < ndead; i++)
        sfx_cache_entry_free(dead[i]);
    return 0;
}

int sound360_channel_play(int32_t ch, const int16_t *samples,
                          uint32_t num, int32_t repeat, uint32_t loop_from)
{
    if (!samples)
        return 1;
    return channel_play_common(ch, samples, 0, num, repeat, loop_from);
}

int sound360_channel_play_le(int32_t ch, const uint8_t *samples_le,
                             uint32_t num, int32_t repeat,
                             uint32_t loop_from)
{
    if (!samples_le)
        return 1;
    return channel_play_common(ch, samples_le, 1, num, repeat, loop_from);
}

int32_t sound360_get_free_channel(void)
{
    pthread_mutex_lock(&g_lock);
    int32_t rc = -1;
    for (int i = 0; i < SOUND360_CHANNELS; i++)
        if (!g_ch[i].playing) {
            rc = i;
            break;
        }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int32_t sound360_get_error(void)
{
    pthread_mutex_lock(&g_lock);
    int32_t e = g_sound_error;
    g_sound_error = 0;
    pthread_mutex_unlock(&g_lock);
    return e;
}

int sound360_stop_all_channels(void)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SOUND360_CHANNELS; i++)
        g_ch[i].playing = 0;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int sound360_pause_all_channels(void)
{
    pthread_mutex_lock(&g_lock);
    g_sound_paused = 1;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int sound360_resume_all_channels(void)
{
    pthread_mutex_lock(&g_lock);
    g_sound_paused = 0;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* ---------------- mixer ---------------- */

/* Soma um canal nos acumuladores L/R. g_lock segurado. */
static void mix_channel_locked(Channel *c, int32_t *acc_l, int32_t *acc_r,
                               uint32_t frames)
{
    int32_t rate = c->rate > 0 ? c->rate : g_default_rate;
    uint64_t step = ((uint64_t)(uint32_t)rate << 32) / SOUND360_RATE;
    /* volume canal x global: 0..65536; pan reparte sem ganho no centro */
    int32_t vol = c->volume * g_sound_volume;
    int32_t gain_l = c->pan <= 0 ? 256 : 256 - c->pan;
    int32_t gain_r = c->pan >= 0 ? 256 : 256 + c->pan;
    int32_t vol_l = (vol * gain_l) >> 8;
    int32_t vol_r = (vol * gain_r) >> 8;
    for (uint32_t i = 0; i < frames; i++) {
        uint32_t idx = (uint32_t)(c->pos >> 32);
        if (idx >= c->len) {
            if (c->plays_left == 1) {
                c->playing = 0;
                return;
            }
            if (c->plays_left > 1)
                c->plays_left--;
            c->pos = (uint64_t)c->loop_from << 32;
            idx = c->loop_from;
        }
        int32_t a = c->data[idx];
        int32_t b = idx + 1 < c->len ? c->data[idx + 1] : a;
        int32_t frac = (int32_t)((c->pos >> 16) & 0xffffu);
        int32_t s = a + (int32_t)(((int64_t)(b - a) * frac) >> 16);
        acc_l[i] += (int32_t)(((int64_t)s * vol_l) >> 16);
        acc_r[i] += (int32_t)(((int64_t)s * vol_r) >> 16);
        c->pos += step;
    }
}

/* Soma a musica (resample fonte->48 kHz, linear). g_lock segurado. */
static void mix_music_locked(int32_t *acc_l, int32_t *acc_r,
                             uint32_t frames)
{
    if (g_music.state != 1 || !g_music.data || g_music.hz <= 0)
        return;
    uint64_t step = ((uint64_t)(uint32_t)g_music.hz << 32) / SOUND360_RATE;
    int32_t vol = g_music.volume; /* 0..256 */
    for (uint32_t i = 0; i < frames; i++) {
        /* Garante idx e idx+1, decodificando/repetindo se preciso. */
        for (;;) {
            uint32_t idx = (uint32_t)(g_music.pos >> 32);
            if (idx + 1 < g_music.pcm_frames)
                break;
            if (music_decode_more_locked())
                continue;
            /* Sem PCM novo: ou drenando o fim, ou acabou a passada. */
            if (idx < g_music.pcm_frames && g_music.eof)
                break; /* ultimo frame: interpola consigo mesmo */
            if (!g_music.decoded_any || g_music.plays_left == 1) {
                slog("sound360: musica terminou");
                music_stop_locked();
                return;
            }
            if (g_music.plays_left > 1)
                g_music.plays_left--;
            music_restart_locked();
            if (!music_decode_more_locked()) {
                music_stop_locked();
                return;
            }
        }
        uint32_t idx = (uint32_t)(g_music.pos >> 32);
        int32_t frac = (int32_t)((g_music.pos >> 16) & 0xffffu);
        for (int side = 0; side < 2; side++) {
            int32_t a = g_music.pcm[idx * 2 + side];
            int32_t b = idx + 1 < g_music.pcm_frames
                            ? g_music.pcm[(idx + 1) * 2 + side]
                            : a;
            int32_t s = a + (int32_t)(((int64_t)(b - a) * frac) >> 16);
            if (side == 0)
                acc_l[i] += (s * vol) >> 8;
            else
                acc_r[i] += (s * vol) >> 8;
        }
        g_music.pos += step;
    }
}

uint32_t sound360_mix(int16_t *out, uint32_t frames)
{
    if (!out || !frames)
        return 0;
    if (frames > MIX_MAX_FRAMES)
        frames = MIX_MAX_FRAMES;
    static int32_t acc_l[MIX_MAX_FRAMES], acc_r[MIX_MAX_FRAMES];
    /* static + lock: feeder e pump nunca mixam ao mesmo tempo. */
    pthread_mutex_lock(&g_lock);
    memset(acc_l, 0, frames * sizeof(int32_t));
    memset(acc_r, 0, frames * sizeof(int32_t));
    if (!g_sound_paused)
        for (int i = 0; i < SOUND360_CHANNELS; i++)
            if (g_ch[i].playing && g_ch[i].data)
                mix_channel_locked(&g_ch[i], acc_l, acc_r, frames);
    mix_music_locked(acc_l, acc_r, frames);
    for (uint32_t i = 0; i < frames; i++) {
        int32_t l = acc_l[i], r = acc_r[i];
        int clipped = l < -32768 || l > 32767 || r < -32768 || r > 32767;
        l = l < -32768 ? -32768 : l > 32767 ? 32767 : l;
        r = r < -32768 ? -32768 : r > 32767 ? 32767 : r;
        out[i * 2] = (int16_t)l;
        out[i * 2 + 1] = (int16_t)r;
        if (l || r)
            g_stats.nonzero_frames++;
        if (clipped)
            g_stats.clipped_frames++;
        int32_t peak = l < 0 ? -l : l;
        if ((r < 0 ? -r : r) > peak)
            peak = r < 0 ? -r : r;
        if (peak > g_stats.peak_abs)
            g_stats.peak_abs = peak;
    }
    g_stats.frames_mixed += frames;
    pthread_mutex_unlock(&g_lock);
    return frames;
}

uint32_t sound360_pump_null(uint32_t frames)
{
    static int16_t sink[SOUND360_FRAME_SAMPLES * 2];
    uint32_t done = 0;
    while (done < frames) {
        uint32_t n = frames - done;
        if (n > SOUND360_FRAME_SAMPLES)
            n = SOUND360_FRAME_SAMPLES;
        done += sound360_mix(sink, n);
    }
    return done;
}

void sound360_stats(Sound360Stats *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&g_lock);
    *out = g_stats;
    pthread_mutex_unlock(&g_lock);
}

/* ---------------- feeder xsdk / init ---------------- */

#if SOUND360_ENABLE && SOUND360_XSDK
static pthread_t g_feeder;
static volatile int g_feeder_running;
static int g_feeder_started;

static void *feeder_main(void *arg)
{
    (void)arg;
    static int16_t stereo[SOUND360_FRAME_SAMPLES * 2];
    while (g_feeder_running) {
        float *frame = NULL;
        NTSTATUS st = xsdk_audio_next_frame(100, &frame);
        if (!NT_SUCCESS(st) || !frame) {
            if (!g_feeder_running)
                break;
            pthread_mutex_lock(&g_lock);
            g_stats.feeder_timeouts++;
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        memset(frame, 0, XSDK_AUDIO_FRAME_FLOATS * sizeof(float));
        sound360_mix(stereo, SOUND360_FRAME_SAMPLES);
        for (int i = 0; i < SOUND360_FRAME_SAMPLES; i++) {
            frame[XSDK_AUDIO_FRONT_LEFT * SOUND360_FRAME_SAMPLES + i] =
                stereo[i * 2] / 32768.0f;
            frame[XSDK_AUDIO_FRONT_RIGHT * SOUND360_FRAME_SAMPLES + i] =
                stereo[i * 2 + 1] / 32768.0f;
        }
        xsdk_audio_queue_frame();
        pthread_mutex_lock(&g_lock);
        g_stats.feeder_frames++;
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}
#endif

int sound360_init(sound360_log_fn log)
{
    g_log = log;
    SfxCacheEntry *dead[SFX_CACHE_MAX_ENTRIES + SOUND360_CHANNELS];
    uint32_t ndead = 0;
    int16_t *owned[SOUND360_CHANNELS];
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < SOUND360_CHANNELS; i++) {
        SfxCacheEntry *d;
        channel_detach_locked(&g_ch[i], &owned[i], &d);
        if (d)
            dead[ndead++] = d;
        memset(&g_ch[i], 0, sizeof g_ch[i]);
        g_ch[i].volume = SOUND360_MAX_VOLUME;
    }
    ndead += sfx_cache_clear_locked(dead + ndead);
    char *pre_path = g_preread.path;
    uint8_t *pre_data = g_preread.data;
    g_preread.path = NULL;
    g_preread.data = NULL;
    g_preread.len = 0;
    music_stop_locked();
    memset(&g_stats, 0, sizeof g_stats);
    g_sound_volume = SOUND360_MAX_VOLUME;
    g_default_rate = 22050;
    g_sound_paused = 0;
    g_sound_error = 0;
    g_music.volume = SOUND360_MAX_VOLUME;
    g_inited = 1;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < SOUND360_CHANNELS; i++)
        free(owned[i]);
    for (uint32_t i = 0; i < ndead; i++)
        sfx_cache_entry_free(dead[i]);
    free(pre_path);
    free(pre_data);

#if SOUND360_ENABLE && SOUND360_XSDK
    /* 8 frames a frente = ~43 ms, igual ao Xpotify (padrao do xsdk). */
    NTSTATUS st = xsdk_audio_open(8);
    if (!NT_SUCCESS(st)) {
        slog("sound360: xsdk_audio_open falhou: 0x%08X", (unsigned)st);
        return 1;
    }
    g_feeder_running = 1;
    if (pthread_create(&g_feeder, NULL, feeder_main, NULL) != 0) {
        g_feeder_running = 0;
        xsdk_audio_close();
        slog("sound360: pthread_create do feeder falhou");
        return 1;
    }
    g_feeder_started = 1;
    slog("sound360: feeder xsdk no ar (48 kHz, frame 256, 8 a frente)");
#elif SOUND360_ENABLE
    slog("sound360: backend nulo (sem xsdk); pump/mix avancam o mixer");
#else
    slog("sound360: SOUND360_ENABLE=0; saida desligada, mixer via pump");
#endif
    if (!SOUND360_HAVE_MINIMP3)
        slog("sound360: minimp3.h ausente; efeitos ok, musica nao");
    return 0;
}

void sound360_shutdown(void)
{
    if (!g_inited)
        return;
#if SOUND360_ENABLE && SOUND360_XSDK
    if (g_feeder_started) {
        g_feeder_running = 0;
        xsdk_audio_close(); /* acorda quem espera no next_frame */
        pthread_join(g_feeder, NULL);
        g_feeder_started = 0;
    }
#endif
    SfxCacheEntry *dead[SFX_CACHE_MAX_ENTRIES + SOUND360_CHANNELS];
    uint32_t ndead = 0;
    int16_t *owned[SOUND360_CHANNELS];
    pthread_mutex_lock(&g_lock);
    uint32_t hits = g_stats.sfx_cache_hits;
    uint32_t misses = g_stats.sfx_cache_misses;
    uint32_t cache_entries = g_sfx_cache_entries;
    uint32_t cache_bytes = g_sfx_cache_bytes;
    for (int i = 0; i < SOUND360_CHANNELS; i++) {
        SfxCacheEntry *d;
        channel_detach_locked(&g_ch[i], &owned[i], &d);
        if (d)
            dead[ndead++] = d;
    }
    ndead += sfx_cache_clear_locked(dead + ndead);
    char *pre_path = g_preread.path;
    uint8_t *pre_data = g_preread.data;
    g_preread.path = NULL;
    g_preread.data = NULL;
    g_preread.len = 0;
    music_stop_locked();
    g_inited = 0;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < SOUND360_CHANNELS; i++)
        free(owned[i]);
    for (uint32_t i = 0; i < ndead; i++)
        sfx_cache_entry_free(dead[i]);
    free(pre_path);
    free(pre_data);
    if (hits || misses)
        slog("sound360: cache SFX hits %u misses %u (%u entradas, "
             "%u bytes ao desligar)",
             (unsigned)hits, (unsigned)misses,
             (unsigned)cache_entries, (unsigned)cache_bytes);
}

void sound360_terminate_hook(void)
{
#if SOUND360_ENABLE && SOUND360_XSDK
    /* Titulo congelado, thread do console: so isto, sem lock (o
     * xsdk_audio_close e troca atomica + evento + desregistro). */
    xsdk_audio_close();
#endif
}
