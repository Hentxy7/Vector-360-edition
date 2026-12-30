/*
 * sound360 -- som do Vector360: mixer software s3eSound (efeitos PCM
 * mono 16-bit, 16 canais) + s3eAudio (musica MP3) p/ a saida do xsdk.
 *
 * Semantica dos imports adaptada do VectorVita aberto
 * (research/VectorVita/source/s3e_sound.c, MIT, Copyright (c) 2026
 * PKpro4; texto completo da licenca no cabecalho de s3e360.h):
 *   s3eSoundSetInt:        0=volume 0..256, 2=rate padrao dos canais
 *                          (o jogo poe 22050; log teste6: 0x5622).
 *   s3eSoundChannelSetInt: 0=pitch (rate=padrao*v/65536), 1=rate,
 *                          2=user, 3=volume 0..256 (unico usado).
 *   s3eSoundChannelPlay(ch, int16 *samples, num, repeat, loopFrom):
 *                          mono 16-bit; repeat=n. de tocadas, 0=p/ sempre;
 *                          loopFrom=amostra onde a repeticao recomeca.
 *   s3eAudioPlay(file, repeat) / PlayFromBuffer(buf, len, repeat):
 *                          repeat 0=p/ sempre. Buffer vazio FALHA de
 *                          proposito: o jogo cai p/ s3eAudioPlay(file).
 *   s3eAudioSetInt:        0=volume 0..256, 4=selecao de canal (aceito
 *                          e ignorado, como no Vita).
 * Nao ha prop de pan no s3e conhecido nem no jogo: o mixer tem pan
 * interno (sound360_channel_set_pan, -256..256, 0=centro) sem import
 * ligado -- nao inventar prop.
 *
 * Saida: xsdk/audio.h (a mesma do Xpotify, provada no console):
 * frame = 256 amostras x 6 canais float planar a 48 kHz; so FL/FR
 * sao preenchidos. Uma thread feeder (pthread, como o AudioEngine do
 * Xpotify) espera xsdk_audio_next_frame(100), mixa 256 frames e
 * enfileira. Sem xsdk (host), backend nulo: nada toca, quem chama
 * sound360_pump_null()/sound360_mix() avanca o mixer e as estatisticas
 * contam amostras -- e assim que a simulacao valida decode+mix.
 *
 * Flags (precisam ser as MESMAS em sound360.c e em quem despacha):
 *   SOUND360_ENABLE=0 (padrao): modulo compila e o mixer funciona via
 *     pump/mix, mas NENHUMA thread/saida xsdk e aberta. Quem despacha
 *     os imports so deve chamar este modulo com ENABLE=1; com 0, manter
 *     os stubs atuais do s3e360.c (senao canal/musica nunca avancam e
 *     GetFreeChannel/IsPlaying congelam). Ver SOUND360.md.
 *   SOUND360_XSDK=1: compila o feeder xsdk (exige xsdk/audio.h e
 *     xsdk/terminate.h no include path; so faz efeito com ENABLE=1).
 *   minimp3: se "minimp3.h" estiver no include path (copia CC0 do
 *     Xpotify, ver SOUND360.md), a musica MP3 decodifica com ele
 *     (MINIMP3_ONLY_MP3, implementacao so neste .c). Sem o header,
 *     s3eAudio* retorna erro e os efeitos PCM funcionam igual.
 *
 * Thread-safety: todas as funcoes publicas podem ser chamadas da
 * thread do jogo enquanto o feeder mixa (mutex interno; copia do PCM
 * guest e leitura do arquivo MP3 acontecem fora do lock). Excecao:
 * sound360_terminate_hook() -- so chama xsdk_audio_close(), sem lock,
 * p/ poder rodar na rotina de terminate do Guide (titulo congelado),
 * como o Xpotify faz.
 *
 * Retornos no padrao s3e: 0=S3E_RESULT_SUCCESS, 1=S3E_RESULT_ERROR,
 * salvo onde indicado (get_int/get_free_channel/is_playing).
 */
#ifndef SOUND360_H
#define SOUND360_H

#include <stddef.h>
#include <stdint.h>

#ifndef SOUND360_ENABLE
#define SOUND360_ENABLE 0
#endif
#ifndef SOUND360_XSDK
#define SOUND360_XSDK 0
#endif

#define SOUND360_RATE 48000 /* xsdk_audio: XSDK_AUDIO_RATE_HZ */
#define SOUND360_FRAME_SAMPLES 256 /* XSDK_AUDIO_FRAME_SAMPLES */
#define SOUND360_CHANNELS 16
#define SOUND360_MAX_VOLUME 256

typedef void (*sound360_log_fn)(const char *fmt, ...);

/* 1 se compilado com SOUND360_ENABLE=1 (saida ligada), senao 0. */
int sound360_enabled(void);
/* 1 se o decoder MP3 (minimp3.h) entrou nesta compilacao. */
int sound360_have_mp3(void);

/* Prepara estado zerado e, com ENABLE+XSDK, abre xsdk_audio_open(8) e
 * sobe a thread feeder. log pode ser NULL. Retorna 0 ok, 1 se a saida
 * xsdk nao abriu (mixer continua utilizavel via pump; log diz o erro).
 * Pode ser chamado de novo apos sound360_shutdown(). */
int sound360_init(sound360_log_fn log);
/* Para feeder (xsdk_audio_close acorda o next_frame), join, libera
 * musica/canais. Nao chamar da rotina de terminate (usa lock/join). */
void sound360_shutdown(void);
/* P/ xsdk_on_terminate(): so desregistra o cliente de audio do xsdk
 * (atomico no xsdk, sem lock/malloc/stdio). No-op sem XSDK. O xsdk so
 * guarda UMA rotina de terminate (a ultima substitui): quem integrar
 * registra uma rotina propria que chame isto, ou registra isto direto
 * se nao houver outra. */
void sound360_terminate_hook(void);

/* --- s3eSound (efeitos) --- */
int32_t sound360_sound_get_int(int32_t prop);
int sound360_sound_set_int(int32_t prop, int32_t value);
int sound360_channel_set_int(int32_t ch, int32_t prop, int32_t value);
/* samples_le: PCM mono 16-bit LITTLE-ENDIAN (memoria guest), num
 * amostras. O modulo COPIA e converte p/ host (o guest pode liberar/
 * reusar o buffer ao voltar; no Vita apontava direto p/ a RAM guest).
 * Teto de sanidade: 8M amostras (16 MiB) por efeito.
 * Cache de repeticao: tocar de novo o MESMO buffer (mesmo ponteiro
 * guest + num + formato) reusa a copia host ja convertida, sem
 * malloc/copia/byte-swap no caminho quente -- e a travadinha de
 * repetir o mesmo efeito que isso elimina. A reuso e validado por
 * hash de ate 64 amostras-sonda espalhadas pelo buffer (primeiras,
 * meio, ultimas; buffer <= 64 amostras e conferido inteiro): se o
 * guest reusou o endereco p/ outro som, as sondas denunciam e vira
 * copia nova. Risco residual assumido: conteudo diferente com as 64
 * sondas iguais tocaria o som velho (probabilidade desprezivel p/
 * PCM real; rate/volume/pan sao do canal, nao entram na chave).
 * Limites: 64 entradas / 16 MiB no total, LRU; efeito > 4 MiB nao
 * entra no cache (copia propria, como antes). A copia cacheada e
 * compartilhada entre canais (mixer so le; refcount protege quem
 * esta tocando quando a entrada e despejada). Hits/misses em
 * Sound360Stats + uma linha de resumo no shutdown. */
int sound360_channel_play_le(int32_t ch, const uint8_t *samples_le,
                             uint32_t num, int32_t repeat,
                             uint32_t loop_from);
/* Idem com amostras ja em host int16 (host-test/uso interno). Copia. */
int sound360_channel_play(int32_t ch, const int16_t *samples,
                          uint32_t num, int32_t repeat, uint32_t loop_from);
int32_t sound360_get_free_channel(void); /* -1 se todos ocupados */
int32_t sound360_get_error(void);        /* le e limpa, como no Vita */
int sound360_stop_all_channels(void);
int sound360_pause_all_channels(void);
int sound360_resume_all_channels(void);
/* Pan interno, sem import s3e: -256=esquerda, 0=centro, 256=direita. */
int sound360_channel_set_pan(int32_t ch, int32_t pan);

/* --- s3eAudio (musica MP3) --- */
/* host_path ja resolvido por quem despacha (resolve_read do s3e360.c:
 * save antes de data, rom:// etc.). Le o arquivo inteiro p/ RAM
 * (musicas do jogo: ~1,8 MB, 44,1 kHz mono 128 kbps) e decodifica em
 * streaming no feeder. Teto: 32 MiB. */
int sound360_audio_play_file(const char *host_path, uint32_t repeat);
/* Pre-leitura opcional da proxima musica: le o arquivo inteiro p/ RAM
 * e decodifica o 1o frame num decoder temporario (valida formato,
 * NAO toca nem mexe na musica atual). Se depois vier
 * sound360_audio_play_file() com o MESMO host_path (comparacao de
 * string exata), ele usa esses bytes e pula a leitura do disco; com
 * caminho diferente, le do disco como sempre e a pre-leitura fica
 * guardada. Um slot so: chamar de novo substitui (mesmo caminho =
 * no-op). Retorna 0 ok, 1 se nao abriu/nao decodificou/sem minimp3
 * (nesse caso nada fica guardado e o play segue o caminho normal).
 * So ajuda se quem chama fizer isso ANTES da hora de tocar (ex.:
 * tela de loading); o arquivo e assumido estatico entre a
 * pre-leitura e o play. Liberado no shutdown/init. */
int sound360_music_preread(const char *host_path);
/* buf/len em bytes host (guest ja copiado/validado por quem despacha).
 * len==0 ou buf==NULL retorna erro de proposito (fallback do jogo). */
int sound360_audio_play_buffer(const uint8_t *buf, uint32_t len,
                               uint32_t repeat);
void sound360_audio_stop(void);
int sound360_audio_pause(void);
int sound360_audio_resume(void);
int32_t sound360_audio_is_playing(void);
int sound360_audio_set_int(int32_t prop, int32_t value);

/* --- mixer / backend nulo --- */
/* Mixa `frames` frames stereo interleaved int16 em `out` (silencio se
 * nada tocando), avancando canais e musica. E o coracao usado pelo
 * feeder xsdk (256 por vez) e pelo host-test. frames<=4096 por chamada
 * (acumuladores internos); retorna frames mixados. */
uint32_t sound360_mix(int16_t *out, uint32_t frames);
/* Backend nulo: mixa e descarta `frames` frames em blocos de 256,
 * contando nas estatisticas. P/ simulacao no host sem travar. */
uint32_t sound360_pump_null(uint32_t frames);

typedef struct {
    uint64_t frames_mixed;      /* frames stereo mixados (total) */
    uint64_t nonzero_frames;    /* frames com L ou R != 0 */
    uint64_t clipped_frames;    /* frames que saturaram int16 */
    int32_t peak_abs;           /* maior |amostra| pos-mix (<=32768) */
    uint64_t music_source_frames; /* frames MP3 decodificados (fonte) */
    uint32_t music_restarts;    /* repeticoes da musica */
    uint32_t sfx_plays;         /* ChannelPlay aceitos */
    uint32_t feeder_frames;     /* frames enfileirados no xsdk */
    uint32_t feeder_timeouts;   /* next_frame estourou 100 ms */
    uint32_t sfx_cache_hits;    /* ChannelPlay reusando copia cacheada */
    uint32_t sfx_cache_misses;  /* ChannelPlay que copiou/converteu */
} Sound360Stats;
void sound360_stats(Sound360Stats *out);

#endif /* SOUND360_H */
