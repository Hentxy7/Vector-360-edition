/*
 * s3e360 -- runtime s3e (Marmalade) minimo para o Vector antigo 1.2.1
 * traduzido ARM->PowerPC (Nativ) no Xbox 360 / host-test.
 *
 * Semantica adaptada dos modulos MIT do VectorVita
 * (research/VectorVita/source/s3e_*.c, fs.c, imports.inc):
 *
 *   MIT License
 *   Copyright (c) 2026 PKpro4
 *
 *   Permission is hereby granted, free of charge, to any person obtaining
 *   a copy of this software and associated documentation files (the
 *   "Software"), to deal in the Software without restriction, including
 *   without limitation the rights to use, copy, modify, merge, publish,
 *   distribute, sublicense, and/or sell copies of the Software, and to
 *   permit persons to whom the Software is furnished to do so, subject to
 *   the following conditions: the above copyright notice and this
 *   permission notice shall be included in all copies or substantial
 *   portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 *   EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 *   MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 *   NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 *   BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 *   ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 *   CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 *
 * Nenhum codigo especifico de Vita foi copiado: a fronteira aqui e a
 * memoria guest little-endian do codigo traduzido (recomp_mem + addr =
 * host, ver build/recomp/rt.h). Args guest em r0-r3 e na pilha guest
 * (sp+0 = 5o arg), retorno em r0 (64-bit em r0:r1), float softfp = bits
 * no registrador. Handles devolvidos ao guest sao inteiros pequenos ou
 * enderecos guest, nunca ponteiros host.
 *
 * Enderecos sinteticos (fora da arena, nunca dereferenciar; so o
 * dispatch os reconhece):
 *   0x52000000 + idx*16   tabela s3eThread (idx 0..19, s3eExtGetHash)
 *   0x52100000 + idx*16   funcoes de eglGetProcAddress (idx dinamico)
 *
 * Tela: 1280x720 (720p sem esticar; pacotes 1024 que o jogo escolhe
 * nessa resolucao). GL via gl360; eglSwapBuffers apresenta, bombeia
 * input/timers e NAO soma pacing proprio ao yield do jogo.
 *
 * Input (leve3, pedido do Hent): cursor tipo mouse no analogico
 * esquerdo (input_axes -1000..1000, ly/ry p/ cima positivo), A
 * clica/arrasta no cursor, B = tecla back generica, D-pad = gestos
 * na fase (cima pulo, baixo deslize, lados truques), analogico
 * direito rola menus (arrasto) e desloca a visao na fase, Start
 * pausa, RT contador FPS, Back sai. Sem foco/maquina de telas. */
#ifndef S3E360_H
#define S3E360_H

#include <stdint.h>

#include "rt.h" /* Cpu, recomp_mem, recomp_lookup (build/recomp/rt.h) */

#define S3E360_SCREEN_W 1280
#define S3E360_SCREEN_H 720

/* Bases sinteticas despachaveis (ver cabecalho). */
#define S3E360_THREAD_BASE 0x52000000u
#define S3E360_GLPROC_BASE 0x52100000u
#define S3E360_SYNTHETIC_STRIDE 16u

/* Bits de input_held. */
enum {
    S3E360_IN_UP = 1,
    S3E360_IN_DOWN = 2,
    S3E360_IN_LEFT = 4,
    S3E360_IN_RIGHT = 8,
    S3E360_IN_A = 16,
    S3E360_IN_B = 32,
    S3E360_IN_START = 64,
    S3E360_IN_BACK = 128,
    S3E360_IN_RT = 256, /* gatilho direito: contador FPS */
    S3E360_IN_Y = 512, /* Y: reinicia a fase */
    S3E360_IN_X = 1024 /* X: gadget ForceBlaster (mata cacador) */
};

typedef void (*s3e360_log_fn)(const char *fmt, ...);

typedef struct {
    s3e360_log_fn log;              /* printf-like; NULL = silencio */
    uint64_t (*now_ms)(void);       /* monotonico; NULL = clock() */
    uint64_t (*now_us)(void);       /* monotonico us p/ perfil; NULL = now_ms*1000 */
    void (*sleep_ms)(uint32_t ms);  /* NULL = nao dorme */
    uint32_t (*input_held)(void);   /* bits S3E360_IN_*; NULL = 0 */
    void (*input_axes)(int *lx, int *ly, int *rx, int *ry);
    /* analogicos -1000..1000 (cima positivo); NULL = centrados */
    /* Chamado a cada eglSwapBuffers com o total de frames e o ultimo
     * import; retornar != 0 pede saida limpa (S3E360_EXIT_STOP). */
    int (*frame_present)(uint32_t frames, const char *last_import);
    /* Prefixos host terminados em '/' (ex.: "game:/" e "game:/save/"
     * no console; caminho local no host-test). Leituras: save_dir
     * primeiro, depois data_dir; escritas so em save_dir. rom:// le de
     * data_dir, ram:// de save_dir; ".." e rom:// / raw:// para escrita
     * sao recusados. */
    const char *data_dir;
    const char *save_dir;
} S3E360Hooks;

/* Prepara heap guest em [heap_start_guest, heap_end_guest) (uma faixa
 * reservada no inicio guarda strings fixas, buffers de evento e o pool
 * de pilhas de callback; o resto e o heap do s3eMallocBase), parseia o
 * ICF embutido (config_text pode ser NULL) e zera as estatisticas.
 * recomp_mem ja precisa apontar para a arena guest. Pode ser chamado
 * de novo para reiniciar (fecha arquivos e libera estado host). */
void s3e360_init(const S3E360Hooks *hooks, const char *config_text,
                 uint32_t config_len, uint32_t heap_start_guest,
                 uint32_t heap_end_guest);

/* Trata uma chamada de import (ou endereco sintetico) sobre o Cpu.
 * import_name pode ter sufixo "__slotN" (normalizado aqui) e pode ser
 * NULL para enderecos sinteticos. Retorna 1 se tratou (inclui stub
 * logado), 0 se o endereco nao e import nem funcao sintetica conhecida
 * (nesse caso nao mexe no Cpu). */
int s3e360_dispatch(Cpu *c, uint32_t addr, const char *import_name);

/* Chama uma funcao guest (callback do jogo, user file sys, timer) via
 * recomp_lookup, com Cpu novo do pool de profundidade (r0-r3 dados,
 * sp numa pilha de callback da arena, lr=0). Retorna o r0 do guest,
 * ou 0 se o endereco nao resolve / profundidade estourou. Enderecos
 * sinteticos tambem sao despachados. */
uint32_t s3e360_call_guest(uint32_t addr, uint32_t r0, uint32_t r1,
                           uint32_t r2, uint32_t r3);

typedef enum {
    S3E360_EXIT_RETURNED,    /* entry retornou */
    S3E360_EXIT_DEVICE_EXIT, /* s3eDeviceExit(codigo) */
    S3E360_EXIT_BACK,        /* Back (bit 128) em yield/swap */
    S3E360_EXIT_BUDGET,      /* max_frames / max_import_calls atingido */
    S3E360_EXIT_STOP         /* s3e360_request_stop / frame_present */
} S3E360ExitReason;

/* Roda o entry guest com guarda setjmp: s3eDeviceExit, Back, orcamento
 * e request_stop desmontam via longjmp. Orcamento 0 = sem limite;
 * max_frames conta eglSwapBuffers desta chamada e max_import_calls
 * conta imports despachados nesta chamada. Retorna o codigo de saida
 * (o de s3eDeviceExit; 0 se o entry apenas retornou, como no Vita) e,
 * se reason != NULL, o motivo. */
int s3e360_run_entry(uint32_t entry_addr, uint32_t stack_top_guest,
                     uint32_t max_frames, uint32_t max_import_calls,
                     S3E360ExitReason *reason);

/* Para o run_entry em andamento com S3E360_EXIT_STOP via longjmp (para
 * unimplemented/missed jump do integrador). Sem run em andamento, so
 * loga e ignora. */
void s3e360_request_stop(void);

/* 1 se corrida detectada (heuristica imports/frame) e menu pronto:
 * p/ o log do integrador decidir flush sem custar gameplay. */
int s3e360_nav_state(void);
int s3e360_menu_ready(void);

/* Debug/host: enfileira um toque sintetico em (x,y) da tela 1280x720,
 * executado no proximo input_pump (press, release no pump seguinte).
 * Usado pela simulacao no host p/ explorar telas; nao usado no console. */
void s3e360_debug_tap(int x, int y);

/* Debug/host: posiciona o cursor (simulacao cursor+A). */
void s3e360_debug_cursor(int x, int y);

/* Estatisticas legiveis (zeradas em s3e360_init). */
extern uint32_t s3e360_frames;
extern uint32_t s3e360_import_calls;
extern const char *s3e360_last_import; /* nome normalizado, estavel */
extern int s3e360_exit_code;

#endif /* S3E360_H */
