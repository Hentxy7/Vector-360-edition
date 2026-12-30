/*
 * gl360 -- camada GLES2 do Vector360.
 *
 * O Vector antigo (Cocos2d-x + IwGx sobre Marmalade) usa um conjunto
 * pequeno e conhecido de shaders: posicao transformada por uma matriz
 * MVP, cor por vertice ou uniform, uv e 1-2 texturas, nas variantes
 * inventariadas em gl360.frag. Em vez de compilar GLSL ES arbitrario,
 * esta camada mantem o estado GL completo (texturas, buffers, attribs,
 * uniforms, blend/depth/stencil/scissor/viewport, FBO) e desenha com
 * um par de shaders genericos pre-compilados (gl360.vert/.frag via
 * xsdk_add_shaders) na GPU Xenos; no host, o mesmo estado alimenta um
 * rasterizador software 1280x720 p/ conferir o desenho (dump PPM via
 * variavel de ambiente GL360_DUMP) antes de gastar rodada no console.
 *
 * Memoria guest little-endian via recomp_mem/RD32 (build/recomp/rt.h),
 * igual ao s3e360.c. Args sao os registradores guest a[0..9]
 * (r0-r3 + pilha), retorno e o valor de r0.
 */
#ifndef GL360_H
#define GL360_H

#include <stdint.h>

typedef void (*gl360_log_fn)(const char *fmt, ...);

/* Prepara/zera o estado. log pode ser NULL. Pode ser chamado de novo. */
void gl360_init(gl360_log_fn log);

/* No console: informa que xsdk_gpu_open + xsdk_present_open(720p) ja
 * foram feitos por quem chama (main.c) e o tamanho do frame. Sem isto
 * (host), desenha no framebuffer software. */
void gl360_xbox_ready(uint32_t width, uint32_t height);

/* Trata uma chamada gl* (nome sem sufixo de slot). Retorna o r0. */
uint32_t gl360_handle(const char *name, const uint32_t *a);

/* eglSwapBuffers: apresenta o frame (resolve+present no console;
 * dump opcional no host) e zera as estatisticas do frame. */
void gl360_swap_buffers(void);

/* Cursor do controle (coords 1280x720, ponta em x,y): setinha azul
 * desenhada no swap por cima do frame; visible=0 custo zero. */
void gl360_cursor(int x, int y, int visible, int pressed);

/* Desloca a visao pros lados na fase (px, clamp +-160; 0 = centro).
 * So draws fora de FBO; overlays nao deslocam. */
void gl360_view_offset(int px);

/* Credito discreto no rodape do menu inicial. */
void gl360_credit_visible(int visible);

/* Pre-carrega na GPU todas as texturas dirty (console): chamado na
 * transicao p/ a fase, p/ upload nao virar engasgo no meio dela.
 * No host e no-op. Retorna quantas subiram. */
int gl360_preload_textures(void);

/* Como gl360_preload_textures, mas com orcamento de tempo: sobe as
 * dirty maiores primeiro e para quando budget_ms estourar (checagem
 * entre uploads; pelo menos 1 sobe por chamada, p/ sempre progredir
 * mesmo com budget_ms==0 ou uma textura gigante). budget_ms<0 = sem
 * limite (todas). Pensado p/ espalhar o preload por varios frames
 * (ex.: 2-4 ms/frame no loading) em vez de travar num frame so.
 * No host e no-op seguro. Retorna quantas subiram nesta chamada. */
int gl360_preload_textures_budget(int budget_ms);

/* Overlay de FPS discreto no canto superior esquerdo, desenhado no
 * swap por cima do frame (console e dump do host): texto pequeno
 * "60 fps | med 57 | pior 23ms" sobre fundo escuro translucido so
 * atras do texto. visible=0 desliga com custo zero no swap. Os
 * valores sao de quem chama (fps atual, media, pior frame em ms);
 * negativos viram 0. No host, sem chamada, GL360_FPS=60,57,23 no
 * ambiente liga o overlay no dump p/ conferir o visual. */
void gl360_fps_overlay(int visible, int fps_now, int fps_avg,
                       int worst_ms);

/* Cutscene: frame DXT1 (BC1) w x h p/ desenhar fullscreen no proximo
 * swap (flipbook convertido offline; ver s3eVideoPlay no s3e360.c). */
void gl360_video_frame_dxt1(const uint8_t *data, int w, int h);

/* Estatisticas do ultimo frame apresentado (p/ log do integrador). */
extern uint32_t gl360_stat_draws;
extern uint32_t gl360_stat_verts;
extern uint32_t gl360_stat_textures;
/* Contadores p/ perfil: applies de estado GPU feitos x pulados pelo
 * cache de estado redundante (console; zero no host). */
extern uint32_t gl360_stat_state_applies;
extern uint32_t gl360_stat_state_skips;
/* Grupos de estado GPU realmente programados (max 8/draw; antes do
 * cache por grupo eram ~8 por apply). P/ perfil: grupos/frame diz o
 * custo real de estado, applies so conta draws com algum grupo. */
extern uint32_t gl360_stat_state_groups;

#endif /* GL360_H */
