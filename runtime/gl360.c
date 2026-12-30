/* gl360 -- ver gl360.h. */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h> /* clock_gettime: orcamento do preload (host e xsdk) */

#include "gl360.h"
#include "rt.h" /* recomp_mem, RD32/RD16 (build/recomp/rt.h) */

#if defined(__XSDK__)
#include "default_shaders.h" /* gerado: gl360_vert/gl360_frag */
#include "xsdk/gpu.h"
#include "xsdk/present.h"
#include "xsdk/shader.h"
#include "xsdk/texture.h"
#endif

#define FB_W 1280
#define FB_H 720
/* Potencias de 2 (by_id_slot usa mascara max-1). 4096/2048: sessao
 * longa criava textura/buffer alem de 1024/512 e o objeto novo
 * sumia em silencio (slot -1); custo e so o array de ponteiros. */
#define MAX_TEXTURES 4096
#define MAX_BUFFERS 2048
#define MAX_SHADERS 256
#define MAX_PROGRAMS 128
#define MAX_FBOS 64
#define MAX_RBOS 64
#define MAX_ATTRIBS 16
#define MAX_UNITS 8
/* ---- cursor do controle (leve3: sem foco/retangulos) ----
 * Setinha azul estilo do jogo desenhada no swap (GPU e dump host):
 * contorno escuro + preenchimento azul + brilho; pressed encolhe/
 * clareia. visible=0 custo zero. */
static int g_cursor_x, g_cursor_y, g_cursor_visible, g_cursor_pressed;
static int g_view_offset; /* desloca a visao na fase (analogico dir) */
void gl360_cursor(int x, int y, int visible, int pressed)
{
    g_cursor_x = x; g_cursor_y = y;
    g_cursor_visible = visible != 0;
    g_cursor_pressed = pressed != 0;
}
void gl360_view_offset(int px)
{
    if (px < -160) px = -160;
    if (px > 160) px = 160;
    g_view_offset = px;
}
/* Forma da seta (ponta na origem): triangulo principal + cauda. */
static const float g_cursor_tri[4][3][2] = {
    {{0,0},{0,34},{26,24}}, {{9,26},{14,40},{20,37}},
    {{9,26},{20,37},{15,24}}, {{0,0},{0,0},{0,0}}};
static int cursor_in_tri(float px, float py, const float t[3][2],
                         float scale, float ox, float oy)
{
    float x0 = t[0][0]*scale+ox, y0 = t[0][1]*scale+oy;
    float x1 = t[1][0]*scale+ox, y1 = t[1][1]*scale+oy;
    float x2 = t[2][0]*scale+ox, y2 = t[2][1]*scale+oy;
    float d = (y1-y2)*(x0-x2) + (x2-x1)*(y0-y2);
    if (d == 0) return 0;
    float a = ((y1-y2)*(px-x2) + (x2-x1)*(py-y2)) / d;
    float b = ((y2-y0)*(px-x2) + (x0-x2)*(py-y2)) / d;
    float c = 1 - a - b;
    return a >= 0 && b >= 0 && c >= 0;
}
static int cursor_pixel(int x, int y, int pass)
{
    /* pass 0=contorno (maior), 1=azul, 2=brilho interno */
    float scale = pass == 0 ? 1.22f : pass == 1 ? 1.0f : 0.62f;
    float ox = g_cursor_x - (pass == 0 ? 3.0f : pass == 2 ? -2.0f : 0.0f);
    float oy = g_cursor_y - (pass == 0 ? 3.0f : pass == 2 ? -2.0f : 0.0f);
    for (int i = 0; i < 3; i++)
        if (cursor_in_tri((float)x, (float)y, g_cursor_tri[i], scale, ox, oy))
            return 1;
    return 0;
}

/* ---- credito discreto (rodape do menu principal) ----
 * "Vector360 por Hent - github.com/Hentxy7" em fonte bitmap 3x5
 * propria, branco translucido com sombra, canto inferior esquerdo.
 * So aparece com gl360_credit_visible(1) (s3e360 liga no menu
 * inicial, ate o primeiro clique); nunca em loading/gameplay. */
static int g_credit_visible;
void gl360_credit_visible(int visible) { g_credit_visible = visible; }
static const char g_credit_text[] = "Vector360 por Hent - github.com/Hentxy7";
/* glifos 3x5, 5 linhas de 3 bits (maiusculas; texto exato no log) */
static const uint8_t *credit_glyph(char c)
{
    static const uint8_t g[][5] = {
        {2,5,7,5,5},{6,5,6,5,6},{3,4,4,4,3},{6,5,5,5,6}, /* A B C D */
        {7,4,6,4,7},{7,4,6,4,4},{3,4,5,5,3},{5,5,7,5,5}, /* E F G H */
        {7,2,2,2,7},{1,1,1,5,2},{5,5,6,5,5},{4,4,4,4,7}, /* I J K L */
        {5,7,7,5,5},{5,7,7,7,5},{2,5,5,5,2},{6,5,6,4,4}, /* M N O P */
        {2,5,5,6,3},{6,5,6,5,5},{3,4,2,1,6},{7,2,2,2,2}, /* Q R S T */
        {5,5,5,5,7},{5,5,5,5,2},{5,5,7,7,5},{5,5,2,5,5}, /* U V W X */
        {5,5,2,2,2},{7,1,2,4,7},                         /* Y Z */
        {7,5,5,5,7},{2,6,2,2,7},{2,5,1,2,7},{7,1,3,1,7}, /* 0 1 2 3 */
        {5,5,7,1,1},{7,4,6,1,6},{3,4,6,5,2},{7,1,2,2,2}, /* 4 5 6 7 */
        {2,5,2,5,2},{2,5,3,1,6},                         /* 8 9 */
    };
    static const uint8_t dash[5] = {0,0,7,0,0};
    static const uint8_t dot[5] = {0,0,0,0,2};
    static const uint8_t slash[5] = {1,1,2,4,4};
    static const uint8_t bar[5] = {2,2,2,2,2}; /* '|' do overlay FPS */
    static const uint8_t space[5] = {0,0,0,0,0};
    if (c >= 'a' && c <= 'z')
        c = (char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z')
        return g[c - 'A'];
    if (c >= '0' && c <= '9')
        return g[26 + c - '0'];
    if (c == '-')
        return dash;
    if (c == '.')
        return dot;
    if (c == '/')
        return slash;
    if (c == '|')
        return bar;
    return space;
}
#define CREDIT_SCALE 2
#define CREDIT_W ((int)(sizeof g_credit_text - 1) * 4 * CREDIT_SCALE)
/* Pixel da fonte 3x5 p/ texto qualquer (rx,ry relativos ao canto do
 * texto); credito e overlay de FPS compartilham. */
static int bitmap_text_pixel(const char *text, int len, int scale,
                             int rx, int ry)
{
    if (rx < 0 || ry < 0 || rx >= len * 4 * scale || ry >= 5 * scale)
        return 0;
    int ci = rx / (4 * scale);
    int gx = (rx % (4 * scale)) / scale;
    int gy = ry / scale;
    if (gx >= 3)
        return 0;
    return (credit_glyph(text[ci])[gy] >> (2 - gx)) & 1;
}
static int credit_pixel(int x, int y, int ox, int oy)
{
    return bitmap_text_pixel(g_credit_text, (int)sizeof g_credit_text - 1,
                             CREDIT_SCALE, x - ox, y - oy);
}

/* ---- overlay de FPS (canto superior esquerdo) ----
 * "60 fps | med 57 | pior 23ms" na mesma fonte 3x5 do credito
 * (digitos/letras ja existiam; '|' entrou acima), fundo escuro
 * translucido so atras do texto. Desenho no swap: xb_swap (GPU) e
 * dump_ppm (host). visible=0: nem o texto e montado no swap. */
#define FPS_SCALE 2
#define FPS_X 12
#define FPS_Y 10
#define FPS_PAD 4
static int g_fps_visible, g_fps_set; /* set: integrador ja chamou */
static char g_fps_text[40];
static int g_fps_len;
void gl360_fps_overlay(int visible, int fps_now, int fps_avg,
                       int worst_ms)
{
    g_fps_set = 1;
    g_fps_visible = visible != 0;
    if (!g_fps_visible)
        return;
    if (fps_now < 0) fps_now = 0;
    if (fps_now > 999) fps_now = 999;
    if (fps_avg < 0) fps_avg = 0;
    if (fps_avg > 999) fps_avg = 999;
    if (worst_ms < 0) worst_ms = 0;
    if (worst_ms > 9999) worst_ms = 9999;
    snprintf(g_fps_text, sizeof g_fps_text, "%d fps | med %d | pior %dms",
             fps_now, fps_avg, worst_ms);
    g_fps_len = (int)strlen(g_fps_text);
}
#define FPS_W (g_fps_len * 4 * FPS_SCALE)
#define FPS_H (5 * FPS_SCALE)

/* ---- cutscene flipbook DXT1 (convertida offline da copia do Hent) ---- */
static uint8_t *g_video_rgba;
static int g_video_w, g_video_h, g_video_pending;
static void dxt1_decode(const uint8_t *src, int w, int h, uint8_t *dst)
{
    for (int by = 0; by < h / 4; by++)
        for (int bx = 0; bx < w / 4; bx++) {
            const uint8_t *blk = src + (by * (w / 4) + bx) * 8;
            uint32_t c0 = blk[0] | blk[1] << 8;
            uint32_t c1 = blk[2] | blk[3] << 8;
            uint32_t bits = blk[4] | blk[5] << 8 | blk[6] << 16 |
                            (uint32_t)blk[7] << 24;
            uint8_t pal[4][3];
            uint32_t cs[2] = {c0, c1};
            for (int i = 0; i < 2; i++) {
                int r = (cs[i] >> 11) & 31, g = (cs[i] >> 5) & 63,
                    b = cs[i] & 31;
                pal[i][0] = (uint8_t)((r << 3) | (r >> 2));
                pal[i][1] = (uint8_t)((g << 2) | (g >> 4));
                pal[i][2] = (uint8_t)((b << 3) | (b >> 2));
            }
            for (int c = 0; c < 3; c++) {
                pal[2][c] = (uint8_t)((2 * pal[0][c] + pal[1][c]) / 3);
                pal[3][c] = (uint8_t)((pal[0][c] + 2 * pal[1][c]) / 3);
            }
            for (int i = 0; i < 16; i++) {
                int idx = (bits >> (2 * i)) & 3;
                int x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                uint8_t *px = dst + (y * w + x) * 4;
                px[0] = pal[idx][0]; px[1] = pal[idx][1];
                px[2] = pal[idx][2]; px[3] = 255;
            }
        }
}
void gl360_video_frame_dxt1(const uint8_t *data, int w, int h)
{
    if (!data || w <= 0 || h <= 0 || (w & 3) || (h & 3))
        return;
    if (w != g_video_w || h != g_video_h || !g_video_rgba) {
        free(g_video_rgba);
        g_video_rgba = (uint8_t *)malloc((size_t)w * h * 4);
        g_video_w = w; g_video_h = h;
    }
    if (g_video_rgba) {
        dxt1_decode(data, w, h, g_video_rgba);
        g_video_pending = 1;
    }
}
#define MAX_LEVELS 12

/* Constantes GL usadas. */
enum {
    GL_POINTS = 0x0000, GL_LINES = 0x0001, GL_LINE_LOOP = 0x0002,
    GL_LINE_STRIP = 0x0003, GL_TRIANGLES = 0x0004,
    GL_TRIANGLE_STRIP = 0x0005, GL_TRIANGLE_FAN = 0x0006,
    GL_DEPTH_BUFFER_BIT = 0x0100, GL_STENCIL_BUFFER_BIT = 0x0400,
    GL_COLOR_BUFFER_BIT = 0x4000,
    GL_BYTE = 0x1400, GL_UNSIGNED_BYTE = 0x1401, GL_SHORT = 0x1402,
    GL_UNSIGNED_SHORT = 0x1403, GL_INT = 0x1404, GL_UNSIGNED_INT = 0x1405,
    GL_FLOAT = 0x1406, GL_FIXED = 0x140C,
    GL_ALPHA = 0x1906, GL_RGB = 0x1907, GL_RGBA = 0x1908,
    GL_LUMINANCE = 0x1909, GL_LUMINANCE_ALPHA = 0x190A,
    GL_BGRA = 0x80E1,
    GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033, GL_UNSIGNED_SHORT_5_5_5_1 = 0x8034,
    GL_UNSIGNED_SHORT_5_6_5 = 0x8363,
    GL_ETC1_RGB8 = 0x8D64,
    GL_PVRTC_RGB_4BPP = 0x8C00, GL_PVRTC_RGBA_4BPP = 0x8C02,
    GL_PVRTC_RGB_2BPP = 0x8C01, GL_PVRTC_RGBA_2BPP = 0x8C03,
    GL_NEVER = 0x0200, GL_LESS = 0x0201, GL_EQUAL = 0x0202,
    GL_LEQUAL = 0x0203, GL_GREATER = 0x0204, GL_NOTEQUAL = 0x0205,
    GL_GEQUAL = 0x0206, GL_ALWAYS = 0x0207,
    GL_ZERO = 0, GL_ONE = 1, GL_SRC_COLOR = 0x0300,
    GL_ONE_MINUS_SRC_COLOR = 0x0301, GL_SRC_ALPHA = 0x0302,
    GL_ONE_MINUS_SRC_ALPHA = 0x0303, GL_DST_ALPHA = 0x0304,
    GL_ONE_MINUS_DST_ALPHA = 0x0305, GL_DST_COLOR = 0x0306,
    GL_ONE_MINUS_DST_COLOR = 0x0307, GL_SRC_ALPHA_SATURATE = 0x0308,
    GL_CONSTANT_COLOR = 0x8001, GL_ONE_MINUS_CONSTANT_COLOR = 0x8002,
    GL_CONSTANT_ALPHA = 0x8003, GL_ONE_MINUS_CONSTANT_ALPHA = 0x8004,
    GL_FUNC_ADD = 0x8006, GL_FUNC_SUBTRACT = 0x800A,
    GL_FUNC_REVERSE_SUBTRACT = 0x800B, GL_MIN = 0x8007, GL_MAX = 0x8008,
    GL_KEEP = 0x1E00, GL_REPLACE = 0x1E01, GL_INCR = 0x1E02,
    GL_DECR = 0x1E03, GL_INVERT = 0x150A, GL_INCR_WRAP = 0x8507,
    GL_DECR_WRAP = 0x8508,
    GL_BLEND = 0x0BE2, GL_DEPTH_TEST = 0x0B71, GL_STENCIL_TEST = 0x0B90,
    GL_SCISSOR_TEST = 0x0C11, GL_CULL_FACE = 0x0B44,
    GL_DITHER = 0x0BD0, GL_POLYGON_OFFSET_FILL = 0x8037,
    GL_SAMPLE_ALPHA_TO_COVERAGE = 0x809E, GL_SAMPLE_COVERAGE = 0x80A0,
    GL_FRONT = 0x0404, GL_BACK = 0x0405, GL_FRONT_AND_BACK = 0x0408,
    GL_CW = 0x0900, GL_CCW = 0x0901,
    GL_TEXTURE_2D = 0x0DE1, GL_TEXTURE0 = 0x84C0,
    GL_ARRAY_BUFFER = 0x8892, GL_ELEMENT_ARRAY_BUFFER = 0x8893,
    GL_FRAMEBUFFER = 0x8D40, GL_RENDERBUFFER = 0x8D41,
    GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_DEPTH_ATTACHMENT = 0x8D00,
    GL_STENCIL_ATTACHMENT = 0x8D20, GL_DEPTH_STENCIL_ATTACHMENT = 0x821A,
    GL_FRAGMENT_SHADER = 0x8B30, GL_VERTEX_SHADER = 0x8B31,
    GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82,
    GL_VALIDATE_STATUS = 0x8B83, GL_INFO_LOG_LENGTH = 0x8B84,
    GL_ACTIVE_UNIFORMS = 0x8B86, GL_ACTIVE_ATTRIBUTES = 0x8B89,
    GL_TEXTURE_MAG_FILTER = 0x2800, GL_TEXTURE_MIN_FILTER = 0x2801,
    GL_TEXTURE_WRAP_S = 0x2802, GL_TEXTURE_WRAP_T = 0x2803,
    GL_NEAREST = 0x2600, GL_LINEAR = 0x2601,
    GL_NEAREST_MIPMAP_NEAREST = 0x2700, GL_LINEAR_MIPMAP_NEAREST = 0x2701,
    GL_NEAREST_MIPMAP_LINEAR = 0x2702, GL_LINEAR_MIPMAP_LINEAR = 0x2703,
    GL_REPEAT = 0x2901, GL_CLAMP_TO_EDGE = 0x812F,
    GL_MIRRORED_REPEAT = 0x8370,
    GL_UNPACK_ALIGNMENT = 0x0CF5, GL_PACK_ALIGNMENT = 0x0D05,
    GL_VIEWPORT = 0x0BA2, GL_SCISSOR_BOX = 0x0C10,
};

static gl360_log_fn g_log;
static void glog(const char *fmt, ...)
{
    if (!g_log)
        return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_log("%s", buf);
}

uint32_t gl360_stat_draws, gl360_stat_verts, gl360_stat_textures;
uint32_t gl360_stat_state_applies, gl360_stat_state_skips;
uint32_t gl360_stat_state_groups;
static uint32_t g_tex_with_image;
static uint32_t g_tex_dirty_seq; /* leve4: preload sai cedo sem dirty */
static uint32_t g_frame_draws, g_frame_verts;
static uint64_t g_total_draws;

/* ---------------- memoria guest ---------------- */

static int guest_ok(uint32_t ptr, uint32_t len)
{
    return recomp_mem && ptr >= 0x1000u && ptr < 0x52000000u &&
           len <= 0x52000000u - ptr;
}
static uint8_t *guest_ptr(uint32_t ptr) { return recomp_mem + ptr; }
static uint32_t guest_rd32(uint32_t ptr)
{
    if (!guest_ok(ptr, 4))
        return 0;
#if defined(__PPC__) || defined(__powerpc__)
    if ((ptr & 3u) == 0) /* lwbrx, igual ao s3e360.c (leve4) */
        return __builtin_bswap32(*(const uint32_t *)guest_ptr(ptr));
#endif
    return RD32(ptr);
}
static void guest_wr32(uint32_t ptr, uint32_t v)
{
    if (guest_ok(ptr, 4))
        WR32(ptr, v);
}
static float bits_f(uint32_t u)
{
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static int guest_read_str(uint32_t ptr, char *out, size_t cap)
{
    if (!cap)
        return 0;
    out[0] = 0;
    if (!guest_ok(ptr, 1))
        return 0;
    size_t i = 0;
    while (i + 1 < cap && guest_ok(ptr + (uint32_t)i, 1)) {
        char ch = (char)guest_ptr(ptr)[i];
        out[i] = ch;
        if (!ch)
            return 1;
        i++;
    }
    out[i] = 0;
    return 1;
}
static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}
static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* ---------------- objetos GL ---------------- */

typedef struct {
    uint32_t id;
    int w, h, levels;
    uint8_t *rgba[MAX_LEVELS]; /* nivel 0..levels-1, RGBA8, linha 0 = 1a enviada */
    int lw[MAX_LEVELS], lh[MAX_LEVELS];
    uint32_t min_filter, mag_filter, wrap_s, wrap_t;
    int dirty;      /* precisa (re)subir p/ GPU */
    int gpu_levels; /* niveis na textura GPU atual */
    int rendered_fbo; /* conteudo veio de resolve de FBO (linhas invertidas) */
#if defined(__XSDK__)
    XsdkTexture gpu;
    int gpu_ok;
#endif
} Texture;
static Texture g_video_tex;
static int g_video_drawing;

typedef struct {
    uint32_t id;
    uint8_t *data;
    uint32_t size;
    uint32_t cap; /* pool: BufferData reusa sem malloc/free por draw */
} Buffer;

typedef struct {
    uint32_t id;
    uint32_t type; /* GL_VERTEX_SHADER / GL_FRAGMENT_SHADER */
    char *source;
} Shader;

#define MAX_UNIFORMS 64
#define MAX_BINDINGS 16
typedef struct {
    char *name;
    int32_t loc;
    float v[16]; /* mat4 ou vec4/float; ints em iv */
    int32_t iv[4];
    int is_set;
} Uniform;

typedef struct {
    uint32_t id;
    uint32_t vs, fs;
    int mode;     /* variante do fragment (gl360.frag) */
    int premult;  /* VS premultiplica a cor (ShaderPositionLengthTextureColor) */
    struct { char *name; int32_t loc; } binds[MAX_BINDINGS];
    int n_binds;
    Uniform uniforms[MAX_UNIFORMS];
    int n_uniforms;
    int next_loc;
    int loc_pos, loc_col, loc_uv; /* cache fetch_vertex; -2 = nao calculado */
    int uni_cache[12]; /* indice em uniforms[] por nome conhecido; -2=? */
    int uni_cache_n;   /* n_uniforms quando o cache foi calculado */
} Program;

typedef struct {
    uint32_t id;
    uint32_t color_tex; /* textura anexada (0 = nenhuma) */
    uint32_t color_rbo;
} Fbo;

typedef struct {
    uint32_t id;
    int w, h;
    uint8_t *rgba;
    uint32_t tex_id; /* textura-espelho p/ desenhar/amostrar */
} Rbo;

static Texture *g_textures[MAX_TEXTURES];
static Buffer *g_buffers[MAX_BUFFERS];
static Shader *g_shaders[MAX_SHADERS];
static Program *g_programs[MAX_PROGRAMS];
static Fbo *g_fbos[MAX_FBOS];
static Rbo *g_rbos[MAX_RBOS];
static uint32_t g_next_id = 1;


/* Lookup por id com sondagem aberta: antes, colisao no slot direto
 * (id % MAX) fazia varrer a tabela INTEIRA (textura 4096, buffer 2048,
 * programa 128) a cada chamada -- e sao varias por draw (tex0/tex1 no
 * apply, programa no uniform/draw, buffers nos attribs). Entradas
 * nunca saem da tabela (delete so libera os dados), entao a cadeia de
 * sondagem nunca quebra. id e o 1o campo de todos os objetos. */
static int by_id_slot(void **tab, int max, uint32_t id, int *found)
{
    uint32_t h = (id * 2654435761u) & (uint32_t)(max - 1);
    for (int k = 0; k < max; k++) {
        int i = (int)((h + (uint32_t)k) & (uint32_t)(max - 1));
        void *o = tab[i];
        if (!o) {
            *found = 0;
            return i;
        }
        if (*(const uint32_t *)o == id) {
            *found = 1;
            return i;
        }
    }
    *found = 0;
    return -1;
}

static Texture *tex_by_id(uint32_t id, int create)
{
    if (!id)
        return NULL;
    int found;
    int i = by_id_slot((void **)g_textures, MAX_TEXTURES, id, &found);
    if (found)
        return g_textures[i];
    if (i < 0) {
        /* Tabela cheia: objeto novo some (bug grafico leve). 1 log so. */
        static int logged;
        if (!logged) {
            logged = 1;
            glog("gl360: tabela de texturas CHEIA (%d); id %u sem slot",
                 MAX_TEXTURES, id);
        }
        return NULL;
    }
    if (!create)
        return NULL;
    Texture *o = (Texture *)calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->id = id;
    o->min_filter = GL_NEAREST_MIPMAP_LINEAR;
    o->mag_filter = GL_LINEAR;
    o->wrap_s = o->wrap_t = GL_REPEAT;
    g_textures[i] = o;
    return o;
}
static Buffer *buf_by_id(uint32_t id, int create)
{
    if (!id)
        return NULL;
    int found;
    int i = by_id_slot((void **)g_buffers, MAX_BUFFERS, id, &found);
    if (found)
        return g_buffers[i];
    if (i < 0) {
        static int logged;
        if (!logged) {
            logged = 1;
            glog("gl360: tabela de buffers CHEIA (%d); id %u sem slot",
                 MAX_BUFFERS, id);
        }
        return NULL;
    }
    if (!create)
        return NULL;
    Buffer *o = (Buffer *)calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->id = id;
    g_buffers[i] = o;
    return o;
}
static Shader *shader_by_id(uint32_t id, int create)
{
    if (!id)
        return NULL;
    int found;
    int i = by_id_slot((void **)g_shaders, MAX_SHADERS, id, &found);
    if (found)
        return g_shaders[i];
    if (!create || i < 0)
        return NULL;
    Shader *o = (Shader *)calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->id = id;
    g_shaders[i] = o;
    return o;
}
static Program *prog_by_id(uint32_t id, int create)
{
    if (!id)
        return NULL;
    int found;
    int i = by_id_slot((void **)g_programs, MAX_PROGRAMS, id, &found);
    if (found)
        return g_programs[i];
    if (!create || i < 0)
        return NULL;
    Program *o = (Program *)calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->id = id;
    o->mode = 0;
    o->loc_pos = o->loc_col = o->loc_uv = -2;
    for (int j = 0; j < 12; j++)
        o->uni_cache[j] = -2;
    o->uni_cache_n = -1;
    g_programs[i] = o;
    return o;
}
static Fbo *fbo_by_id(uint32_t id, int create)
{
    if (!id)
        return NULL;
    int found;
    int i = by_id_slot((void **)g_fbos, MAX_FBOS, id, &found);
    if (found)
        return g_fbos[i];
    if (!create || i < 0)
        return NULL;
    Fbo *o = (Fbo *)calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->id = id;
    g_fbos[i] = o;
    return o;
}
static Rbo *rbo_by_id(uint32_t id, int create)
{
    if (!id)
        return NULL;
    int found;
    int i = by_id_slot((void **)g_rbos, MAX_RBOS, id, &found);
    if (found)
        return g_rbos[i];
    if (!create || i < 0)
        return NULL;
    Rbo *o = (Rbo *)calloc(1, sizeof *o);
    if (!o)
        return NULL;
    o->id = id;
    g_rbos[i] = o;
    return o;
}

/* ---------------- estado GL ---------------- */

typedef struct {
    int enabled;
    int size;
    uint32_t type;
    int normalized;
    int stride;
    uint32_t ptr;    /* endereco guest (client array) ou offset no VBO */
    uint32_t buffer; /* VBO ligado quando o ponteiro foi definido */
} Attrib;

static struct {
    int active_unit;
    uint32_t bound_tex[MAX_UNITS];
    uint32_t array_buffer, element_buffer;
    uint32_t program;
    uint32_t fbo, rbo;
    Attrib attribs[MAX_ATTRIBS];
    float generic_attrib[MAX_ATTRIBS][4];
    int viewport[4];
    int scissor[4];
    int scissor_test, blend, depth_test, stencil_test, cull;
    float clear_color[4];
    float clear_depth;
    int clear_stencil;
    uint32_t blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a;
    uint32_t blend_eq_rgb, blend_eq_a;
    float blend_color[4];
    uint32_t depth_func;
    int depth_mask;
    uint32_t stencil_func, stencil_ref, stencil_mask;
    uint32_t stencil_fail, stencil_dpfail, stencil_dppass;
    uint32_t stencil_func_b, stencil_ref_b, stencil_mask_b;
    uint32_t stencil_fail_b, stencil_dpfail_b, stencil_dppass_b;
    uint32_t stencil_wmask, stencil_wmask_b;
    uint32_t cull_mode, front_face;
    int color_mask[4];
    float line_width;
    int unpack_alignment, pack_alignment;
    float depth_range[2];
    uint32_t error;
} S;

static void state_reset(void)
{
    memset(&S, 0, sizeof S);
    S.viewport[2] = FB_W;
    S.viewport[3] = FB_H;
    S.scissor[2] = FB_W;
    S.scissor[3] = FB_H;
    S.clear_depth = 1.0f;
    S.blend_src_rgb = S.blend_src_a = GL_ONE;
    S.blend_dst_rgb = S.blend_dst_a = GL_ZERO;
    S.blend_eq_rgb = S.blend_eq_a = GL_FUNC_ADD;
    S.depth_func = GL_LESS;
    S.depth_mask = 1;
    S.stencil_func = S.stencil_func_b = GL_ALWAYS;
    S.stencil_mask = S.stencil_mask_b = 0xFFFFFFFFu;
    S.stencil_fail = S.stencil_dpfail = S.stencil_dppass = GL_KEEP;
    S.stencil_fail_b = S.stencil_dpfail_b = S.stencil_dppass_b = GL_KEEP;
    S.stencil_wmask = S.stencil_wmask_b = 0xFFFFFFFFu;
    S.cull_mode = GL_BACK;
    S.front_face = GL_CCW;
    S.color_mask[0] = S.color_mask[1] = S.color_mask[2] = S.color_mask[3] = 1;
    S.line_width = 1.0f;
    for (int i = 0; i < MAX_ATTRIBS; i++)
        S.generic_attrib[i][3] = 1.0f;
    S.unpack_alignment = 4;
    S.pack_alignment = 4;
    S.depth_range[1] = 1.0f;
    for (int i = 0; i < MAX_ATTRIBS; i++)
        S.generic_attrib[i][3] = 1.0f;
}

/* ---------------- texturas: decode p/ RGBA8 ---------------- */

static void tex_free_levels(Texture *t)
{
    if (t->rgba[0] && g_tex_with_image)
        g_tex_with_image--;
    for (int i = 0; i < MAX_LEVELS; i++) {
        free(t->rgba[i]);
        t->rgba[i] = NULL;
        t->lw[i] = t->lh[i] = 0;
    }
    t->levels = 0;
    t->dirty = 1; g_tex_dirty_seq++;
}

/* ETC1: bloco 4x4, 8 bytes big-endian na ordem do arquivo. */
static void etc1_block(const uint8_t *b, uint8_t *out, int stride_px)
{
    uint32_t hi = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                  ((uint32_t)b[2] << 8) | b[3];
    uint32_t lo = ((uint32_t)b[4] << 24) | ((uint32_t)b[5] << 16) |
                  ((uint32_t)b[6] << 8) | b[7];
    static const int mod[8][4] = {
        {2, 8, -2, -8}, {5, 17, -5, -17}, {9, 29, -9, -29},
        {13, 42, -13, -42}, {18, 60, -18, -60}, {24, 80, -24, -80},
        {33, 106, -33, -106}, {47, 183, -47, -183},
    };
    int flip = (hi >> 0) & 1;
    int diff = (hi >> 1) & 1;
    int table1 = (hi >> 5) & 7, table2 = (hi >> 2) & 7;
    int base[2][3];
    if (diff) {
        int r = (hi >> 27) & 31, g = (hi >> 19) & 31, bl = (hi >> 11) & 31;
        int dr = (hi >> 24) & 7, dg = (hi >> 16) & 7, db = (hi >> 8) & 7;
        if (dr & 4) dr -= 8;
        if (dg & 4) dg -= 8;
        if (db & 4) db -= 8;
        base[0][0] = (r << 3) | (r >> 2);
        base[0][1] = (g << 3) | (g >> 2);
        base[0][2] = (bl << 3) | (bl >> 2);
        int r2 = r + dr, g2 = g + dg, b2 = bl + db;
        base[1][0] = (r2 << 3) | (r2 >> 2);
        base[1][1] = (g2 << 3) | (g2 >> 2);
        base[1][2] = (b2 << 3) | (b2 >> 2);
    } else {
        int r1 = (hi >> 28) & 15, r2 = (hi >> 24) & 15;
        int g1 = (hi >> 20) & 15, g2 = (hi >> 16) & 15;
        int b1 = (hi >> 12) & 15, b2 = (hi >> 8) & 15;
        base[0][0] = (r1 << 4) | r1; base[0][1] = (g1 << 4) | g1;
        base[0][2] = (b1 << 4) | b1;
        base[1][0] = (r2 << 4) | r2; base[1][1] = (g2 << 4) | g2;
        base[1][2] = (b2 << 4) | b2;
    }
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++) {
            int idx = x * 4 + y;
            int msb = (lo >> (31 - idx)) & 1;
            int lsb = (lo >> (15 - idx)) & 1;
            int sel = (msb << 1) | lsb;
            int sub = flip ? (y >= 2) : (x >= 2);
            const int *m = mod[sub ? table2 : table1];
            int delta = m[sel == 0 ? 0 : sel == 1 ? 1 : sel == 2 ? 2 : 3];
            uint8_t *px = out + (y * stride_px + x) * 4;
            for (int c = 0; c < 3; c++) {
                int v = base[sub][c] + delta;
                px[c] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
            }
            px[3] = 255;
        }
}

/* Decodifica uma imagem guest p/ RGBA8 novo (malloc). NULL se formato
 * desconhecido. row_bytes guest respeita UNPACK_ALIGNMENT. */
static uint8_t *decode_image(uint32_t format, uint32_t type, int w, int h,
                             uint32_t src_guest, int compressed,
                             uint32_t image_size)
{
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192)
        return NULL;
    uint8_t *out = (uint8_t *)malloc((size_t)w * h * 4);
    if (!out)
        return NULL;
    if (compressed) {
        if (format == GL_ETC1_RGB8) {
            int bw = (w + 3) / 4, bh = (h + 3) / 4;
            if (!guest_ok(src_guest, (uint32_t)bw * bh * 8u)) {
                free(out);
                return NULL;
            }
            static uint8_t tmp[4 * 4 * 4];
            for (int by = 0; by < bh; by++)
                for (int bx = 0; bx < bw; bx++) {
                    etc1_block(guest_ptr(src_guest) + (by * bw + bx) * 8,
                               tmp, 4);
                    for (int y = 0; y < 4 && by * 4 + y < h; y++)
                        for (int x = 0; x < 4 && bx * 4 + x < w; x++)
                            memcpy(out + ((by * 4 + y) * w + bx * 4 + x) * 4,
                                   tmp + (y * 4 + x) * 4, 4);
                }
            return out;
        }
        glog("gl360: textura comprimida formato 0x%04X (%dx%d, %u B) sem "
             "decode; usando magenta",
             format, w, h, image_size);
        for (int i = 0; i < w * h; i++) {
            out[i * 4 + 0] = 255; out[i * 4 + 1] = 0;
            out[i * 4 + 2] = 255; out[i * 4 + 3] = 255;
        }
        return out;
    }
    int bpp;
    switch (type) {
    case GL_UNSIGNED_BYTE:
        bpp = format == GL_RGBA || format == GL_BGRA ? 4
              : format == GL_RGB ? 3
              : format == GL_LUMINANCE_ALPHA ? 2 : 1;
        break;
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1:
        bpp = 2;
        break;
    default:
        glog("gl360: TexImage formato 0x%04X tipo 0x%04X sem decode; magenta",
             format, type);
        for (int i = 0; i < w * h; i++) {
            out[i * 4 + 0] = 255; out[i * 4 + 1] = 0;
            out[i * 4 + 2] = 255; out[i * 4 + 3] = 255;
        }
        return out;
    }
    int align = S.unpack_alignment ? S.unpack_alignment : 1;
    int row = (w * bpp + align - 1) / align * align;
    if (format == GL_RGBA && type == GL_UNSIGNED_BYTE && src_guest &&
        row == w * 4 && guest_ok(src_guest, (uint32_t)w * h * 4u)) {
        memcpy(out, guest_ptr(src_guest), (size_t)w * h * 4);
        return out;
    }
    if (src_guest && !guest_ok(src_guest, (uint32_t)row * (h - 1) + w * bpp)) {
        free(out);
        return NULL;
    }
    for (int y = 0; y < h; y++) {
        const uint8_t *s = src_guest ? guest_ptr(src_guest) + y * row : NULL;
        uint8_t *d = out + y * w * 4;
        for (int x = 0; x < w; x++, d += 4) {
            if (!s) {
                d[0] = d[1] = d[2] = 0; d[3] = 255;
                continue;
            }
            const uint8_t *p = s + x * bpp;
            if (type == GL_UNSIGNED_SHORT_5_6_5) {
                uint32_t v = p[0] | (p[1] << 8);
                d[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
                d[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
                d[2] = (uint8_t)((v & 31) * 255 / 31);
                d[3] = 255;
            } else if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
                uint32_t v = p[0] | (p[1] << 8);
                d[0] = (uint8_t)(((v >> 12) & 15) * 17);
                d[1] = (uint8_t)(((v >> 8) & 15) * 17);
                d[2] = (uint8_t)(((v >> 4) & 15) * 17);
                d[3] = (uint8_t)((v & 15) * 17);
            } else if (type == GL_UNSIGNED_SHORT_5_5_5_1) {
                uint32_t v = p[0] | (p[1] << 8);
                d[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
                d[1] = (uint8_t)(((v >> 6) & 31) * 255 / 31);
                d[2] = (uint8_t)(((v >> 1) & 31) * 255 / 31);
                d[3] = (v & 1) ? 255 : 0;
            } else if (format == GL_RGBA) {
                d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = p[3];
            } else if (format == GL_BGRA) {
                d[0] = p[2]; d[1] = p[1]; d[2] = p[0]; d[3] = p[3];
            } else if (format == GL_RGB) {
                d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
            } else if (format == GL_ALPHA) {
                d[0] = d[1] = d[2] = 255; d[3] = p[0];
            } else if (format == GL_LUMINANCE) {
                d[0] = d[1] = d[2] = p[0]; d[3] = 255;
            } else if (format == GL_LUMINANCE_ALPHA) {
                d[0] = d[1] = d[2] = p[0]; d[3] = p[1];
            } else {
                d[0] = 255; d[1] = 0; d[2] = 255; d[3] = 255;
            }
        }
    }
    return out;
}

static void tex_set_level(Texture *t, int level, int w, int h, uint8_t *rgba)
{
    if (level < 0 || level >= MAX_LEVELS) {
        free(rgba);
        return;
    }
    if (level == 0) {
        tex_free_levels(t);
        t->w = w;
        t->h = h;
    }
    if (level == 0 && !t->rgba[0] && rgba)
        g_tex_with_image++;
    free(t->rgba[level]);
    t->rgba[level] = rgba;
    t->lw[level] = w;
    t->lh[level] = h;
    if (level + 1 > t->levels)
        t->levels = level + 1;
    t->dirty = 1; g_tex_dirty_seq++;
}

static void tex_generate_mipmaps(Texture *t)
{
    if (!t || !t->rgba[0])
        return;
    int w = t->lw[0], h = t->lh[0];
    int level = 0;
    while ((w > 1 || h > 1) && level + 1 < MAX_LEVELS) {
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        uint8_t *src = t->rgba[level];
        uint8_t *dst = (uint8_t *)malloc((size_t)nw * nh * 4);
        if (!dst)
            return;
        for (int y = 0; y < nh; y++)
            for (int x = 0; x < nw; x++) {
                int sx = x * 2, sy = y * 2;
                int sx1 = sx + 1 < w ? sx + 1 : sx;
                int sy1 = sy + 1 < h ? sy + 1 : sy;
                for (int c = 0; c < 4; c++) {
                    int sum = src[(sy * w + sx) * 4 + c] +
                              src[(sy * w + sx1) * 4 + c] +
                              src[(sy1 * w + sx) * 4 + c] +
                              src[(sy1 * w + sx1) * 4 + c];
                    dst[(y * nw + x) * 4 + c] = (uint8_t)((sum + 2) / 4);
                }
            }
        level++;
        free(t->rgba[level]);
        t->rgba[level] = dst;
        t->lw[level] = nw;
        t->lh[level] = nh;
        w = nw;
        h = nh;
    }
    t->levels = level + 1;
    t->dirty = 1; g_tex_dirty_seq++;
}

/* ---------------- programas / shaders ---------------- */

static int contains(const char *s, const char *needle)
{
    return s && strstr(s, needle) != NULL;
}

/* Classifica o par VS/FS numa variante do shader generico. */
static void prog_classify(Program *p)
{
    Shader *vs = shader_by_id(p->vs, 0);
    Shader *fs = shader_by_id(p->fs, 0);
    const char *v = vs ? vs->source : NULL;
    const char *f = fs ? fs->source : NULL;
    p->premult = contains(v, "a_color.rgb * a_color.a");
    if (!f) {
        p->mode = 0;
    } else if (contains(f, "u_mask")) {
        p->mode = 3;
    } else if (contains(f, "CC_alpha_value")) {
        p->mode = 5;
    } else if (contains(f, "vec3(1.0, 1.0, 1.0)")) {
        p->mode = 1;
    } else if (contains(f, "length(v_texcoord)") ||
               contains(f, "length(v_texCoord)")) {
        p->mode = 2;
    } else if (contains(f, "u_color") && contains(f, "texture2D")) {
        p->mode = 4;
    } else if (contains(f, ".a * texture2D") ||
               contains(f, "texture2D(CC_Texture0, v_texCoord).a")) {
        p->mode = 6;
    } else if (!contains(f, "texture2D")) {
        p->mode = 8;
    } else if (!contains(f, "v_fragmentColor") && !contains(f, "v_color") &&
               !contains(f, "inColour")) {
        p->mode = 7;
    } else {
        p->mode = 0;
    }
    glog("gl360: programa %u classificado modo %d premult %d", p->id,
         p->mode, p->premult);
}

static Uniform *uniform_by_name(Program *p, const char *name, int create)
{
    for (int i = 0; i < p->n_uniforms; i++)
        if (strcmp(p->uniforms[i].name, name) == 0)
            return &p->uniforms[i];
    if (!create || p->n_uniforms >= MAX_UNIFORMS)
        return NULL;
    Uniform *u = &p->uniforms[p->n_uniforms++];
    memset(u, 0, sizeof *u);
    u->name = dup_str(name);
    u->loc = p->next_loc++;
    return u;
}
static Uniform *uniform_by_loc(Program *p, int32_t loc)
{
    if (!p || loc < 0)
        return NULL;
    /* loc e atribuido em ordem de criacao: indice direto no caso comum */
    if (loc < p->n_uniforms && p->uniforms[loc].loc == loc)
        return &p->uniforms[loc];
    for (int i = 0; i < p->n_uniforms; i++)
        if (p->uniforms[i].loc == loc)
            return &p->uniforms[i];
    return NULL;
}
static const Uniform *uniform_named(const Program *p, const char *name)
{
    if (!p)
        return NULL;
    for (int i = 0; i < p->n_uniforms; i++)
        if (strcmp(p->uniforms[i].name, name) == 0)
            return &p->uniforms[i];
    return NULL;
}
/* uniform_named com cache por slot (teste7): draws chamam varios
 * por frame e cada um varria uniforms[] com strcmp. */
static const Uniform *uniform_cached(const Program *p, int slot,
                                     const char *name)
{
    if (!p)
        return NULL;
    Program *pc = (Program *)p;
    if (pc->uni_cache_n != pc->n_uniforms) {
        for (int i = 0; i < 12; i++)
            pc->uni_cache[i] = -2;
        pc->uni_cache_n = pc->n_uniforms;
    }
    if (pc->uni_cache[slot] == -2) {
        const Uniform *u = uniform_named(p, name);
        pc->uni_cache[slot] = u ? (int)(u - pc->uniforms) : -1;
    }
    return pc->uni_cache[slot] >= 0 ? &pc->uniforms[pc->uni_cache[slot]]
                                    : NULL;
}
static int attrib_loc_for(const Program *p, const char *const *names,
                          int n_names, int fallback)
{
    if (p) {
        for (int i = 0; i < p->n_binds; i++)
            for (int j = 0; j < n_names; j++)
                if (strcmp(p->binds[i].name, names[j]) == 0)
                    return (int)p->binds[i].loc;
    }
    return fallback;
}

/* ---------------- vertices ---------------- */

typedef struct {
    float pos[4];
    float color[4];
    float uv[2];
} Vertex;

static const uint8_t *attrib_src(const Attrib *at, uint32_t index,
                                 int *ok)
{
    *ok = 0;
    if (at->buffer) {
        Buffer *b = buf_by_id(at->buffer, 0);
        if (!b || !b->data)
            return NULL;
        uint32_t stride = at->stride ? (uint32_t)at->stride : 0;
        uint64_t off = (uint64_t)at->ptr + (uint64_t)index * stride;
        if (off >= b->size)
            return NULL;
        *ok = 1;
        return b->data + off;
    }
    int comp = at->type == GL_FLOAT || at->type == GL_FIXED ? 4
               : at->type == GL_UNSIGNED_SHORT || at->type == GL_SHORT ? 2
                                                                          : 1;
    uint32_t stride = at->stride ? (uint32_t)at->stride
                                 : (uint32_t)(at->size * comp);
    uint64_t addr = (uint64_t)at->ptr + (uint64_t)index * stride;
    if (addr > 0xFFFFFFFFu || !guest_ok((uint32_t)addr, (uint32_t)(at->size * comp)))
        return NULL;
    *ok = 1;
    return guest_ptr((uint32_t)addr);
}

static void fetch_attrib(int loc, uint32_t index, float out[4],
                         const float dflt[4])
{
    out[0] = dflt[0]; out[1] = dflt[1]; out[2] = dflt[2]; out[3] = dflt[3];
    if (loc < 0 || loc >= MAX_ATTRIBS)
        return;
    const Attrib *at = &S.attribs[loc];
    if (!at->enabled) {
        out[0] = S.generic_attrib[loc][0];
        out[1] = S.generic_attrib[loc][1];
        out[2] = S.generic_attrib[loc][2];
        out[3] = S.generic_attrib[loc][3];
        return;
    }
    int ok;
    const uint8_t *p = attrib_src(at, index, &ok);
    if (!ok)
        return;
    int n = at->size < 1 ? 1 : at->size > 4 ? 4 : at->size;
    for (int i = 0; i < n; i++) {
        switch (at->type) {
        case GL_FLOAT: {
            uint32_t u = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
                         ((uint32_t)p[i * 4 + 2] << 16) |
                         ((uint32_t)p[i * 4 + 3] << 24);
            out[i] = bits_f(u);
            break;
        }
        case GL_FIXED: {
            uint32_t u = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
                         ((uint32_t)p[i * 4 + 2] << 16) |
                         ((uint32_t)p[i * 4 + 3] << 24);
            out[i] = (int32_t)u / 65536.0f;
            break;
        }
        case GL_UNSIGNED_BYTE:
            out[i] = at->normalized ? p[i] / 255.0f : (float)p[i];
            break;
        case GL_BYTE:
            out[i] = at->normalized
                         ? clampf((int8_t)p[i] / 127.0f, -1.0f, 1.0f)
                         : (float)(int8_t)p[i];
            break;
        case GL_UNSIGNED_SHORT: {
            uint32_t v = p[i * 2] | (p[i * 2 + 1] << 8);
            out[i] = at->normalized ? v / 65535.0f : (float)v;
            break;
        }
        case GL_SHORT: {
            int32_t v = (int16_t)(p[i * 2] | (p[i * 2 + 1] << 8));
            out[i] = at->normalized ? clampf(v / 32767.0f, -1.0f, 1.0f)
                                    : (float)v;
            break;
        }
        case GL_UNSIGNED_INT: {
            uint32_t u = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
                         ((uint32_t)p[i * 4 + 2] << 16) |
                         ((uint32_t)p[i * 4 + 3] << 24);
            out[i] = at->normalized ? u / 4294967295.0f : (float)u;
            break;
        }
        case GL_INT: {
            uint32_t u = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
                         ((uint32_t)p[i * 4 + 2] << 16) |
                         ((uint32_t)p[i * 4 + 3] << 24);
            out[i] = at->normalized
                         ? clampf((int32_t)u / 2147483647.0f, -1.0f, 1.0f)
                         : (float)(int32_t)u;
            break;
        }
        default:
            break;
        }
    }
}

static void fetch_vertex(const Program *p, uint32_t index, Vertex *v)
{
    static const char *const pos_names[] = {"a_position", "inVert", "aVertex"};
    static const char *const col_names[] = {"a_color"};
    static const char *const uv_names[] = {"a_texCoord", "a_texcoord",
                                           "inUV0"};
    static const float dpos[4] = {0, 0, 0, 1};
    static const float dcol[4] = {1, 1, 1, 1};
    static const float duv[4] = {0, 0, 0, 1};
    float tmp[4];
    Program *pc = (Program *)p;
    if (pc && pc->loc_pos == -2) {
        pc->loc_pos = attrib_loc_for(p, pos_names, 3, 0);
        pc->loc_col = attrib_loc_for(p, col_names, 1, 1);
        pc->loc_uv = attrib_loc_for(p, uv_names, 3, 2);
    }
    fetch_attrib(pc ? pc->loc_pos : 0, index, v->pos, dpos);
    fetch_attrib(pc ? pc->loc_col : 1, index, v->color, dcol);
    fetch_attrib(pc ? pc->loc_uv : 2, index, tmp, duv);
    v->uv[0] = tmp[0];
    v->uv[1] = tmp[1];
}

/* Matriz MVP vigente do programa (identidade se nunca setada). */
static void prog_mvp(const Program *p, float m[16])
{
    static const float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    const Uniform *u = uniform_cached(p, 0, "CC_MVPMatrix");
    if (!u || !u->is_set)
        u = uniform_cached(p, 1, "inPMVMat");
    if (u && u->is_set) {
        memcpy(m, u->v, sizeof ident);
        return;
    }
    const Uniform *pm = uniform_cached(p, 2, "CC_PMatrix");
    const Uniform *mv = uniform_cached(p, 3, "CC_MVMatrix");
    if (pm && pm->is_set && mv && mv->is_set) {
        for (int c = 0; c < 4; c++)
            for (int r = 0; r < 4; r++) {
                float s = 0;
                for (int k = 0; k < 4; k++)
                    s += pm->v[k * 4 + r] * mv->v[c * 4 + k];
                m[c * 4 + r] = s;
            }
        return;
    }
    memcpy(m, ident, sizeof ident);
}

/* ---------------- framebuffer software (host) ---------------- */

static uint8_t *g_fb;       /* RGBA8 FB_W x FB_H */
static float *g_fb_depth;
static uint8_t *g_fb_stencil;

static void fb_ensure(void)
{
    if (g_fb)
        return;
    g_fb = (uint8_t *)calloc(FB_W * FB_H, 4);
    g_fb_depth = (float *)malloc(FB_W * FB_H * sizeof(float));
    g_fb_stencil = (uint8_t *)calloc(FB_W * FB_H, 1);
    if (g_fb_depth)
        for (int i = 0; i < FB_W * FB_H; i++)
            g_fb_depth[i] = 1.0f;
}

/* Alvo atual: textura do FBO ou framebuffer principal. */
typedef struct {
    uint8_t *rgba;
    int w, h;
    Texture *tex; /* se alvo e textura (dirty ao desenhar) */
} Target;

static Target current_target(void)
{
    Target t = {NULL, FB_W, FB_H, NULL};
    if (S.fbo) {
        Fbo *f = fbo_by_id(S.fbo, 0);
        if (f && f->color_tex) {
            Texture *tx = tex_by_id(f->color_tex, 0);
            if (tx && tx->rgba[0]) {
                t.rgba = tx->rgba[0];
                t.w = tx->lw[0];
                t.h = tx->lh[0];
                t.tex = tx;
                return t;
            }
        }
        if (f && f->color_rbo) {
            Rbo *r = rbo_by_id(f->color_rbo, 0);
            if (r && r->rgba) {
                t.rgba = r->rgba;
                t.w = r->w;
                t.h = r->h;
                return t;
            }
        }
    }
    fb_ensure();
    t.rgba = g_fb;
    return t;
}

static int compare_pass(uint32_t func, float a, float b)
{
    switch (func) {
    case GL_NEVER: return 0;
    case GL_LESS: return a < b;
    case GL_EQUAL: return a == b;
    case GL_LEQUAL: return a <= b;
    case GL_GREATER: return a > b;
    case GL_NOTEQUAL: return a != b;
    case GL_GEQUAL: return a >= b;
    default: return 1;
    }
}
static float blend_factor(uint32_t f, const float src[4], const float dst[4],
                          int channel)
{
    switch (f) {
    case GL_ZERO: return 0;
    case GL_ONE: return 1;
    case GL_SRC_COLOR: return src[channel];
    case GL_ONE_MINUS_SRC_COLOR: return 1 - src[channel];
    case GL_SRC_ALPHA: return src[3];
    case GL_ONE_MINUS_SRC_ALPHA: return 1 - src[3];
    case GL_DST_ALPHA: return dst[3];
    case GL_ONE_MINUS_DST_ALPHA: return 1 - dst[3];
    case GL_DST_COLOR: return dst[channel];
    case GL_ONE_MINUS_DST_COLOR: return 1 - dst[channel];
    case GL_SRC_ALPHA_SATURATE:
        return channel == 3 ? 1.0f
                            : (src[3] < 1 - dst[3] ? src[3] : 1 - dst[3]);
    case GL_CONSTANT_COLOR: return S.blend_color[channel];
    case GL_ONE_MINUS_CONSTANT_COLOR: return 1 - S.blend_color[channel];
    case GL_CONSTANT_ALPHA: return S.blend_color[3];
    case GL_ONE_MINUS_CONSTANT_ALPHA: return 1 - S.blend_color[3];
    default: return 1;
    }
}
static float blend_op(uint32_t op, float s, float d)
{
    switch (op) {
    case GL_FUNC_SUBTRACT: return s - d;
    case GL_FUNC_REVERSE_SUBTRACT: return d - s;
    case GL_MIN: return s < d ? s : d;
    case GL_MAX: return s > d ? s : d;
    default: return s + d;
    }
}

static float wrap_coord(float u, uint32_t wrap)
{
    if (wrap == GL_REPEAT)
        return u - floorf(u);
    if (wrap == GL_MIRRORED_REPEAT) {
        float m = fmodf(fabsf(u), 2.0f);
        return m > 1.0f ? 2.0f - m : m;
    }
    return clampf(u, 0.0f, 1.0f);
}

static void sample_texture(const Texture *t, float u, float v, float lod,
                           float out[4])
{
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    if (!t || !t->rgba[0])
        return;
    int level = 0;
    int use_mip = t->min_filter >= GL_NEAREST_MIPMAP_NEAREST;
    if (use_mip && t->levels > 1) {
        level = (int)floorf(lod + 0.5f);
        if (level < 0) level = 0;
        if (level >= t->levels) level = t->levels - 1;
        while (level > 0 && !t->rgba[level])
            level--;
    }
    int w = t->lw[level], h = t->lh[level];
    const uint8_t *img = t->rgba[level];
    if (!img || w <= 0 || h <= 0)
        return;
    float uu = wrap_coord(u, t->wrap_s);
    float vv = wrap_coord(v, t->wrap_t);
    int linear = (lod > 0.5f && use_mip)
                     ? (t->min_filter == GL_LINEAR_MIPMAP_LINEAR ||
                        t->min_filter == GL_LINEAR_MIPMAP_NEAREST)
                     : t->mag_filter == GL_LINEAR;
    if (!linear) {
        int x = (int)(uu * w);
        int y = (int)(vv * h);
        if (x >= w) x = w - 1;
        if (y >= h) y = h - 1;
        const uint8_t *p = img + (y * w + x) * 4;
        for (int c = 0; c < 4; c++)
            out[c] = p[c] / 255.0f;
        return;
    }
    float fx = uu * w - 0.5f, fy = vv * h - 0.5f;
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    float tx = fx - x0, ty = fy - y0;
    for (int c = 0; c < 4; c++) {
        float acc = 0;
        for (int dy = 0; dy < 2; dy++)
            for (int dx = 0; dx < 2; dx++) {
                int x = x0 + dx, y = y0 + dy;
                if (t->wrap_s == GL_REPEAT)
                    x = ((x % w) + w) % w;
                else
                    x = x < 0 ? 0 : x >= w ? w - 1 : x;
                if (t->wrap_t == GL_REPEAT)
                    y = ((y % h) + h) % h;
                else
                    y = y < 0 ? 0 : y >= h ? h - 1 : y;
                float wgt = (dx ? tx : 1 - tx) * (dy ? ty : 1 - ty);
                acc += img[(y * w + x) * 4 + c] / 255.0f * wgt;
            }
        out[c] = acc;
    }
}

typedef struct {
    float x, y;     /* pixels do alvo */
    float z;        /* profundidade 0..1 */
    float inv_w;
    float color[4]; /* premultiplicado por inv_w na interpolacao */
    float uv[2];
} SVert;

static void shade_fragment(const Program *p, const float color_in[4],
                           const float uv[2], float lod, float out[4])
{
    float color[4] = {color_in[0], color_in[1], color_in[2], color_in[3]};
    if (p && p->premult) {
        color[0] *= color[3];
        color[1] *= color[3];
        color[2] *= color[3];
    }
    int mode = p ? p->mode : 0;
    const Uniform *sampler_u = uniform_cached(p, 7, "CC_Texture0");
    int unit0 = sampler_u && sampler_u->is_set ? sampler_u->iv[0] : 0;
    if (!sampler_u) {
        sampler_u = uniform_cached(p, 8, "u_texture");
        if (sampler_u && sampler_u->is_set)
            unit0 = sampler_u->iv[0];
    }
    if (!sampler_u) {
        sampler_u = uniform_cached(p, 9, "inSampler0");
        if (sampler_u && sampler_u->is_set)
            unit0 = sampler_u->iv[0];
    }
    if (unit0 < 0 || unit0 >= MAX_UNITS)
        unit0 = 0;
    Texture *tex0 = tex_by_id(S.bound_tex[unit0], 0);
    float tex[4];
    sample_texture(tex0, uv[0], uv[1], lod, tex);
    switch (mode) {
    case 1:
        if (tex[0] == 1.0f && tex[1] == 1.0f && tex[2] == 1.0f)
            memcpy(out, color, sizeof color);
        else
            memcpy(out, tex, sizeof tex);
        break;
    case 2: {
        float s = (1.0f - sqrtf(uv[0] * uv[0] + uv[1] * uv[1])) >= 0 ? 1 : 0;
        for (int c = 0; c < 4; c++)
            out[c] = color[c] * s;
        break;
    }
    case 3: {
        const Uniform *mu = uniform_cached(p, 10, "u_mask");
        int unit1 = mu && mu->is_set ? mu->iv[0] : 1;
        if (unit1 < 0 || unit1 >= MAX_UNITS)
            unit1 = 1;
        float mask[4];
        sample_texture(tex_by_id(S.bound_tex[unit1], 0), uv[0], uv[1],
                       lod, mask);
        out[0] = color[0] * tex[0];
        out[1] = color[1] * tex[1];
        out[2] = color[2] * tex[2];
        out[3] = color[3] * mask[3] * tex[3];
        break;
    }
    case 4: {
        const Uniform *uc = uniform_cached(p, 4, "u_color");
        float c[4] = {1, 1, 1, 1};
        if (uc && uc->is_set)
            memcpy(c, uc->v, sizeof c);
        for (int i = 0; i < 4; i++)
            out[i] = tex[i] * c[i];
        break;
    }
    case 5: {
        const Uniform *av = uniform_cached(p, 6, "CC_alpha_value");
        float alpha_value = av && av->is_set ? av->v[0] : 0.0f;
        if (tex[3] <= alpha_value) {
            out[3] = -1.0f; /* discard */
            return;
        }
        for (int i = 0; i < 4; i++)
            out[i] = tex[i] * color[i];
        break;
    }
    case 6:
        out[0] = color[0]; out[1] = color[1]; out[2] = color[2];
        out[3] = color[3] * tex[3];
        break;
    case 7:
        memcpy(out, tex, sizeof tex);
        break;
    case 8: {
        /* ShaderPositionColor_uColor / ponto: u_color manda se setado
         * e nao ha cor por vertice no programa. */
        const Uniform *uc = uniform_cached(p, 4, "u_color");
        if (uc && uc->is_set &&
            attrib_loc_for(p, (const char *const[]){"a_color"}, 1, -1) < 0)
            memcpy(out, uc->v, sizeof color);
        else
            memcpy(out, color, sizeof color);
        break;
    }
    default:
        for (int i = 0; i < 4; i++)
            out[i] = tex[i] * color[i];
        break;
    }
}

static uint8_t stencil_apply(uint32_t op, uint8_t cur, uint32_t ref)
{
    switch (op) {
    case GL_ZERO: return 0;
    case GL_REPLACE: return (uint8_t)ref;
    case GL_INCR: return cur == 255 ? 255 : cur + 1;
    case GL_DECR: return cur == 0 ? 0 : cur - 1;
    case GL_INVERT: return (uint8_t)~cur;
    case GL_INCR_WRAP: return (uint8_t)(cur + 1);
    case GL_DECR_WRAP: return (uint8_t)(cur - 1);
    default: return cur;
    }
}

static void raster_triangle(const Program *p, const SVert v[3],
                            const Target *t, int front)
{
    float area = (v[1].x - v[0].x) * (v[2].y - v[0].y) -
                 (v[2].x - v[0].x) * (v[1].y - v[0].y);
    if (area == 0)
        return;
    if (S.cull) {
        int ccw = area < 0; /* y de tela p/ baixo: area<0 = CCW em GL */
        int is_front = S.front_face == GL_CCW ? ccw : !ccw;
        if ((S.cull_mode == GL_BACK && !is_front) ||
            (S.cull_mode == GL_FRONT && is_front) ||
            S.cull_mode == GL_FRONT_AND_BACK)
            return;
        front = is_front;
    }
    float minx = fminf(v[0].x, fminf(v[1].x, v[2].x));
    float maxx = fmaxf(v[0].x, fmaxf(v[1].x, v[2].x));
    float miny = fminf(v[0].y, fminf(v[1].y, v[2].y));
    float maxy = fmaxf(v[0].y, fmaxf(v[1].y, v[2].y));
    int x0 = (int)floorf(minx), x1 = (int)ceilf(maxx);
    int y0 = (int)floorf(miny), y1 = (int)ceilf(maxy);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    if (S.scissor_test) {
        int sx0 = S.scissor[0];
        int sy0 = t->h - (S.scissor[1] + S.scissor[3]);
        int sx1 = sx0 + S.scissor[2];
        int sy1 = sy0 + S.scissor[3];
        if (x0 < sx0) x0 = sx0;
        if (y0 < sy0) y0 = sy0;
        if (x1 > sx1) x1 = sx1;
        if (y1 > sy1) y1 = sy1;
    }
    /* LOD grosseiro: area do triangulo vs area em uv*textura. */
    float lod = 0;
    {
        Texture *tex0 = tex_by_id(S.bound_tex[0], 0);
        if (tex0 && tex0->w > 0) {
            float du = fabsf(v[1].uv[0] - v[0].uv[0]) * tex0->w;
            float dv = fabsf(v[1].uv[1] - v[0].uv[1]) * tex0->h;
            float dx = fabsf(v[1].x - v[0].x) + 1.0f;
            float ratio = (du + dv) / dx;
            if (ratio > 1.0f)
                lod = log2f(ratio);
        }
    }
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float w0 = ((v[1].x - px) * (v[2].y - py) -
                        (v[2].x - px) * (v[1].y - py)) / area;
            float w1 = ((v[2].x - px) * (v[0].y - py) -
                        (v[0].x - px) * (v[2].y - py)) / area;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0)
                continue;
            float inv_w = w0 * v[0].inv_w + w1 * v[1].inv_w +
                          w2 * v[2].inv_w;
            if (inv_w == 0)
                continue;
            float z = (w0 * v[0].z * v[0].inv_w +
                       w1 * v[1].z * v[1].inv_w +
                       w2 * v[2].z * v[2].inv_w) / inv_w;
            int idx = y * t->w + x;
            int main_fb = t->rgba == g_fb;
            /* stencil */
            uint32_t sfunc = front ? S.stencil_func : S.stencil_func_b;
            uint32_t sref = front ? S.stencil_ref : S.stencil_ref_b;
            uint32_t smask = front ? S.stencil_mask : S.stencil_mask_b;
            if (S.stencil_test && main_fb) {
                uint8_t cur = g_fb_stencil[idx];
                if (!compare_pass(sfunc, (float)(sref & smask),
                                  (float)(cur & smask))) {
                    uint32_t op = front ? S.stencil_fail : S.stencil_fail_b;
                    uint32_t wm = front ? S.stencil_wmask : S.stencil_wmask_b;
                    g_fb_stencil[idx] =
                        (uint8_t)((cur & ~wm) |
                                  (stencil_apply(op, cur, sref) & wm));
                    continue;
                }
            }
            if (S.depth_test && main_fb) {
                if (!compare_pass(S.depth_func, z, g_fb_depth[idx])) {
                    if (S.stencil_test) {
                        uint32_t op = front ? S.stencil_dpfail
                                            : S.stencil_dpfail_b;
                        uint32_t wm = front ? S.stencil_wmask
                                            : S.stencil_wmask_b;
                        uint8_t cur = g_fb_stencil[idx];
                        g_fb_stencil[idx] =
                            (uint8_t)((cur & ~wm) |
                                      (stencil_apply(op, cur, sref) & wm));
                    }
                    continue;
                }
            }
            float color[4], uv[2];
            for (int c = 0; c < 4; c++)
                color[c] = (w0 * v[0].color[c] * v[0].inv_w +
                            w1 * v[1].color[c] * v[1].inv_w +
                            w2 * v[2].color[c] * v[2].inv_w) / inv_w;
            for (int c = 0; c < 2; c++)
                uv[c] = (w0 * v[0].uv[c] * v[0].inv_w +
                         w1 * v[1].uv[c] * v[1].inv_w +
                         w2 * v[2].uv[c] * v[2].inv_w) / inv_w;
            float src[4];
            shade_fragment(p, color, uv, lod, src);
            if (src[3] < 0)
                continue; /* discard */
            if (main_fb) {
                if (S.depth_test && S.depth_mask)
                    g_fb_depth[idx] = z;
                if (S.stencil_test) {
                    uint32_t op = front ? S.stencil_dppass
                                        : S.stencil_dppass_b;
                    uint32_t wm = front ? S.stencil_wmask : S.stencil_wmask_b;
                    uint8_t cur = g_fb_stencil[idx];
                    g_fb_stencil[idx] =
                        (uint8_t)((cur & ~wm) |
                                  (stencil_apply(op, cur, sref) & wm));
                }
            }
            uint8_t *dstp = t->rgba + idx * 4;
            float dst[4] = {dstp[0] / 255.0f, dstp[1] / 255.0f,
                            dstp[2] / 255.0f, dstp[3] / 255.0f};
            float out[4];
            if (S.blend) {
                for (int c = 0; c < 4; c++) {
                    uint32_t sf = c < 3 ? S.blend_src_rgb : S.blend_src_a;
                    uint32_t df = c < 3 ? S.blend_dst_rgb : S.blend_dst_a;
                    uint32_t op = c < 3 ? S.blend_eq_rgb : S.blend_eq_a;
                    out[c] = blend_op(op, src[c] * blend_factor(sf, src, dst, c),
                                      dst[c] * blend_factor(df, src, dst, c));
                }
            } else {
                memcpy(out, src, sizeof out);
            }
            for (int c = 0; c < 4; c++)
                if (S.color_mask[c])
                    dstp[c] = (uint8_t)(clampf(out[c], 0, 1) * 255.0f + 0.5f);
        }
    }
    if (t->tex)
        t->tex->dirty = 1; g_tex_dirty_seq++;
}

/* ---------------- desenho: expansao p/ triangulos ---------------- */

static Vertex *g_tris;
static uint32_t g_tris_cap, g_tris_n;

static void tris_reserve(uint32_t want)
{
    if (want <= g_tris_cap)
        return;
    uint32_t nc = g_tris_cap ? g_tris_cap : 4096;
    while (nc < want)
        nc *= 2;
    Vertex *nv = (Vertex *)realloc(g_tris, nc * sizeof *nv);
    if (nv) {
        g_tris = nv;
        g_tris_cap = nc;
    }
}
static void tris_push(const Vertex *v)
{
    if (g_tris_n >= g_tris_cap) {
        tris_reserve(g_tris_n + 1);
        if (g_tris_n >= g_tris_cap)
            return;
    }
    g_tris[g_tris_n++] = *v;
}

/* Transforma posicao p/ clip space (CPU) e guarda cor/uv. */
static Vertex clip_vertex(const Program *p, uint32_t index, const float m[16])
{
    Vertex v;
    fetch_vertex(p, index, &v);
    float in[4] = {v.pos[0], v.pos[1], v.pos[2], v.pos[3]};
    for (int r = 0; r < 4; r++)
        v.pos[r] = m[r] * in[0] + m[4 + r] * in[1] + m[8 + r] * in[2] +
                   m[12 + r] * in[3];
    return v;
}

static void target_size(int *w, int *h)
{
    Target t = current_target();
    *w = t.w;
    *h = t.h;
}

/* Expande ponto/linha em quad (clip space), largura em pixels. */
static void push_quad_px(const Vertex *a, const Vertex *b, float width_px)
{
    int tw, th;
    target_size(&tw, &th);
    float aw = a->pos[3] ? a->pos[3] : 1.0f;
    float bw = b->pos[3] ? b->pos[3] : 1.0f;
    float ax = (a->pos[0] / aw * 0.5f + 0.5f) * tw;
    float ay = (a->pos[1] / aw * 0.5f + 0.5f) * th; /* y GL p/ cima */
    float bx = (b->pos[0] / bw * 0.5f + 0.5f) * tw;
    float by = (b->pos[1] / bw * 0.5f + 0.5f) * th;
    float dx = bx - ax, dy = by - ay;
    float len = sqrtf(dx * dx + dy * dy);
    float nx, ny;
    if (len < 0.001f) {
        nx = width_px * 0.5f;
        ny = 0;
        dx = 0;
        dy = width_px * 0.5f;
    } else {
        nx = -dy / len * width_px * 0.5f;
        ny = dx / len * width_px * 0.5f;
        dx = 0;
        dy = 0;
    }
    const Vertex *src[2] = {a, b};
    float cx[2] = {ax, bx}, cy[2] = {ay, by};
    float ws[2] = {aw, bw};
    Vertex quad[4];
    for (int i = 0; i < 2; i++) {
        for (int s = 0; s < 2; s++) {
            float sign = s ? 1.0f : -1.0f;
            float px = cx[i] + sign * nx + (len < 0.001f ? sign * dx : 0);
            float py = cy[i] + sign * ny + (len < 0.001f ? sign * dy : 0);
            quad[i * 2 + s] = *src[i];
            quad[i * 2 + s].pos[0] = (px / tw * 2.0f - 1.0f) * ws[i];
            quad[i * 2 + s].pos[1] = (py / th * 2.0f - 1.0f) * ws[i];
        }
    }
    tris_push(&quad[0]); tris_push(&quad[1]); tris_push(&quad[2]);
    tris_push(&quad[2]); tris_push(&quad[1]); tris_push(&quad[3]);
}

/* Fetch rapido: descritores resolvidos 1x por draw (base host, stride,
 * tipo) em vez de buf_by_id/guest_ok/byte-a-byte por vertice/atributo.
 * Cache por indice dentro do draw: quad indexado reusa 2 de 6 vertices,
 * strip/fan reusam os anteriores. Fallback p/ clip_vertex generico. */
typedef struct {
    const uint8_t *base; /* host: VBO data ou guest_ptr(ptr) */
    uint32_t stride;
    uint32_t limit;      /* bytes validos a partir de base; 0 = generico */
    int size;
    uint32_t type;
    int normalized;
    int enabled;
    float generic[4];
} FastAttrib;

static int fast_attrib_init(FastAttrib *fa, int loc)
{
    memset(fa, 0, sizeof *fa);
    fa->generic[3] = 1.0f;
    if (loc < 0 || loc >= MAX_ATTRIBS)
        return 0;
    const Attrib *at = &S.attribs[loc];
    fa->size = at->size < 1 ? 1 : at->size > 4 ? 4 : at->size;
    fa->type = at->type;
    fa->normalized = at->normalized;
    fa->enabled = at->enabled;
    memcpy(fa->generic, S.generic_attrib[loc], sizeof fa->generic);
    if (!at->enabled)
        return 1;
    int comp = at->type == GL_FLOAT || at->type == GL_FIXED ? 4
               : at->type == GL_UNSIGNED_SHORT || at->type == GL_SHORT ? 2
                                                                          : 1;
    fa->stride = at->stride ? (uint32_t)at->stride
                            : (uint32_t)(at->size * comp);
    if (at->buffer) {
        Buffer *b = buf_by_id(at->buffer, 0);
        if (!b || !b->data || at->ptr >= b->size)
            return 0;
        fa->base = b->data + at->ptr;
        fa->limit = b->size - at->ptr;
    } else {
        if (!guest_ok(at->ptr, (uint32_t)(at->size * comp)))
            return 0;
        fa->base = guest_ptr(at->ptr);
        fa->limit = 0x52000000u - at->ptr;
    }
    return 1;
}

static inline float rd_le_f32(const uint8_t *p)
{
    uint32_t u;
#if defined(__PPC__) || defined(__powerpc__)
    u = __builtin_bswap32(*(const uint32_t *)p); /* lwbrx se alinhado */
#else
    memcpy(&u, p, 4);
#endif
    return bits_f(u);
}

static inline void fast_fetch(const FastAttrib *fa, uint32_t index,
                              float out[4], const float dflt[4])
{
    out[0] = dflt[0]; out[1] = dflt[1]; out[2] = dflt[2]; out[3] = dflt[3];
    if (!fa->enabled) {
        out[0] = fa->generic[0]; out[1] = fa->generic[1];
        out[2] = fa->generic[2]; out[3] = fa->generic[3];
        return;
    }
    uint64_t off = (uint64_t)index * fa->stride;
    if (off >= fa->limit)
        return;
    const uint8_t *p = fa->base + off;
    int n = fa->size;
    switch (fa->type) {
    case GL_FLOAT:
        for (int i = 0; i < n; i++)
            out[i] = rd_le_f32(p + i * 4);
        break;
    case GL_UNSIGNED_BYTE:
        if (fa->normalized) {
            for (int i = 0; i < n; i++)
                out[i] = p[i] * (1.0f / 255.0f);
        } else {
            for (int i = 0; i < n; i++)
                out[i] = (float)p[i];
        }
        break;
    case GL_UNSIGNED_SHORT:
        for (int i = 0; i < n; i++) {
            uint32_t v = p[i * 2] | (p[i * 2 + 1] << 8);
            out[i] = fa->normalized ? v * (1.0f / 65535.0f) : (float)v;
        }
        break;
    default: {
        /* tipos raros: caminho generico por componente */
        for (int i = 0; i < n; i++) {
            if (fa->type == GL_FIXED) {
                uint32_t u = (uint32_t)p[i * 4] |
                             ((uint32_t)p[i * 4 + 1] << 8) |
                             ((uint32_t)p[i * 4 + 2] << 16) |
                             ((uint32_t)p[i * 4 + 3] << 24);
                out[i] = (int32_t)u / 65536.0f;
            }
            else if (fa->type == GL_BYTE)
                out[i] = fa->normalized
                             ? clampf((int8_t)p[i] / 127.0f, -1.0f, 1.0f)
                             : (float)(int8_t)p[i];
            else if (fa->type == GL_SHORT) {
                int32_t v = (int16_t)(p[i * 2] | (p[i * 2 + 1] << 8));
                out[i] = fa->normalized ? clampf(v / 32767.0f, -1.0f, 1.0f)
                                        : (float)v;
            }
        }
        break;
    }
    }
}

#define VCACHE_SIZE 1024
typedef struct {
    uint32_t index;
    uint32_t gen;
    Vertex v;
} VCacheEntry;
static VCacheEntry g_vcache[VCACHE_SIZE];
static uint32_t g_vcache_gen;

static void expand_draw(const Program *p, uint32_t mode,
                        const uint32_t *indices, uint32_t count)
{
    float m[16];
    prog_mvp(p, m);
    g_tris_n = 0;
    uint32_t want = mode == GL_POINTS ? count * 6
                    : mode == GL_LINES || mode == GL_LINE_STRIP ||
                              mode == GL_LINE_LOOP
                        ? count * 6
                        : count * 3;
    tris_reserve(want);
    Program *pc = (Program *)p;
    if (pc && pc->loc_pos == -2) {
        static const char *const pos_names[] = {"a_position", "inVert",
                                                "aVertex"};
        static const char *const col_names[] = {"a_color"};
        static const char *const uv_names[] = {"a_texCoord", "a_texcoord",
                                               "inUV0"};
        pc->loc_pos = attrib_loc_for(p, pos_names, 3, 0);
        pc->loc_col = attrib_loc_for(p, col_names, 1, 1);
        pc->loc_uv = attrib_loc_for(p, uv_names, 3, 2);
    }
    FastAttrib fa_pos, fa_col, fa_uv;
    int fast = fast_attrib_init(&fa_pos, pc ? pc->loc_pos : 0) &&
               fast_attrib_init(&fa_col, pc ? pc->loc_col : 1) &&
               fast_attrib_init(&fa_uv, pc ? pc->loc_uv : 2);
    static const float dpos[4] = {0, 0, 0, 1};
    static const float dcol[4] = {1, 1, 1, 1};
    static const float duv[4] = {0, 0, 0, 1};
    /* leve4: MVP afim 2D (ortho Cocos): 6 mults em vez de 16 */
    int affine2d = m[2]==0 && m[3]==0 && m[6]==0 && m[7]==0 &&
                   m[8]==0 && m[9]==0 && m[10]==0 && m[11]==0 &&
                   m[15]==1.0f;
    g_vcache_gen++;
    if (!g_vcache_gen) {
        memset(g_vcache, 0, sizeof g_vcache);
        g_vcache_gen = 1;
    }
    /* lambda manual via macro: vertice clipado com cache por indice */
#define CLIP_AT(idx_)                                                      \
    ({                                                                     \
        uint32_t _i = (idx_);                                              \
        Vertex _v;                                                         \
        VCacheEntry *_e =           \
            &g_vcache[(_i * 2654435761u >> 22) & (VCACHE_SIZE - 1)];       \
        if (_e->gen == g_vcache_gen && _e->index == _i) {                  \
            _v = _e->v;                                                    \
        } else {                                                           \
            if (fast) {                                                    \
                float _tmp[4];                                             \
                fast_fetch(&fa_pos, _i, _v.pos, dpos);                     \
                fast_fetch(&fa_col, _i, _v.color, dcol);                   \
                fast_fetch(&fa_uv, _i, _tmp, duv);                         \
                _v.uv[0] = _tmp[0];                                        \
                _v.uv[1] = _tmp[1];                                        \
                float _x=_v.pos[0], _y=_v.pos[1];                    \
                if (affine2d && _v.pos[3]==1.0f) {                 \
                    _v.pos[0]=m[0]*_x+m[4]*_y+m[12];                \
                    _v.pos[1]=m[1]*_x+m[5]*_y+m[13];                \
                    _v.pos[2]=m[14]; _v.pos[3]=1.0f;                \
                } else {                                            \
                    float _in[4]={_x,_y,_v.pos[2],_v.pos[3]};       \
                    for (int _r=0;_r<4;_r++)                        \
                        _v.pos[_r]=m[_r]*_in[0]+m[4+_r]*_in[1]+     \
                                   m[8+_r]*_in[2]+m[12+_r]*_in[3];  \
                }                                                   \
            } else {                                                       \
                _v = clip_vertex(p, _i, m);                                \
            }                                                              \
            _e->index = _i;                                                \
            _e->gen = g_vcache_gen;                                        \
            _e->v = _v;                                                    \
        }                                                                  \
        _v;                                                                \
    })
    if (mode == GL_TRIANGLES) {
        for (uint32_t i = 0; i + 2 < count; i += 3) {
            g_tris[g_tris_n++] = CLIP_AT(indices[i]);
            g_tris[g_tris_n++] = CLIP_AT(indices[i + 1]);
            g_tris[g_tris_n++] = CLIP_AT(indices[i + 2]);
        }
    } else if (mode == GL_TRIANGLE_STRIP) {
        for (uint32_t i = 0; i + 2 < count; i++) {
            Vertex a = CLIP_AT(indices[i]);
            Vertex b = CLIP_AT(indices[i + 1]);
            Vertex c = CLIP_AT(indices[i + 2]);
            if (i & 1) {
                g_tris[g_tris_n++] = b; g_tris[g_tris_n++] = a;
                g_tris[g_tris_n++] = c;
            } else {
                g_tris[g_tris_n++] = a; g_tris[g_tris_n++] = b;
                g_tris[g_tris_n++] = c;
            }
        }
    } else if (mode == GL_TRIANGLE_FAN) {
        if (count >= 3) {
            Vertex a = CLIP_AT(indices[0]);
            for (uint32_t i = 1; i + 1 < count; i++) {
                Vertex b = CLIP_AT(indices[i]);
                Vertex c = CLIP_AT(indices[i + 1]);
                g_tris[g_tris_n++] = a; g_tris[g_tris_n++] = b;
                g_tris[g_tris_n++] = c;
            }
        }
    } else if (mode == GL_POINTS) {
        const Uniform *ps = uniform_cached(p, 11, "u_pointSize");
        float size = ps && ps->is_set && ps->v[0] > 0 ? ps->v[0] : 1.0f;
        for (uint32_t i = 0; i < count; i++) {
            Vertex a = CLIP_AT(indices[i]);
            push_quad_px(&a, &a, size);
        }
    } else if (mode == GL_LINES || mode == GL_LINE_STRIP ||
               mode == GL_LINE_LOOP) {
        uint32_t pairs = mode == GL_LINES ? count / 2
                         : mode == GL_LINE_STRIP
                             ? (count ? count - 1 : 0)
                             : count;
        for (uint32_t i = 0; i < pairs; i++) {
            uint32_t i0 = mode == GL_LINES ? indices[i * 2] : indices[i];
            uint32_t i1 = mode == GL_LINES ? indices[i * 2 + 1]
                                           : indices[(i + 1) % count];
            Vertex a = CLIP_AT(i0);
            Vertex b = CLIP_AT(i1);
            push_quad_px(&a, &b, S.line_width > 0 ? S.line_width : 1.0f);
        }
    } else {
        glog("gl360: primitiva 0x%04X nao suportada", mode);
    }
#undef CLIP_AT
}

#if !defined(__XSDK__)
static uint32_t g_sw_frame;
static void draw_software(const Program *p)
{
    /* Host: GL360_RASTER_FROM=n pula o raster antes do frame n
     * (simulacao rapida; dump so precisa dos frames finais). */
    static long raster_from = -1;
    if (raster_from < 0) {
        const char *e = getenv("GL360_RASTER_FROM");
        raster_from = e ? atol(e) : 0;
    }
    if ((long)g_sw_frame < raster_from)
        return;
    Target t = current_target();
    if (!t.rgba)
        return;
    int is_fbo = S.fbo != 0;
    for (uint32_t i = 0; i + 2 < g_tris_n; i += 3) {
        SVert sv[3];
        int bad = 0;
        for (int k = 0; k < 3; k++) {
            const Vertex *v = &g_tris[i + k];
            float w = v->pos[3];
            if (w == 0) {
                bad = 1;
                break;
            }
            float nx = v->pos[0] / w, ny = v->pos[1] / w;
            float nz = v->pos[2] / w;
            sv[k].x = S.viewport[0] + (is_fbo ? 0 : g_view_offset) +
                      (nx + 1.0f) * 0.5f * S.viewport[2];
            float y_gl = S.viewport[1] + (ny + 1.0f) * 0.5f * S.viewport[3];
            sv[k].y = is_fbo ? y_gl : t.h - y_gl;
            float d = (nz + 1.0f) * 0.5f;
            sv[k].z = S.depth_range[0] +
                      d * (S.depth_range[1] - S.depth_range[0]);
            sv[k].inv_w = 1.0f / w;
            memcpy(sv[k].color, v->color, sizeof sv[k].color);
            sv[k].uv[0] = v->uv[0];
            sv[k].uv[1] = v->uv[1];
        }
        if (!bad)
            raster_triangle(p, sv, &t, 1);
    }
}
#endif /* !__XSDK__ */

/* ---------------- backend Xbox 360 (Xenos via xsdk) ---------------- */

#if defined(__XSDK__)
static int g_xb_ready;
static uint32_t g_xb_w = FB_W, g_xb_h = FB_H;
static XsdkShader g_xb_vs, g_xb_fs;
static int g_xb_shaders_ok;
static volatile uint32_t *g_xb_ring;
#define XB_RING_BYTES (12u * 1024u * 1024u)
#define XB_SEG_BYTES (XB_RING_BYTES / 4u)
static uint32_t g_xb_seg, g_xb_off;
static uint32_t g_xb_fence[4];
static uint32_t g_xb_target_key; /* fbo+1, 0 = nenhum alvo valido */
static int g_xb_target_valid;
static Texture *g_xb_prev_fbo_tex;
static XsdkTexture g_xb_white;
static int g_xb_white_ok;

static uint32_t xb_blend_factor(uint32_t f)
{
    switch (f) {
    case GL_ZERO: return XSDK_BLEND_ZERO;
    case GL_ONE: return XSDK_BLEND_ONE;
    case GL_SRC_COLOR: return XSDK_BLEND_SRC_COLOR;
    case GL_ONE_MINUS_SRC_COLOR: return XSDK_BLEND_ONE_MINUS_SRC_COLOR;
    case GL_SRC_ALPHA: return XSDK_BLEND_SRC_ALPHA;
    case GL_ONE_MINUS_SRC_ALPHA: return XSDK_BLEND_ONE_MINUS_SRC_ALPHA;
    case GL_DST_COLOR: return XSDK_BLEND_DST_COLOR;
    case GL_ONE_MINUS_DST_COLOR: return XSDK_BLEND_ONE_MINUS_DST_COLOR;
    case GL_DST_ALPHA: return XSDK_BLEND_DST_ALPHA;
    case GL_ONE_MINUS_DST_ALPHA: return XSDK_BLEND_ONE_MINUS_DST_ALPHA;
    case GL_CONSTANT_COLOR: return XSDK_BLEND_CONSTANT_COLOR;
    case GL_ONE_MINUS_CONSTANT_COLOR:
        return XSDK_BLEND_ONE_MINUS_CONSTANT_COLOR;
    case GL_CONSTANT_ALPHA: return XSDK_BLEND_CONSTANT_ALPHA;
    case GL_ONE_MINUS_CONSTANT_ALPHA:
        return XSDK_BLEND_ONE_MINUS_CONSTANT_ALPHA;
    case GL_SRC_ALPHA_SATURATE: return XSDK_BLEND_SRC_ALPHA_SATURATE;
    default: return XSDK_BLEND_ONE;
    }
}
static uint32_t xb_blend_op(uint32_t op)
{
    switch (op) {
    case GL_FUNC_SUBTRACT: return XSDK_BLEND_OP_SUBTRACT;
    case GL_FUNC_REVERSE_SUBTRACT: return XSDK_BLEND_OP_REVERSE_SUBTRACT;
    case GL_MIN: return XSDK_BLEND_OP_MIN;
    case GL_MAX: return XSDK_BLEND_OP_MAX;
    default: return XSDK_BLEND_OP_ADD;
    }
}
static uint32_t xb_compare(uint32_t f)
{
    return f >= GL_NEVER && f <= GL_ALWAYS ? f - GL_NEVER
                                           : XSDK_COMPARE_ALWAYS;
}
static uint32_t xb_stencil_op(uint32_t op)
{
    switch (op) {
    case GL_ZERO: return XSDK_STENCIL_ZERO;
    case GL_REPLACE: return XSDK_STENCIL_REPLACE;
    case GL_INCR: return XSDK_STENCIL_INCREMENT_CLAMP;
    case GL_DECR: return XSDK_STENCIL_DECREMENT_CLAMP;
    case GL_INVERT: return XSDK_STENCIL_INVERT;
    case GL_INCR_WRAP: return XSDK_STENCIL_INCREMENT_WRAP;
    case GL_DECR_WRAP: return XSDK_STENCIL_DECREMENT_WRAP;
    default: return XSDK_STENCIL_KEEP;
    }
}

static int xb_init_shaders(void)
{
    if (g_xb_shaders_ok)
        return 1;
    NTSTATUS st = xsdk_shader_load(&g_xb_vs, gl360_vert.container,
                                   gl360_vert.container_bytes);
    if (NT_SUCCESS(st))
        st = xsdk_shader_load(&g_xb_fs, gl360_frag.container,
                              gl360_frag.container_bytes);
    if (NT_SUCCESS(st)) {
        static const XsdkVertexElement layout[] = {
            {.usage = XSDK_USAGE_POSITION, .format = XSDK_VERTEX_FLOAT4,
             .offset_bytes = 0},
            {.usage = XSDK_USAGE_COLOR, .format = XSDK_VERTEX_FLOAT4,
             .offset_bytes = 16},
            {.usage = XSDK_USAGE_TEXCOORD, .format = XSDK_VERTEX_FLOAT2,
             .offset_bytes = 32},
        };
        st = xsdk_shader_set_vertex_layout(
            &g_xb_vs, layout, 3, (const uint32_t[]){sizeof(Vertex)});
    }
    if (!NT_SUCCESS(st)) {
        glog("gl360: shaders genericos nao carregaram: 0x%08X",
             (unsigned)st);
        return 0;
    }
    g_xb_ring = xsdk_gpu_alloc(XB_RING_BYTES);
    if (!g_xb_ring) {
        glog("gl360: xsdk_gpu_alloc do anel de vertices falhou");
        return 0;
    }
    if (NT_SUCCESS(xsdk_texture_create(&g_xb_white, XSDK_FORMAT_R8G8B8A8,
                                       1, 1, 1, true))) {
        static const uint8_t white[4] = {255, 255, 255, 255};
        xsdk_texture_upload(&g_xb_white, 0, white, 4);
        xsdk_gpu_invalidate(g_xb_white.address, g_xb_white.size_bytes);
        g_xb_white_ok = 1;
    }
    g_xb_shaders_ok = 1;
    glog("gl360: backend Xenos pronto (shaders genericos, anel %u KiB)",
         XB_RING_BYTES / 1024);
    return 1;
}

static void xb_upload_texture(Texture *t)
{
    if (!t || !t->rgba[0] || !t->dirty)
        return;
    int levels = t->levels > 0 ? t->levels : 1;
    int want_mip = t->min_filter >= GL_NEAREST_MIPMAP_NEAREST;
    if (!want_mip)
        levels = 1;
    if (t->gpu_ok && (t->gpu.width != (uint32_t)t->w ||
                      t->gpu.height != (uint32_t)t->h ||
                      t->gpu_levels != levels)) {
        xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
        xsdk_texture_free(&t->gpu);
        t->gpu_ok = 0;
    }
    if (!t->gpu_ok) {
        NTSTATUS st = xsdk_texture_create(&t->gpu, XSDK_FORMAT_R8G8B8A8,
                                          (uint32_t)t->w, (uint32_t)t->h,
                                          (uint32_t)levels, true);
        if (!NT_SUCCESS(st) && levels > 1) {
            levels = 1;
            st = xsdk_texture_create(&t->gpu, XSDK_FORMAT_R8G8B8A8,
                                     (uint32_t)t->w, (uint32_t)t->h, 1,
                                     true);
        }
        if (!NT_SUCCESS(st)) {
            st = xsdk_texture_create(&t->gpu, XSDK_FORMAT_R8G8B8A8,
                                     (uint32_t)t->w, (uint32_t)t->h, 1,
                                     false);
            levels = 1;
        }
        if (!NT_SUCCESS(st)) {
            glog("gl360: textura %u %dx%d nao criou na GPU: 0x%08X",
                 t->id, t->w, t->h, (unsigned)st);
            t->dirty = 0;
            return;
        }
        t->gpu_ok = 1;
        t->gpu_levels = levels;
    }
    for (int l = 0; l < levels && l < t->levels; l++)
        if (t->rgba[l])
            xsdk_texture_upload(&t->gpu, (uint32_t)l, t->rgba[l],
                                (uint32_t)t->lw[l] * 4u);
    xsdk_gpu_invalidate(t->gpu.address, t->gpu.size_bytes);
    t->dirty = 0;
}

static void xb_bind_texture_slot(uint32_t slot, Texture *t)
{
    XsdkSampler sampler;
    memset(&sampler, 0, sizeof sampler);
    sampler.mag_filter = XSDK_FILTER_LINEAR;
    sampler.min_filter = XSDK_FILTER_LINEAR;
    sampler.mip_filter = XSDK_FILTER_LINEAR;
    sampler.address_u = XSDK_ADDRESS_CLAMP;
    sampler.address_v = XSDK_ADDRESS_CLAMP;
    sampler.max_anisotropy = 4;
    const XsdkTexture *gpu = g_xb_white_ok ? &g_xb_white : NULL;
    if (t && t->rgba[0]) {
        xb_upload_texture(t);
        if (t->gpu_ok)
            gpu = &t->gpu;
        sampler.mag_filter = t->mag_filter == GL_NEAREST
                                 ? XSDK_FILTER_POINT : XSDK_FILTER_LINEAR;
        sampler.min_filter =
            t->min_filter == GL_NEAREST ||
                    t->min_filter == GL_NEAREST_MIPMAP_NEAREST ||
                    t->min_filter == GL_NEAREST_MIPMAP_LINEAR
                ? XSDK_FILTER_POINT
                : XSDK_FILTER_LINEAR;
        sampler.mip_filter =
            t->min_filter == GL_NEAREST_MIPMAP_LINEAR ||
                    t->min_filter == GL_LINEAR_MIPMAP_LINEAR
                ? XSDK_FILTER_LINEAR
                : XSDK_FILTER_POINT;
        sampler.address_u = t->wrap_s == GL_REPEAT ? XSDK_ADDRESS_WRAP
                            : t->wrap_s == GL_MIRRORED_REPEAT
                                ? XSDK_ADDRESS_MIRROR
                                : XSDK_ADDRESS_CLAMP;
        sampler.address_v = t->wrap_t == GL_REPEAT ? XSDK_ADDRESS_WRAP
                            : t->wrap_t == GL_MIRRORED_REPEAT
                                ? XSDK_ADDRESS_MIRROR
                                : XSDK_ADDRESS_CLAMP;
        sampler.level_count = (uint32_t)(t->gpu_levels > 0
                                             ? t->gpu_levels : 1);
    }
    if (!gpu)
        return;
    XsdkSamplerState state;
    xsdk_texture_sampler_state(&state, &sampler);
    xsdk_gpu_set_texture(slot, gpu, &state);
}

/* Sobe vertices p/ o anel e devolve o endereco GPU. */
static uint32_t xb_upload_vertices(const Vertex *verts, uint32_t count)
{
    uint32_t bytes = count * (uint32_t)sizeof(Vertex);
    if (bytes > XB_SEG_BYTES) {
        glog("gl360: draw de %u vertices maior que o segmento; cortando",
             count);
        bytes = XB_SEG_BYTES;
        count = bytes / (uint32_t)sizeof(Vertex);
    }
    if (g_xb_off + bytes > XB_SEG_BYTES) {
        /* Sem espaco no segmento: espera a GPU e recomeca nele. */
        xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
        g_xb_off = 0;
    }
    volatile uint32_t *dst =
        g_xb_ring + (g_xb_seg * XB_SEG_BYTES + g_xb_off) / 4;
    memcpy((void *)dst, verts, bytes);
    uint32_t addr = xsdk_gpu_address(dst);
    xsdk_gpu_invalidate(addr, bytes);
    g_xb_off += (bytes + 63u) & ~63u;
    return addr;
}

/* Cache de estado GPU por grupo: xb_apply_state custava ~15 chamadas
 * xsdk por draw mesmo quando so u_color/textura mudavam (menu v1.0:
 * 28200 applies/300 frames). Snapshot de tudo que ele programa;
 * cada grupo so reprograma se o seu pedaco mudou. Invalida a cada
 * swap e a cada troca de alvo (gen). */
typedef struct {
    int valid;
    uint32_t gen; /* troca de alvo (FBO/present) invalida tudo */
    int tw, th, is_fbo;
    int mode, premult;
    float ucolor[4];
    float alpha_value;
    uint32_t tex0_id, tex1_id;
    int tex0_rendered_fbo;
    uint32_t tex0_min, tex0_mag, tex0_ws, tex0_wt;
    uint32_t tex1_min, tex1_mag, tex1_ws, tex1_wt;
    int viewport[4], scissor[4], scissor_test;
    int blend, depth_test, stencil_test, cull;
    uint32_t blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a;
    uint32_t blend_eq_rgb, blend_eq_a;
    float blend_color[4];
    uint32_t depth_func;
    int depth_mask;
    uint32_t stencil_func, stencil_ref, stencil_mask;
    uint32_t stencil_fail, stencil_dpfail, stencil_dppass;
    uint32_t stencil_func_b, stencil_ref_b, stencil_mask_b;
    uint32_t stencil_fail_b, stencil_dpfail_b, stencil_dppass_b;
    uint32_t stencil_wmask, stencil_wmask_b;
    uint32_t cull_mode, front_face;
    int color_mask[4];
    float depth_range[2];
} XbStateKey;
static XbStateKey g_xb_state_key;
static uint32_t g_xb_state_gen;

static void xb_build_key(const Program *p, int tw, int th, int is_fbo,
                         XbStateKey *key_out, Texture **tex0_out,
                         Texture **tex1_out)
{
    const Uniform *uc = uniform_cached(p, 4, "u_color");
    if (!uc)
        uc = uniform_cached(p, 5, "inColour");
    const Uniform *av = uniform_cached(p, 6, "CC_alpha_value");
    const Uniform *sampler_u = uniform_cached(p, 7, "CC_Texture0");
    int unit0 = sampler_u && sampler_u->is_set ? sampler_u->iv[0] : 0;
    if (unit0 < 0 || unit0 >= MAX_UNITS)
        unit0 = 0;
    Texture *tex0 = g_video_drawing ? &g_video_tex
                                    : tex_by_id(S.bound_tex[unit0], 0);
    const Uniform *mu = uniform_cached(p, 10, "u_mask");
    int unit1 = mu && mu->is_set ? mu->iv[0] : 1;
    if (unit1 < 0 || unit1 >= MAX_UNITS)
        unit1 = 1;
    Texture *tex1 = tex_by_id(S.bound_tex[unit1], 0);

    XbStateKey key;
    memset(&key, 0, sizeof key);
    key.valid = 1;
    key.tw = tw; key.th = th; key.is_fbo = is_fbo;
    key.mode = p ? p->mode : 0;
    key.premult = p && p->premult ? 1 : 0;
    key.ucolor[0] = key.ucolor[1] = key.ucolor[2] = key.ucolor[3] = 1;
    if (uc && uc->is_set)
        memcpy(key.ucolor, uc->v, sizeof key.ucolor);
    key.alpha_value = av && av->is_set ? av->v[0] : 0.0f;
    key.tex0_id = tex0 ? tex0->id : 0;
    key.tex1_id = tex1 ? tex1->id : 0;
    key.tex0_rendered_fbo = tex0 && tex0->rendered_fbo ? 1 : 0;
    if (tex0) {
        key.tex0_min = tex0->min_filter; key.tex0_mag = tex0->mag_filter;
        key.tex0_ws = tex0->wrap_s; key.tex0_wt = tex0->wrap_t;
    }
    if (tex1) {
        key.tex1_min = tex1->min_filter; key.tex1_mag = tex1->mag_filter;
        key.tex1_ws = tex1->wrap_s; key.tex1_wt = tex1->wrap_t;
    }
    memcpy(key.viewport, S.viewport, sizeof key.viewport);
    memcpy(key.scissor, S.scissor, sizeof key.scissor);
    key.scissor_test = S.scissor_test;
    key.blend = S.blend; key.depth_test = S.depth_test;
    key.stencil_test = S.stencil_test; key.cull = S.cull;
    key.blend_src_rgb = S.blend_src_rgb;
    key.blend_dst_rgb = S.blend_dst_rgb;
    key.blend_src_a = S.blend_src_a; key.blend_dst_a = S.blend_dst_a;
    key.blend_eq_rgb = S.blend_eq_rgb; key.blend_eq_a = S.blend_eq_a;
    memcpy(key.blend_color, S.blend_color, sizeof key.blend_color);
    key.depth_func = S.depth_func; key.depth_mask = S.depth_mask;
    key.stencil_func = S.stencil_func; key.stencil_ref = S.stencil_ref;
    key.stencil_mask = S.stencil_mask; key.stencil_fail = S.stencil_fail;
    key.stencil_dpfail = S.stencil_dpfail;
    key.stencil_dppass = S.stencil_dppass;
    key.stencil_func_b = S.stencil_func_b;
    key.stencil_ref_b = S.stencil_ref_b;
    key.stencil_mask_b = S.stencil_mask_b;
    key.stencil_fail_b = S.stencil_fail_b;
    key.stencil_dpfail_b = S.stencil_dpfail_b;
    key.stencil_dppass_b = S.stencil_dppass_b;
    key.stencil_wmask = S.stencil_wmask;
    key.stencil_wmask_b = S.stencil_wmask_b;
    key.cull_mode = S.cull_mode; key.front_face = S.front_face;
    memcpy(key.color_mask, S.color_mask, sizeof key.color_mask);
    memcpy(key.depth_range, S.depth_range, sizeof key.depth_range);

    /* oficial1.1: estado irrelevante p/ o modo nao entra na key
     * (frag: tex1 so modo3; tex0 descartada modos2/8; u_color so
     * modo4; alpha so modo5) -- evita rebind/reprogramar a toa,
     * pixel identico. Na volta ao modo que usa, a key muda e
     * reprograma. */
    if (key.mode != 3) {
        key.tex1_id = 0;
        key.tex1_min = key.tex1_mag = key.tex1_ws = key.tex1_wt = 0;
    }
    if (key.mode == 2 || key.mode == 8) {
        key.tex0_id = 0;
        key.tex0_rendered_fbo = 0;
        key.tex0_min = key.tex0_mag = key.tex0_ws = key.tex0_wt = 0;
    }
    if (key.mode != 4)
        key.ucolor[0] = key.ucolor[1] = key.ucolor[2] = key.ucolor[3] = 1;
    if (key.mode != 5)
        key.alpha_value = 0.0f;
    key.gen = g_xb_state_gen;
    *key_out = key;
    *tex0_out = tex0;
    *tex1_out = tex1;
}

static void xb_apply_state_key(const XbStateKey *keyp, Texture *tex0,
                               Texture *tex1, int tw, int th, int is_fbo)
{
    XbStateKey key = *keyp;
    int tex0_dirty = tex0 && tex0->dirty && tex0->rgba[0] &&
                     key.mode != 2 && key.mode != 8;
    int tex1_dirty = tex1 && tex1->dirty && tex1->rgba[0] &&
                     key.mode == 3;

    /* Cache POR GRUPO (lag v1.0: 28200 applies/300 frames no menu,
     * ~94/frame, cada um com ~15 chamadas xsdk mesmo quando so o
     * u_color ou a textura mudavam entre draws). Agora cada grupo so
     * e programado se o seu pedaco da key mudou; troca de alvo
     * (gen/tw/th/is_fbo) ou swap (valid=0) forca todos. O estado
     * final programado e o mesmo do apply inteiro de antes. */
    const XbStateKey *pv = &g_xb_state_key;
    int full = !pv->valid || pv->gen != key.gen || pv->tw != tw ||
               pv->th != th || pv->is_fbo != is_fbo;
    int g_pixel = full || pv->mode != key.mode ||
                  pv->premult != key.premult ||
                  pv->alpha_value != key.alpha_value ||
                  pv->tex0_rendered_fbo != key.tex0_rendered_fbo ||
                  memcmp(pv->ucolor, key.ucolor, sizeof key.ucolor) != 0;
    int g_tex0 = full || tex0_dirty || pv->tex0_id != key.tex0_id ||
                 pv->tex0_min != key.tex0_min ||
                 pv->tex0_mag != key.tex0_mag ||
                 pv->tex0_ws != key.tex0_ws || pv->tex0_wt != key.tex0_wt;
    int g_tex1 = full || tex1_dirty || pv->tex1_id != key.tex1_id ||
                 pv->tex1_min != key.tex1_min ||
                 pv->tex1_mag != key.tex1_mag ||
                 pv->tex1_ws != key.tex1_ws || pv->tex1_wt != key.tex1_wt;
    int g_view = full || pv->scissor_test != key.scissor_test ||
                 memcmp(pv->viewport, key.viewport,
                        sizeof key.viewport) != 0 ||
                 memcmp(pv->scissor, key.scissor, sizeof key.scissor) != 0 ||
                 memcmp(pv->depth_range, key.depth_range,
                        sizeof key.depth_range) != 0;
    int g_blend = full || pv->blend != key.blend ||
                  pv->blend_src_rgb != key.blend_src_rgb ||
                  pv->blend_dst_rgb != key.blend_dst_rgb ||
                  pv->blend_src_a != key.blend_src_a ||
                  pv->blend_dst_a != key.blend_dst_a ||
                  pv->blend_eq_rgb != key.blend_eq_rgb ||
                  pv->blend_eq_a != key.blend_eq_a ||
                  memcmp(pv->blend_color, key.blend_color,
                         sizeof key.blend_color) != 0 ||
                  memcmp(pv->color_mask, key.color_mask,
                         sizeof key.color_mask) != 0;
    int g_depth = full || pv->depth_test != key.depth_test ||
                  pv->depth_func != key.depth_func ||
                  pv->depth_mask != key.depth_mask ||
                  pv->stencil_test != key.stencil_test ||
                  pv->stencil_func != key.stencil_func ||
                  pv->stencil_ref != key.stencil_ref ||
                  pv->stencil_mask != key.stencil_mask ||
                  pv->stencil_fail != key.stencil_fail ||
                  pv->stencil_dpfail != key.stencil_dpfail ||
                  pv->stencil_dppass != key.stencil_dppass ||
                  pv->stencil_func_b != key.stencil_func_b ||
                  pv->stencil_ref_b != key.stencil_ref_b ||
                  pv->stencil_mask_b != key.stencil_mask_b ||
                  pv->stencil_fail_b != key.stencil_fail_b ||
                  pv->stencil_dpfail_b != key.stencil_dpfail_b ||
                  pv->stencil_dppass_b != key.stencil_dppass_b ||
                  pv->stencil_wmask != key.stencil_wmask ||
                  pv->stencil_wmask_b != key.stencil_wmask_b;
    int g_raster = full || pv->cull != key.cull ||
                   pv->cull_mode != key.cull_mode ||
                   pv->front_face != key.front_face;
    int groups = (full ? 1 : 0) + g_pixel + g_tex0 + g_tex1 + g_view +
                 g_blend + g_depth + g_raster;
    g_xb_state_key = key;
    if (!groups) {
        gl360_stat_state_skips++;
        return;
    }
    gl360_stat_state_applies++;
    gl360_stat_state_groups += (uint32_t)groups;

    if (full) {
        xsdk_gpu_set_shaders(&g_xb_vs, &g_xb_fs);
        xsdk_built_shader_set_literals(&gl360_vert);
        xsdk_built_shader_set_literals(&gl360_frag);
        static const float ident[16] = {1,0,0,0, 0,1,0,0,
                                        0,0,1,0, 0,0,0,1};
        xsdk_gpu_set_vertex_constants(GL360_VERT_PUSH, ident,
                                      GL360_VERT_PUSH_REGISTERS);
    }
    if (g_pixel) {
        float params[4] = {(float)key.mode, key.alpha_value,
                           (float)key.premult,
                           (float)key.tex0_rendered_fbo};
        float push[8];
        memcpy(push, key.ucolor, 16);
        memcpy(push + 4, params, 16);
        xsdk_gpu_set_pixel_constants(GL360_FRAG_PUSH, push,
                                     GL360_FRAG_PUSH_REGISTERS);
    }
    if (g_tex0)
        xb_bind_texture_slot(0, tex0);
    if (g_tex1)
        xb_bind_texture_slot(1, tex1);
    if (g_view) {
        float vy = is_fbo ? (float)S.viewport[1]
                          : (float)(th - (S.viewport[1] + S.viewport[3]));
        (void)tw;
        xsdk_gpu_set_viewport((float)S.viewport[0], vy,
                              (float)S.viewport[2], (float)S.viewport[3],
                              S.depth_range[0], S.depth_range[1]);
        if (S.scissor_test) {
            int sy = is_fbo ? S.scissor[1]
                            : th - (S.scissor[1] + S.scissor[3]);
            xsdk_gpu_set_scissor(
                (uint32_t)(S.scissor[0] < 0 ? 0 : S.scissor[0]),
                (uint32_t)(sy < 0 ? 0 : sy), (uint32_t)S.scissor[2],
                (uint32_t)S.scissor[3]);
        } else {
            xsdk_gpu_set_scissor(0, 0, (uint32_t)tw, (uint32_t)th);
        }
    }
    if (g_blend) {
        XsdkBlend blend;
        memset(&blend, 0, sizeof blend);
        if (S.blend) {
            blend.color_source = xb_blend_factor(S.blend_src_rgb);
            blend.color_dest = xb_blend_factor(S.blend_dst_rgb);
            blend.color_op = xb_blend_op(S.blend_eq_rgb);
            blend.alpha_source = xb_blend_factor(S.blend_src_a);
            blend.alpha_dest = xb_blend_factor(S.blend_dst_a);
            blend.alpha_op = xb_blend_op(S.blend_eq_a);
        } else {
            blend.color_source = XSDK_BLEND_ONE;
            blend.color_dest = XSDK_BLEND_ZERO;
            blend.alpha_source = XSDK_BLEND_ONE;
            blend.alpha_dest = XSDK_BLEND_ZERO;
        }
        blend.write_mask = (S.color_mask[0] ? XSDK_WRITE_RED : 0) |
                           (S.color_mask[1] ? XSDK_WRITE_GREEN : 0) |
                           (S.color_mask[2] ? XSDK_WRITE_BLUE : 0) |
                           (S.color_mask[3] ? XSDK_WRITE_ALPHA : 0);
        XsdkBlendState bs;
        xsdk_gpu_blend_state(&bs, &blend);
        xsdk_gpu_set_blend(&bs);
        xsdk_gpu_set_blend_constants(S.blend_color);
    }
    if (g_depth) {
        XsdkDepthStencil ds;
        memset(&ds, 0, sizeof ds);
        ds.depth_test = S.depth_test != 0;
        ds.depth_write = S.depth_mask != 0;
        ds.depth_compare = xb_compare(S.depth_func);
        ds.stencil_test = S.stencil_test != 0;
        ds.stencil_compare = xb_compare(S.stencil_func);
        ds.stencil_fail = xb_stencil_op(S.stencil_fail);
        ds.stencil_depth_fail = xb_stencil_op(S.stencil_dpfail);
        ds.stencil_pass = xb_stencil_op(S.stencil_dppass);
        ds.stencil_reference = (uint8_t)S.stencil_ref;
        ds.stencil_read_mask = (uint8_t)S.stencil_mask;
        ds.stencil_write_mask = (uint8_t)S.stencil_wmask;
        ds.two_sided = 1;
        ds.back.compare = xb_compare(S.stencil_func_b);
        ds.back.fail = xb_stencil_op(S.stencil_fail_b);
        ds.back.depth_fail = xb_stencil_op(S.stencil_dpfail_b);
        ds.back.pass = xb_stencil_op(S.stencil_dppass_b);
        ds.back.reference = (uint8_t)S.stencil_ref_b;
        ds.back.read_mask = (uint8_t)S.stencil_mask_b;
        ds.back.write_mask = (uint8_t)S.stencil_wmask_b;
        XsdkDepthStencilState dss;
        xsdk_gpu_depth_stencil_state(&dss, &ds);
        xsdk_gpu_set_depth_stencil(&dss);
    }
    if (g_raster) {
        XsdkRaster raster;
        memset(&raster, 0, sizeof raster);
        raster.cull = !S.cull ? XSDK_CULL_NONE
                      : S.cull_mode == GL_FRONT ? XSDK_CULL_FRONT
                                                : XSDK_CULL_BACK;
        raster.front_clockwise = S.front_face == GL_CCW;
        raster.fill = XSDK_FILL_SOLID;
        XsdkRasterState rs;
        xsdk_gpu_raster_state(&rs, &raster);
        xsdk_gpu_set_raster(&rs);
    }
}

/* oficial1.1 batching: draws consecutivos com a MESMA key de
 * estado fundem num submit so (mesma ordem/estado/blend =
 * pixel identico). Economiza por draw fundido: upload+invalidate
 * +set_vertices+draw e o padding de 64B. Flush em troca de key,
 * swap/present, troca de alvo, TexImage/Delete/ReadPixels/
 * Finish (gl360_handle) e preload de textura. */
#define XB_BATCH_MAX 65536u
static Vertex *g_xb_batch;
static uint32_t g_xb_batch_n;
static XbStateKey g_xb_batch_key;
static int g_xb_batch_valid;
static void xb_batch_flush(void)
{
    if (!g_xb_batch_valid || !g_xb_batch_n)
        return;
    uint32_t addr = xb_upload_vertices(g_xb_batch, g_xb_batch_n);
    xsdk_gpu_set_vertices(0, addr,
                          g_xb_batch_n * (uint32_t)sizeof(Vertex));
    xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, g_xb_batch_n);
    g_xb_batch_n = 0;
    g_xb_batch_valid = 0;
}
static void xb_draw_tris(const Program *p, const Vertex *verts,
                         uint32_t count)
{
    int tw, th;
    target_size(&tw, &th);
    XbStateKey key;
    Texture *tex0, *tex1;
    xb_build_key(p, tw, th, S.fbo != 0, &key, &tex0, &tex1);
    int tex_dirty = (tex0 && tex0->dirty && tex0->rgba[0] &&
                     key.mode != 2 && key.mode != 8) ||
                    (tex1 && tex1->dirty && tex1->rgba[0] &&
                     key.mode == 3);
    if (g_xb_batch_valid && !tex_dirty &&
        memcmp(&key, &g_xb_batch_key, sizeof key) == 0 &&
        g_xb_batch_n + count <= XB_BATCH_MAX) {
        memcpy(g_xb_batch + g_xb_batch_n, verts,
               count * sizeof(Vertex));
        g_xb_batch_n += count;
        return;
    }
    xb_batch_flush();
    xb_apply_state_key(&key, tex0, tex1, tw, th, S.fbo != 0);
    if (count > XB_BATCH_MAX) {
        uint32_t addr = xb_upload_vertices(verts, count);
        xsdk_gpu_set_vertices(0, addr, count * (uint32_t)sizeof(Vertex));
        xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, count);
        return;
    }
    if (!g_xb_batch)
        g_xb_batch = (Vertex *)malloc(XB_BATCH_MAX * sizeof(Vertex));
    if (!g_xb_batch) {
        uint32_t addr = xb_upload_vertices(verts, count);
        xsdk_gpu_set_vertices(0, addr, count * (uint32_t)sizeof(Vertex));
        xsdk_gpu_draw(XSDK_PRIMITIVE_TRIANGLE_LIST, count);
        return;
    }
    memcpy(g_xb_batch, verts, count * sizeof(Vertex));
    g_xb_batch_n = count;
    g_xb_batch_key = key;
    g_xb_batch_valid = 1;
}

/* Garante o alvo eDRAM do FBO/framebuffer atual; resolve o FBO
 * anterior e restaura o conteudo do novo quando preciso. */
static void xb_ensure_target(void)
{
    uint32_t key = S.fbo + 1;
    if (g_xb_target_valid && g_xb_target_key == key)
        return;
    xb_batch_flush();
    g_xb_state_gen++; /* resolve/set_target pode resetar estado GPU */
    if (g_xb_target_valid && g_xb_prev_fbo_tex) {
        Texture *t = g_xb_prev_fbo_tex;
        xb_upload_texture(t); /* garante gpu_ok/tamanho */
        if (t->gpu_ok) {
            xsdk_gpu_resolve_texture(&t->gpu, 0);
            t->rendered_fbo = 1;
            t->dirty = 0; /* conteudo agora esta na GPU */
        }
        g_xb_prev_fbo_tex = NULL;
        g_xb_target_valid = 0;
    }
    int tw, th;
    target_size(&tw, &th);
    xsdk_gpu_set_target((uint32_t)tw, (uint32_t)th);
    g_xb_target_valid = 1;
    g_xb_target_key = key;
    if (S.fbo) {
        Fbo *f = fbo_by_id(S.fbo, 0);
        Texture *t = f ? tex_by_id(f->color_tex, 0) : NULL;
        g_xb_prev_fbo_tex = t;
        if (t && t->rendered_fbo && t->gpu_ok) {
            /* Restaura o conteudo anterior desenhando a textura
             * inteira (uv invertido: resolve gravou linha 0 = topo
             * do desenho, GL espera v=0 = base). */
            int save_blend = S.blend, save_depth = S.depth_test;
            int save_scissor = S.scissor_test, save_cull = S.cull;
            int save_vp[4];
            memcpy(save_vp, S.viewport, sizeof save_vp);
            uint32_t save_tex = S.bound_tex[0];
            S.blend = 0; S.depth_test = 0; S.scissor_test = 0; S.cull = 0;
            S.viewport[0] = 0; S.viewport[1] = 0;
            S.viewport[2] = tw; S.viewport[3] = th;
            S.bound_tex[0] = t->id;
            static Program restore_prog;
            restore_prog.mode = 7;
            Vertex quad[6];
            const float xy[6][2] = {{-1,-1},{1,-1},{-1,1},
                                    {-1,1},{1,-1},{1,1}};
            const float uv[6][2] = {{0,1},{1,1},{0,0},
                                    {0,0},{1,1},{1,0}};
            for (int i = 0; i < 6; i++) {
                memset(&quad[i], 0, sizeof quad[i]);
                quad[i].pos[0] = xy[i][0];
                quad[i].pos[1] = xy[i][1];
                quad[i].pos[3] = 1;
                quad[i].color[0] = quad[i].color[1] = 1;
                quad[i].color[2] = quad[i].color[3] = 1;
                quad[i].uv[0] = uv[i][0];
                quad[i].uv[1] = uv[i][1];
            }
            /* params.w ligaria a inversao de novo; desliga marcando
             * temporariamente como nao-FBO. */
            t->rendered_fbo = 0;
            xb_draw_tris(&restore_prog, quad, 6);
            t->rendered_fbo = 1;
            S.blend = save_blend; S.depth_test = save_depth;
            S.scissor_test = save_scissor; S.cull = save_cull;
            memcpy(S.viewport, save_vp, sizeof save_vp);
            S.bound_tex[0] = save_tex;
        }
    }
}

static void xb_clear(uint32_t mask)
{
    xb_ensure_target();
    int tw, th;
    target_size(&tw, &th);
    int save_blend = S.blend, save_depth = S.depth_test;
    int save_stencil = S.stencil_test, save_cull = S.cull;
    int save_mask[4];
    memcpy(save_mask, S.color_mask, sizeof save_mask);
    uint32_t save_df = S.depth_func;
    int save_dm = S.depth_mask;
    S.blend = 0;
    S.cull = 0;
    if (mask & GL_COLOR_BUFFER_BIT) {
        /* mascara de cor do usuario continua valendo */
    } else {
        S.color_mask[0] = S.color_mask[1] = S.color_mask[2] =
            S.color_mask[3] = 0;
    }
    if (mask & GL_DEPTH_BUFFER_BIT) {
        S.depth_test = 1;
        S.depth_func = GL_ALWAYS;
        S.depth_mask = 1;
    } else {
        S.depth_test = 0;
        S.depth_mask = 0;
    }
    if (mask & GL_STENCIL_BUFFER_BIT) {
        S.stencil_test = 1;
        S.stencil_func = S.stencil_func_b = GL_ALWAYS;
        S.stencil_ref = S.stencil_ref_b = (uint32_t)S.clear_stencil;
        S.stencil_mask = S.stencil_mask_b = 0xFF;
        S.stencil_fail = S.stencil_dpfail = S.stencil_dppass = GL_REPLACE;
        S.stencil_fail_b = S.stencil_dpfail_b = S.stencil_dppass_b =
            GL_REPLACE;
    } else {
        S.stencil_test = 0;
    }
    static Program clear_prog;
    clear_prog.mode = 8;
    Vertex quad[6];
    const float xy[6][2] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};
    float z = S.clear_depth * 2.0f - 1.0f;
    for (int i = 0; i < 6; i++) {
        memset(&quad[i], 0, sizeof quad[i]);
        quad[i].pos[0] = xy[i][0];
        quad[i].pos[1] = xy[i][1];
        quad[i].pos[2] = z;
        quad[i].pos[3] = 1;
        memcpy(quad[i].color, S.clear_color, sizeof quad[i].color);
    }
    /* viewport inteiro p/ o clear (scissor continua se ligado) */
    int save_vp[4];
    memcpy(save_vp, S.viewport, sizeof save_vp);
    S.viewport[0] = 0; S.viewport[1] = 0;
    S.viewport[2] = tw; S.viewport[3] = th;
    xb_draw_tris(&clear_prog, quad, 6);
    memcpy(S.viewport, save_vp, sizeof save_vp);
    S.blend = save_blend; S.depth_test = save_depth;
    S.stencil_test = save_stencil; S.cull = save_cull;
    memcpy(S.color_mask, save_mask, sizeof save_mask);
    S.depth_func = save_df;
    S.depth_mask = save_dm;
}

static void draw_xbox(const Program *p)
{
    if (!g_xb_ready || !xb_init_shaders())
        return;
    /* leve7: draw inteiro fora da tela (cena acumulada da fase
     * pesada: 440 draws/fr) nao paga apply de estado + upload +
     * submit. Margem larga e so sem FBO; pos ja e clip/NDC. */
    if (!S.fbo && g_tris_n) {
        int ok = 1;
        /* oficial1.1: sem divisao por vertice -- lado de cada
         * vertice contra 1,25*w (w>0); culla so se todos fora do
         * mesmo lado, mesma decisao de antes. */
        int out_l = 1, out_r = 1, out_b = 1, out_t = 1;
        for (uint32_t i = 0; i < g_tris_n; i++) {
            float w = g_tris[i].pos[3];
            if (!(w > 0.0f)) { ok = 0; break; }
            float m = 1.25f * w;
            float x = g_tris[i].pos[0], y = g_tris[i].pos[1];
            if (x >= -m) out_l = 0;
            if (x <= m) out_r = 0;
            if (y >= -m) out_b = 0;
            if (y <= m) out_t = 0;
            if (!out_l && !out_r && !out_b && !out_t)
                break; /* intersecta: desenha */
        }
        if (ok && (out_l || out_r || out_b || out_t)) {
            gl360_stat_state_skips++;
            return;
        }
    }
    xb_ensure_target();
    if (g_tris_n) {
        if (!S.fbo && g_view_offset) {
            S.viewport[0] += g_view_offset;
            S.scissor[0] += g_view_offset;
            xb_draw_tris(p, g_tris, g_tris_n);
            S.viewport[0] -= g_view_offset;
            S.scissor[0] -= g_view_offset;
        } else
            xb_draw_tris(p, g_tris, g_tris_n);
    }
}

/* Retangulo em coords de tela (1280x720) como 2 triangulos NDC. */
static void xb_push_rect(Vertex *quad, int *n, int x0, int y0, int x1,
                         int y1, const float col[4])
{
    float bx0 = x0 * 2.0f / FB_W - 1.0f, bx1 = x1 * 2.0f / FB_W - 1.0f;
    float by0 = 1.0f - y0 * 2.0f / FB_H, by1 = 1.0f - y1 * 2.0f / FB_H;
    const float xy[6][2] = {{bx0,by1},{bx1,by1},{bx0,by0},
                            {bx0,by0},{bx1,by1},{bx1,by0}};
    for (int i = 0; i < 6; i++) {
        memset(&quad[*n], 0, sizeof quad[*n]);
        quad[*n].pos[0] = xy[i][0];
        quad[*n].pos[1] = xy[i][1];
        quad[*n].pos[3] = 1;
        memcpy(quad[*n].color, col, sizeof quad[*n].color);
        (*n)++;
    }
}

/* Overlay de FPS na GPU: fundo escuro translucido so atras do texto
 * + glifos brancos, mesmo mode 8/blend do credito. Texto muda por
 * frame, entao os quads sao regerados (poucas centenas de vertices,
 * 1 draw). visible=0 retorna antes de qualquer trabalho. */
static void xb_draw_fps_overlay(void)
{
    if (!g_fps_visible || !g_fps_len)
        return;
    static Program fps_prog;
    fps_prog.mode = 8;
    int save_blend = S.blend, save_depth = S.depth_test;
    int save_stencil = S.stencil_test, save_cull = S.cull;
    int save_scissor = S.scissor_test;
    uint32_t save_bsrc = S.blend_src_rgb, save_bdst = S.blend_dst_rgb;
    uint32_t save_bsrca = S.blend_src_a, save_bdsta = S.blend_dst_a;
    int save_mask[4];
    memcpy(save_mask, S.color_mask, sizeof save_mask);
    int save_vp[4];
    memcpy(save_vp, S.viewport, sizeof save_vp);
    S.blend = 1; S.depth_test = 0; S.stencil_test = 0;
    S.blend_src_rgb = S.blend_src_a = GL_SRC_ALPHA;
    S.blend_dst_rgb = S.blend_dst_a = GL_ONE_MINUS_SRC_ALPHA;
    S.cull = 0; S.scissor_test = 0;
    S.color_mask[0] = S.color_mask[1] = S.color_mask[2] =
        S.color_mask[3] = 1;
    S.viewport[0] = 0; S.viewport[1] = 0;
    S.viewport[2] = FB_W; S.viewport[3] = FB_H;
    static Vertex quad[6 * ((int)sizeof g_fps_text * 15 + 1)];
    int n = 0;
    const float bg[4] = {0.0f, 0.0f, 0.0f, 0.45f};
    const float fg[4] = {1.0f, 1.0f, 1.0f, 0.9f};
    xb_push_rect(quad, &n, FPS_X - FPS_PAD, FPS_Y - FPS_PAD,
                 FPS_X + FPS_W + FPS_PAD, FPS_Y + FPS_H + FPS_PAD, bg);
    for (int y = 0; y < FPS_H; y += FPS_SCALE)
        for (int x = 0; x < FPS_W; x += FPS_SCALE)
            if (bitmap_text_pixel(g_fps_text, g_fps_len, FPS_SCALE, x, y))
                xb_push_rect(quad, &n, FPS_X + x, FPS_Y + y,
                             FPS_X + x + FPS_SCALE, FPS_Y + y + FPS_SCALE,
                             fg);
    xb_draw_tris(&fps_prog, quad, (uint32_t)n);
    memcpy(S.viewport, save_vp, sizeof save_vp);
    S.blend_src_rgb = save_bsrc; S.blend_dst_rgb = save_bdst;
    S.blend_src_a = save_bsrca; S.blend_dst_a = save_bdsta;
    S.blend = save_blend; S.depth_test = save_depth;
    S.stencil_test = save_stencil; S.cull = save_cull;
    S.scissor_test = save_scissor;
    memcpy(S.color_mask, save_mask, sizeof save_mask);
}

static void xb_swap(void)
{
    if (!g_xb_ready || !xb_init_shaders())
        return;
    xb_batch_flush();
    if (S.fbo) {
        /* Swap com FBO ligado: resolve ele e volta p/ o principal. */
        uint32_t save = S.fbo;
        S.fbo = 0;
        xb_ensure_target();
        S.fbo = save;
        g_xb_target_valid = 0;
    }
    xb_ensure_target();
    if (g_frame_draws == 0)
        xb_clear(GL_COLOR_BUFFER_BIT);
    if (g_video_pending && g_video_rgba) {
        /* Cutscene fullscreen por cima do frame do jogo. */
        g_video_tex.w = g_video_w; g_video_tex.h = g_video_h;
        g_video_tex.levels = 1;
        g_video_tex.rgba[0] = g_video_rgba;
        g_video_tex.lw[0] = g_video_w; g_video_tex.lh[0] = g_video_h;
        g_video_tex.min_filter = g_video_tex.mag_filter = GL_LINEAR;
        g_video_tex.wrap_s = g_video_tex.wrap_t = GL_CLAMP_TO_EDGE;
        g_video_tex.dirty = 1;
        g_video_tex.rendered_fbo = 0;
        static Program video_prog;
        video_prog.mode = 7; /* so tex */
        int save_blend = S.blend, save_depth = S.depth_test;
        int save_stencil = S.stencil_test, save_cull = S.cull;
        int save_scissor = S.scissor_test;
        int save_mask[4];
        memcpy(save_mask, S.color_mask, sizeof save_mask);
        S.blend = 0; S.depth_test = 0; S.stencil_test = 0;
        S.cull = 0; S.scissor_test = 0;
        S.color_mask[0] = S.color_mask[1] = S.color_mask[2] =
            S.color_mask[3] = 1;
        int save_vp[4];
        memcpy(save_vp, S.viewport, sizeof save_vp);
        S.viewport[0] = 0; S.viewport[1] = 0;
        S.viewport[2] = FB_W; S.viewport[3] = FB_H;
        Vertex quad[6];
        const float xy[6][2] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};
        const float uv[6][2] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};
        for (int i = 0; i < 6; i++) {
            memset(&quad[i], 0, sizeof quad[i]);
            quad[i].pos[0] = xy[i][0]; quad[i].pos[1] = xy[i][1];
            quad[i].pos[3] = 1;
            quad[i].color[0] = quad[i].color[1] = quad[i].color[2] =
                quad[i].color[3] = 1;
            quad[i].uv[0] = uv[i][0]; quad[i].uv[1] = uv[i][1];
        }
        g_video_drawing = 1;
        xb_draw_tris(&video_prog, quad, 6);
        g_video_drawing = 0;
        g_video_pending = 0;
        memcpy(S.viewport, save_vp, sizeof save_vp);
        S.blend = save_blend; S.depth_test = save_depth;
        S.stencil_test = save_stencil; S.cull = save_cull;
        S.scissor_test = save_scissor;
        memcpy(S.color_mask, save_mask, sizeof save_mask);
    }
    if (g_cursor_visible) {
        /* Cursor por cima do frame: 3 passes de triangulos (contorno
         * escuro, azul do jogo, brilho), mesmo mode 8 do credito. */
        static Program cursor_prog;
        cursor_prog.mode = 8;
        int save_blend = S.blend, save_depth = S.depth_test;
        int save_stencil = S.stencil_test, save_cull = S.cull;
        int save_scissor = S.scissor_test;
        uint32_t save_bsrc = S.blend_src_rgb, save_bdst = S.blend_dst_rgb;
        uint32_t save_bsrca = S.blend_src_a, save_bdsta = S.blend_dst_a;
        int save_mask[4];
        memcpy(save_mask, S.color_mask, sizeof save_mask);
        int save_vp[4];
        memcpy(save_vp, S.viewport, sizeof save_vp);
        S.blend = 1; S.depth_test = 0; S.stencil_test = 0;
        S.blend_src_rgb = S.blend_src_a = GL_SRC_ALPHA;
        S.blend_dst_rgb = S.blend_dst_a = GL_ONE_MINUS_SRC_ALPHA;
        S.cull = 0; S.scissor_test = 0;
        S.color_mask[0] = S.color_mask[1] = S.color_mask[2] =
            S.color_mask[3] = 1;
        S.viewport[0] = 0; S.viewport[1] = 0;
        S.viewport[2] = FB_W; S.viewport[3] = FB_H;
        Vertex quad[27];
        int n = 0;
        const float cols[3][4] = {
            {0.02f, 0.08f, 0.25f, 0.95f},
            {0.10f, 0.55f, 1.00f, 0.95f},
            {0.75f, 0.92f, 1.00f, 0.90f}};
        for (int pass = 0; pass < 3; pass++) {
            float scale = pass == 0 ? 1.22f : pass == 1 ? 1.0f : 0.62f;
            if (g_cursor_pressed)
                scale *= 0.88f;
            float ox = g_cursor_x - (pass == 0 ? 3.0f : pass == 2 ? -2.0f : 0.0f);
            float oy = g_cursor_y - (pass == 0 ? 3.0f : pass == 2 ? -2.0f : 0.0f);
            for (int t = 0; t < 3; t++)
                for (int k = 0; k < 3; k++) {
                    float px = g_cursor_tri[t][k][0] * scale + ox;
                    float py = g_cursor_tri[t][k][1] * scale + oy;
                    memset(&quad[n], 0, sizeof quad[n]);
                    quad[n].pos[0] = px * 2.0f / FB_W - 1.0f;
                    quad[n].pos[1] = 1.0f - py * 2.0f / FB_H;
                    quad[n].pos[3] = 1;
                    memcpy(quad[n].color, cols[pass], sizeof cols[pass]);
                    n++;
                }
        }
        xb_draw_tris(&cursor_prog, quad, (uint32_t)n);
        memcpy(S.viewport, save_vp, sizeof save_vp);
        S.blend_src_rgb = save_bsrc; S.blend_dst_rgb = save_bdst;
        S.blend_src_a = save_bsrca; S.blend_dst_a = save_bdsta;
        S.blend = save_blend; S.depth_test = save_depth;
        S.stencil_test = save_stencil; S.cull = save_cull;
        S.scissor_test = save_scissor;
        memcpy(S.color_mask, save_mask, sizeof save_mask);
    }
    if (g_credit_visible) {
        /* Credito: quads dos pixels da fonte 3x5, sombra + branco
         * translucido, rodape esquerdo. Mesmo caminho mode 8 do foco. */
        static Program credit_prog;
        credit_prog.mode = 8;
        int save_blend = S.blend, save_depth = S.depth_test;
        int save_stencil = S.stencil_test, save_cull = S.cull;
        int save_scissor = S.scissor_test;
        uint32_t save_bsrc = S.blend_src_rgb, save_bdst = S.blend_dst_rgb;
        uint32_t save_bsrca = S.blend_src_a, save_bdsta = S.blend_dst_a;
        int save_mask[4];
        memcpy(save_mask, S.color_mask, sizeof save_mask);
        int save_vp[4];
        memcpy(save_vp, S.viewport, sizeof save_vp);
        S.blend = 1; S.depth_test = 0; S.stencil_test = 0;
        S.blend_src_rgb = S.blend_src_a = GL_SRC_ALPHA;
        S.blend_dst_rgb = S.blend_dst_a = GL_ONE_MINUS_SRC_ALPHA;
        S.cull = 0; S.scissor_test = 0;
        S.color_mask[0] = S.color_mask[1] = S.color_mask[2] =
            S.color_mask[3] = 1;
        S.viewport[0] = 0; S.viewport[1] = 0;
        S.viewport[2] = FB_W; S.viewport[3] = FB_H;
        int ox = 24, oy = FB_H - 5 * CREDIT_SCALE - 18;
        /* Quads do credito sao constantes: gerar 1x (antes regenerava
         * os 2 passes a cada swap no present). */
        static Vertex quad[2][6 * 39 * 15];
        static int quad_n[2] = {-1, -1};
        for (int pass = 0; pass < 2; pass++) {
            if (quad_n[pass] >= 0) {
                if (quad_n[pass])
                    xb_draw_tris(&credit_prog, quad[pass], quad_n[pass]);
                continue;
            }
            float col[4] = {pass ? 1.0f : 0.0f, pass ? 1.0f : 0.0f,
                            pass ? 1.0f : 0.0f, pass ? 0.55f : 0.35f};
            int off = pass ? 0 : 1, n = 0;
            for (int y = 0; y < 5 * CREDIT_SCALE; y += CREDIT_SCALE)
                for (int x = 0; x < CREDIT_W; x += CREDIT_SCALE) {
                    if (!credit_pixel(ox + x, oy + y, ox, oy))
                        continue;
                    float bx0 = (ox + x + off) * 2.0f / FB_W - 1.0f;
                    float bx1 = (ox + x + off + CREDIT_SCALE) * 2.0f / FB_W - 1.0f;
                    float by0 = 1.0f - (oy + y + off) * 2.0f / FB_H;
                    float by1 = 1.0f - (oy + y + off + CREDIT_SCALE) * 2.0f / FB_H;
                    const float xy[6][2] = {{bx0,by1},{bx1,by1},{bx0,by0},
                                            {bx0,by0},{bx1,by1},{bx1,by0}};
                    for (int i = 0; i < 6; i++) {
                        memset(&quad[pass][n], 0, sizeof quad[pass][n]);
                        quad[pass][n].pos[0] = xy[i][0];
                        quad[pass][n].pos[1] = xy[i][1];
                        quad[pass][n].pos[3] = 1;
                        memcpy(quad[pass][n].color, col, sizeof col);
                        n++;
                    }
                }
            quad_n[pass] = n;
            if (n)
                xb_draw_tris(&credit_prog, quad[pass], n);
        }
        memcpy(S.viewport, save_vp, sizeof save_vp);
        S.blend_src_rgb = save_bsrc; S.blend_dst_rgb = save_bdst;
        S.blend_src_a = save_bsrca; S.blend_dst_a = save_bdsta;
        S.blend = save_blend; S.depth_test = save_depth;
        S.stencil_test = save_stencil; S.cull = save_cull;
        S.scissor_test = save_scissor;
        memcpy(S.color_mask, save_mask, sizeof save_mask);
    }
    xb_draw_fps_overlay(); /* por cima de tudo; custo zero se desligado */
    xb_batch_flush();
    uint32_t address;
    if (!NT_SUCCESS(xsdk_present_begin(&address, 5000))) {
        glog("gl360: xsdk_present_begin falhou");
        return;
    }
    uint32_t clear_argb =
        ((uint32_t)(clampf(S.clear_color[3], 0, 1) * 255.0f + 0.5f) << 24) |
        ((uint32_t)(clampf(S.clear_color[0], 0, 1) * 255.0f + 0.5f) << 16) |
        ((uint32_t)(clampf(S.clear_color[1], 0, 1) * 255.0f + 0.5f) << 8) |
        (uint32_t)(clampf(S.clear_color[2], 0, 1) * 255.0f + 0.5f);
    xsdk_gpu_resolve(address, g_xb_w, g_xb_h, clear_argb);
    g_xb_fence[g_xb_seg] = xsdk_gpu_fence();
    xsdk_present_end();
    g_xb_target_valid = 0;
    g_xb_state_key.valid = 0; /* present/resolve pode resetar estado */
    g_xb_seg = (g_xb_seg + 1) % 4;
    g_xb_off = 0;
    if (g_xb_fence[g_xb_seg])
        xsdk_gpu_wait(g_xb_fence[g_xb_seg], 1000);
}
#endif /* __XSDK__ */

/* ---------------- clear software / dump ---------------- */

#if !defined(__XSDK__)
static void clear_software(uint32_t mask)
{
    Target t = current_target();
    if (!t.rgba)
        return;
    int x0 = 0, y0 = 0, x1 = t.w, y1 = t.h;
    if (S.scissor_test) {
        x0 = S.scissor[0];
        y0 = S.fbo ? S.scissor[1] : t.h - (S.scissor[1] + S.scissor[3]);
        x1 = x0 + S.scissor[2];
        y1 = y0 + S.scissor[3];
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > t.w) x1 = t.w;
        if (y1 > t.h) y1 = t.h;
    }
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            int idx = y * t.w + x;
            if (mask & GL_COLOR_BUFFER_BIT) {
                uint8_t *p = t.rgba + idx * 4;
                for (int c = 0; c < 4; c++)
                    if (S.color_mask[c])
                        p[c] = (uint8_t)(clampf(S.clear_color[c], 0, 1) *
                                             255.0f +
                                         0.5f);
            }
            if (t.rgba == g_fb) {
                if ((mask & GL_DEPTH_BUFFER_BIT) && S.depth_mask)
                    g_fb_depth[idx] = S.clear_depth;
                if (mask & GL_STENCIL_BUFFER_BIT)
                    g_fb_stencil[idx] =
                        (uint8_t)((g_fb_stencil[idx] & ~S.stencil_wmask) |
                                  (S.clear_stencil & S.stencil_wmask));
            }
        }
    if (t.tex)
        t.tex->dirty = 1; g_tex_dirty_seq++;
}

static void dump_ppm(void)
{
    const char *path = getenv("GL360_DUMP");
    if (!path || !*path)
        return;
    static uint32_t frame_no;
    frame_no++;
    const char *only = getenv("GL360_DUMP_FRAME");
    if (only && *only && frame_no != (uint32_t)atoi(only))
        return;
    fb_ensure();
    if (g_video_pending && g_video_rgba) {
        for (int y = 0; y < FB_H; y++)
            for (int x = 0; x < FB_W; x++) {
                const uint8_t *px = g_video_rgba +
                    ((y * g_video_h / FB_H) * g_video_w +
                     x * g_video_w / FB_W) * 4;
                memcpy(g_fb + (y * FB_W + x) * 4, px, 4);
            }
        g_video_pending = 0;
    }
    if (g_cursor_visible) {
        const float cols[3][3] = {{0.02f,0.08f,0.25f},
                                  {0.10f,0.55f,1.00f},
                                  {0.75f,0.92f,1.00f}};
        for (int pass = 0; pass < 3; pass++)
            for (int y = g_cursor_y - 6; y < g_cursor_y + 52; y++)
                for (int x = g_cursor_x - 6; x < g_cursor_x + 36; x++) {
                    if (x < 0 || y < 0 || x >= FB_W || y >= FB_H ||
                        !cursor_pixel(x, y, pass))
                        continue;
                    uint8_t *px = g_fb + (y * FB_W + x) * 4;
                    for (int c = 0; c < 3; c++)
                        px[c] = (uint8_t)(px[c] * 0.05f +
                                          cols[pass][c] * 255.0f * 0.95f + 0.5f);
                }
    }
    if (g_credit_visible) {
        int ox = 24, oy = FB_H - 5 * CREDIT_SCALE - 18;
        for (int pass = 0; pass < 2; pass++) {
            int off = pass ? 0 : 1;
            float alpha = pass ? 0.55f : 0.35f;
            int v = pass ? 255 : 0;
            for (int y = 0; y < 5 * CREDIT_SCALE; y++)
                for (int x = 0; x < CREDIT_W; x++) {
                    if (!credit_pixel(ox + x, oy + y, ox, oy))
                        continue;
                    int px = ox + x + off, py = oy + y + off;
                    if (px < 0 || py < 0 || px >= FB_W || py >= FB_H)
                        continue;
                    uint8_t *p = g_fb + (py * FB_W + px) * 4;
                    for (int c = 0; c < 3; c++)
                        p[c] = (uint8_t)(p[c] * (1.0f - alpha) +
                                         v * alpha + 0.5f);
                }
        }
    }
    {
        /* Overlay de FPS no host: mesmo desenho do caminho GPU.
         * Sem chamada do integrador, GL360_FPS=60,57,23 (ou =1)
         * liga so p/ conferir o visual no dump. */
        static int env_checked;
        if (!env_checked) {
            env_checked = 1;
            const char *e = getenv("GL360_FPS");
            if (e && *e && !g_fps_set) {
                int now = 60, avg = 57, worst = 23;
                sscanf(e, "%d,%d,%d", &now, &avg, &worst);
                gl360_fps_overlay(1, now, avg, worst);
                g_fps_set = 0; /* env nao trava um setter futuro */
            }
        }
        if (g_fps_visible && g_fps_len) {
            for (int y = FPS_Y - FPS_PAD; y < FPS_Y + FPS_H + FPS_PAD; y++)
                for (int x = FPS_X - FPS_PAD;
                     x < FPS_X + FPS_W + FPS_PAD; x++) {
                    if (x < 0 || y < 0 || x >= FB_W || y >= FB_H)
                        continue;
                    uint8_t *p = g_fb + (y * FB_W + x) * 4;
                    for (int c = 0; c < 3; c++)
                        p[c] = (uint8_t)(p[c] * 0.55f + 0.5f);
                }
            for (int y = 0; y < FPS_H; y++)
                for (int x = 0; x < FPS_W; x++) {
                    if (!bitmap_text_pixel(g_fps_text, g_fps_len,
                                           FPS_SCALE, x, y))
                        continue;
                    int px = FPS_X + x, py = FPS_Y + y;
                    if (px < 0 || py < 0 || px >= FB_W || py >= FB_H)
                        continue;
                    uint8_t *p = g_fb + (py * FB_W + px) * 4;
                    for (int c = 0; c < 3; c++)
                        p[c] = (uint8_t)(p[c] * 0.1f + 255.0f * 0.9f + 0.5f);
                }
        }
    }
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    fprintf(f, "P6\n%d %d\n255\n", FB_W, FB_H);
    for (int i = 0; i < FB_W * FB_H; i++)
        fwrite(g_fb + i * 4, 1, 3, f);
    fclose(f);
}
#endif

/* ---------------- API publica ---------------- */

void gl360_init(gl360_log_fn log)
{
    g_log = log;
    state_reset();
    g_frame_draws = g_frame_verts = 0;
    gl360_stat_draws = gl360_stat_verts = gl360_stat_textures = 0;
#if !defined(__XSDK__)
    fb_ensure();
#endif
}

void gl360_xbox_ready(uint32_t width, uint32_t height)
{
#if defined(__XSDK__)
    g_xb_ready = 1;
    g_xb_w = width ? width : FB_W;
    g_xb_h = height ? height : FB_H;
    xb_init_shaders();
#else
    (void)width;
    (void)height;
#endif
}

#if defined(__XSDK__)
static uint64_t preload_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}
/* Maiores primeiro: sao as que viram engasgo se subirem no meio da
 * fase; as pequenas cabem em qualquer resto de orcamento. */
static int preload_cmp_area_desc(const void *pa, const void *pb)
{
    const Texture *a = *(Texture *const *)pa;
    const Texture *b = *(Texture *const *)pb;
    uint64_t aa = (uint64_t)(a->w > 0 ? a->w : 0) *
                  (uint64_t)(a->h > 0 ? a->h : 0);
    uint64_t bb = (uint64_t)(b->w > 0 ? b->w : 0) *
                  (uint64_t)(b->h > 0 ? b->h : 0);
    return aa < bb ? 1 : aa > bb ? -1 : 0;
}
#endif

int gl360_preload_textures_budget(int budget_ms)
{
#if defined(__XSDK__)
    if (!g_xb_ready || !xb_init_shaders())
        return 0;
    xb_batch_flush(); /* upload nao pode passar na frente do batch */
    static uint32_t seen_seq;
    static int seen_empty;
    if (seen_empty && seen_seq == g_tex_dirty_seq)
        return 0; /* nada novo dirty desde a ultima varredura vazia */
    static Texture *list[MAX_TEXTURES];
    int m = 0;
    for (int i = 0; i < MAX_TEXTURES; i++) {
        Texture *t = g_textures[i];
        if (t && t->dirty && t->rgba[0])
            list[m++] = t;
    }
    seen_seq = g_tex_dirty_seq;
    seen_empty = (m == 0);
    if (!m)
        return 0;
    qsort(list, (size_t)m, sizeof list[0], preload_cmp_area_desc);
    uint64_t t0 = preload_now_ms();
    int n = 0;
    for (int i = 0; i < m; i++) {
        /* Pelo menos 1 por chamada (progresso garantido mesmo com
         * budget_ms==0); depois, para ao estourar o orcamento. */
        if (n > 0 && budget_ms >= 0 &&
            preload_now_ms() - t0 >= (uint64_t)budget_ms)
            break;
        xb_upload_texture(list[i]);
        n++;
    }
    return n;
#else
    (void)budget_ms; /* host: sem GPU, nada a subir */
    return 0;
#endif
}

int gl360_preload_textures(void)
{
    return gl360_preload_textures_budget(-1); /* sem limite: todas */
}

void gl360_swap_buffers(void)
{
    gl360_stat_draws = g_frame_draws;
    gl360_stat_verts = g_frame_verts;
    gl360_stat_textures = g_tex_with_image;
#if defined(__XSDK__)
    xb_swap();
#else
    g_sw_frame++;
    dump_ppm();
    g_video_pending = 0;
#endif
    g_frame_draws = 0;
    g_frame_verts = 0;
}

static void do_draw(uint32_t mode, const uint32_t *indices, uint32_t count)
{
    Program *p = prog_by_id(S.program, 0);
    expand_draw(p, mode, indices, count);
    g_frame_draws++;
    g_frame_verts += g_tris_n;
    g_total_draws++;
#if defined(__XSDK__)
    draw_xbox(p);
#else
    /* GL360_SKIP_RASTER=1: mede CPU/dispatch sem o rasterizador
     * software do host (que nao existe no console). */
    static int skip_raster = -1;
    if (skip_raster < 0)
        skip_raster = getenv("GL360_SKIP_RASTER") != NULL;
    if (!skip_raster)
        draw_software(p);
#endif
}

#define EQ(s) (strcmp(name, (s)) == 0)

/* ---- handlers quentes extraidos p/ dispatch direto (lag v1.0) ----
 * Antes glUniform* (~270/fr no menu) varria ~22 strcmp e
 * glDrawArrays/Elements (~96/fr) ~55 strcmp na cadeia do
 * gl360_handle. O switch pela 3a letra agora chama estes direto;
 * a cadeia completa continua como fallback p/ o resto. */

static uint32_t handle_uniform(const char *name, const uint32_t *a)
{
    Program *p = prog_by_id(S.program, 0);
    Uniform *u = uniform_by_loc(p, (int32_t)a[0]);
    if (!u)
        return 0;
    u->is_set = 1;
    if (name[9] == 'M' && !strncmp(name, "glUniformMatrix", 15)) {
        int dim = name[15] - '0';
        int32_t count = (int32_t)a[1];
        int transpose = a[2] != 0;
        if (dim >= 2 && dim <= 4 && count >= 1 && guest_ok(a[3], 64)) {
            float tmp[16] = {0};
            for (int i = 0; i < dim * dim; i++)
                tmp[i] = bits_f(guest_rd32(a[3] + (uint32_t)i * 4));
            if (dim == 4) {
                if (transpose) {
                    for (int c = 0; c < 4; c++)
                        for (int r = 0; r < 4; r++)
                            u->v[c * 4 + r] = tmp[r * 4 + c];
                } else {
                    memcpy(u->v, tmp, sizeof tmp);
                }
            } else {
                memset(u->v, 0, sizeof u->v);
                u->v[0] = u->v[5] = u->v[10] = u->v[15] = 1;
                for (int c = 0; c < dim; c++)
                    for (int r = 0; r < dim; r++)
                        u->v[c * 4 + r] = transpose ? tmp[r * dim + c]
                                                    : tmp[c * dim + r];
            }
        }
        return 0;
    }
    int n = name[9] >= '1' && name[9] <= '4' ? name[9] - '0' : 1;
    if (name[10] && name[11] == 'v') { /* glUniformN{f,i}v */
        if (name[10] == 'i') {
            for (int i = 0; i < n && i < 4; i++) {
                u->iv[i] = (int32_t)guest_rd32(a[2] + (uint32_t)i * 4);
                u->v[i] = (float)u->iv[i];
            }
        } else if ((int32_t)a[1] >= 1 && guest_ok(a[2], (uint32_t)n * 4)) {
            for (int i = 0; i < n && i < 4; i++)
                u->v[i] = bits_f(guest_rd32(a[2] + (uint32_t)i * 4));
            if (n == 1)
                u->iv[0] = (int32_t)u->v[0];
        }
        return 0;
    }
    /* glUniformNf / glUniform1i / glUniform1ui (args em registradores) */
    if (name[10] == 'f') {
        u->v[0] = bits_f(a[1]);
        if (n > 1) u->v[1] = bits_f(a[2]);
        if (n > 2) u->v[2] = bits_f(a[3]);
        if (n > 3) u->v[3] = bits_f(a[4]);
    } else {
        u->iv[0] = (int32_t)a[1];
        u->v[0] = (float)(int32_t)a[1];
    }
    return 0;
}

static uint32_t draw_arrays_gl(const uint32_t *a)
{
    uint32_t first = a[1], count = a[2];
    if (count > 1000000u) {
        glog("gl360: DrawArrays count absurdo %u; ignorando", count);
        return 0;
    }
    static uint32_t *idx;
    static uint32_t idx_cap;
    if (count > idx_cap) {
        free(idx);
        idx_cap = count;
        idx = (uint32_t *)malloc(idx_cap * 4);
        if (!idx) { idx_cap = 0; return 0; }
    }
    for (uint32_t i = 0; i < count; i++)
        idx[i] = first + i;
    do_draw(a[0], idx, count);
    return 0;
}

static uint32_t draw_elements_gl(const uint32_t *a)
{
    uint32_t count = a[1], type = a[2], ptr = a[3];
    if (count > 1000000u) {
        glog("gl360: DrawElements count absurdo %u; ignorando", count);
        return 0;
    }
    static uint32_t *idx;
    static uint32_t idx_cap;
    if (count > idx_cap) {
        free(idx);
        idx_cap = count;
        idx = (uint32_t *)malloc(idx_cap * 4);
        if (!idx) { idx_cap = 0; return 0; }
    }
    Buffer *eb = buf_by_id(S.element_buffer, 0);
    /* Fonte resolvida 1x: antes guest_ok/RD16 por indice. */
    const uint8_t *src = NULL;
    uint32_t src_len = 0;
    if (eb && eb->data && ptr < eb->size) {
        src = eb->data + ptr;
        src_len = eb->size - ptr;
    } else if (guest_ok(ptr, 1)) {
        src = guest_ptr(ptr);
        src_len = 0x52000000u - ptr;
    }
    if (type == GL_UNSIGNED_BYTE) {
        for (uint32_t i = 0; i < count; i++)
            idx[i] = src && i < src_len
                         ? src[i]
                         : guest_ok(ptr + i, 1) ? guest_ptr(ptr)[i] : 0;
    } else if (type == GL_UNSIGNED_SHORT) {
        for (uint32_t i = 0; i < count; i++) {
            uint32_t o = i * 2;
            idx[i] = src && o + 1 < src_len
                         ? (uint32_t)(src[o] | (src[o + 1] << 8))
                         : guest_ok(ptr + o, 2) ? RD16(ptr + o) : 0;
        }
    } else {
        for (uint32_t i = 0; i < count; i++) {
            uint32_t o = i * 4;
            if (src && o + 3 < src_len) {
                const uint8_t *q = src + o;
                idx[i] = q[0] | (q[1] << 8) | ((uint32_t)q[2] << 16) |
                         ((uint32_t)q[3] << 24);
            } else {
                idx[i] = guest_rd32(ptr + o);
            }
        }
    }
    do_draw(a[0], idx, count);
    return 0;
}

static uint32_t buffer_data_gl(const char *name, const uint32_t *a)
{
    Buffer *b = buf_by_id(a[0] == GL_ARRAY_BUFFER ? S.array_buffer
                                                  : S.element_buffer,
                          1);
    if (b) {
        if (name[8] == 'D') { /* glBufferData (SubData: name[8]=='S') */
            uint32_t size = a[1];
            if (size > b->cap) {
                free(b->data);
                b->data = (uint8_t *)malloc(size ? size : 1);
                b->cap = b->data ? size : 0;
            }
            b->size = size;
            if (b->data && a[2] && guest_ok(a[2], size))
                memcpy(b->data, guest_ptr(a[2]), size);
            else if (b->data)
                memset(b->data, 0, size);
        } else {
            uint32_t off = a[1], size = a[2];
            if (b->data && off + size <= b->size && guest_ok(a[3], size))
                memcpy(b->data + off, guest_ptr(a[3]), size);
        }
    }
    return 0;
}

static uint32_t clear_gl(const uint32_t *a)
{
#if defined(__XSDK__)
    if (g_xb_ready && xb_init_shaders())
        xb_clear(a[0]);
#else
    static int skip_raster = -1;
    if (skip_raster < 0)
        skip_raster = getenv("GL360_SKIP_RASTER") != NULL;
    if (!skip_raster)
        clear_software(a[0]);
#endif
    return 0;
}

static uint32_t cap_enable_gl(int on, const uint32_t *a)
{
    switch (a[0]) {
    case GL_BLEND: S.blend = on; break;
    case GL_DEPTH_TEST: S.depth_test = on; break;
    case GL_STENCIL_TEST: S.stencil_test = on; break;
    case GL_SCISSOR_TEST: S.scissor_test = on; break;
    case GL_CULL_FACE: S.cull = on; break;
    default: break; /* dither etc.: sem efeito aqui */
    }
    return 0;
}

static uint32_t tex_parameter_gl(const char *name, const uint32_t *a)
{
    Texture *t = tex_by_id(S.bound_tex[S.active_unit], 1);
    if (t) {
        /* glTexParameter{i,f} / glTexParameter{i,f}v */
        uint32_t v = name[15] == 'v' ? guest_rd32(a[2]) : a[2];
        if (name[14] == 'f')
            v = (uint32_t)bits_f(v);
        if (a[1] == GL_TEXTURE_MIN_FILTER) t->min_filter = v;
        else if (a[1] == GL_TEXTURE_MAG_FILTER) t->mag_filter = v;
        else if (a[1] == GL_TEXTURE_WRAP_S) t->wrap_s = v;
        else if (a[1] == GL_TEXTURE_WRAP_T) t->wrap_t = v;
    }
    return 0;
}


uint32_t gl360_handle(const char *name, const uint32_t *a)
{
#if defined(__XSDK__)
    /* oficial1.1 batch: chamadas que mudam conteudo de textura/
     * leem framebuffer/sincronizam nao podem passar na frente
     * dos draws pendentes. */
    if (name[2] == 'T' || name[2] == 'C' || name[2] == 'D' ||
        name[2] == 'R' || name[2] == 'F') {
        if (!strcmp(name, "glTexImage2D") ||
            !strcmp(name, "glTexSubImage2D") ||
            !strcmp(name, "glCompressedTexImage2D") ||
            !strcmp(name, "glCompressedTexSubImage2D") ||
            !strcmp(name, "glCopyTexImage2D") ||
            !strcmp(name, "glCopyTexSubImage2D") ||
            !strcmp(name, "glDeleteTextures") ||
            !strcmp(name, "glReadPixels") ||
            !strcmp(name, "glFinish") || !strcmp(name, "glFlush"))
            xb_batch_flush();
    }
#endif
    /* Caminho quente (perfil do console v1.0, menu: VertexAttribPointer
     * ~287/fr, UniformMatrix4fv ~168, BindBuffer ~112, Uniform4f ~102,
     * BindTexture ~90, Draw* ~96): despacha pela 3a letra com no
     * maximo 2-3 strcmp, sem varrer a cadeia completa (~55 strcmp p/
     * um Draw). O que nao casar aqui cai na cadeia de baixo, intacta. */
    switch (name[2]) {
    case 'V':
        if (EQ("glVertexAttribPointer")) {
            int loc = (int)a[0];
            if (loc >= 0 && loc < MAX_ATTRIBS) {
                Attrib *at = &S.attribs[loc];
                at->size = (int32_t)a[1];
                at->type = a[2];
                at->normalized = a[3] != 0;
                at->stride = (int32_t)a[4];
                at->ptr = a[5];
                at->buffer = S.array_buffer;
            }
            return 0;
        }
        if (EQ("glViewport")) {
            S.viewport[0] = (int32_t)a[0]; S.viewport[1] = (int32_t)a[1];
            S.viewport[2] = (int32_t)a[2]; S.viewport[3] = (int32_t)a[3];
            return 0;
        }
        break;
    case 'B':
        if (EQ("glBindBuffer")) {
            if (a[0] == GL_ARRAY_BUFFER)
                S.array_buffer = a[1];
            else if (a[0] == GL_ELEMENT_ARRAY_BUFFER)
                S.element_buffer = a[1];
            return 0;
        }
        if (EQ("glBindTexture")) {
            if (a[0] == GL_TEXTURE_2D)
                S.bound_tex[S.active_unit] = a[1];
            return 0;
        }
        if (name[3] == 'l') { /* glBlend* */
            if (EQ("glBlendFunc")) {
                S.blend_src_rgb = S.blend_src_a = a[0];
                S.blend_dst_rgb = S.blend_dst_a = a[1];
                return 0;
            }
            if (EQ("glBlendFuncSeparate")) {
                S.blend_src_rgb = a[0]; S.blend_dst_rgb = a[1];
                S.blend_src_a = a[2]; S.blend_dst_a = a[3];
                return 0;
            }
            if (EQ("glBlendEquation")) {
                S.blend_eq_rgb = S.blend_eq_a = a[0];
                return 0;
            }
            if (EQ("glBlendEquationSeparate")) {
                S.blend_eq_rgb = a[0]; S.blend_eq_a = a[1];
                return 0;
            }
            if (EQ("glBlendColor")) {
                S.blend_color[0] = bits_f(a[0]);
                S.blend_color[1] = bits_f(a[1]);
                S.blend_color[2] = bits_f(a[2]);
                S.blend_color[3] = bits_f(a[3]);
                return 0;
            }
        }
        if (name[3] == 'u' && (EQ("glBufferData") ||
                               EQ("glBufferSubData")))
            return buffer_data_gl(name, a);
        if (EQ("glBindFramebuffer")) {
            S.fbo = a[1];
            if (a[1])
                fbo_by_id(a[1], 1);
            return 0;
        }
        if (EQ("glBindRenderbuffer")) {
            S.rbo = a[1];
            if (a[1])
                rbo_by_id(a[1], 1);
            return 0;
        }
        break;
    case 'U':
        if (!strncmp(name, "glUniform", 9))
            return handle_uniform(name, a);
        if (EQ("glUseProgram")) {
            S.program = a[0];
            return 0;
        }
        break;
    case 'D':
        if (EQ("glDrawArrays"))
            return draw_arrays_gl(a);
        if (EQ("glDrawElements"))
            return draw_elements_gl(a);
        if (EQ("glDisable"))
            return cap_enable_gl(0, a);
        if (EQ("glDisableVertexAttribArray")) {
            if ((int)a[0] >= 0 && (int)a[0] < MAX_ATTRIBS)
                S.attribs[a[0]].enabled = 0;
            return 0;
        }
        if (EQ("glDepthFunc")) { S.depth_func = a[0]; return 0; }
        if (EQ("glDepthMask")) { S.depth_mask = a[0] != 0; return 0; }
        if (EQ("glDepthRangef")) {
            S.depth_range[0] = bits_f(a[0]);
            S.depth_range[1] = bits_f(a[1]);
            return 0;
        }
        break;
    case 'E':
        if (EQ("glEnable"))
            return cap_enable_gl(1, a);
        if (EQ("glEnableVertexAttribArray")) {
            if ((int)a[0] >= 0 && (int)a[0] < MAX_ATTRIBS)
                S.attribs[a[0]].enabled = 1;
            return 0;
        }
        break;
    case 'A':
        if (EQ("glActiveTexture")) {
            int unit = (int)a[0] - GL_TEXTURE0;
            if (unit >= 0 && unit < MAX_UNITS)
                S.active_unit = unit;
            return 0;
        }
        break;
    case 'C':
        if (EQ("glClear"))
            return clear_gl(a);
        if (EQ("glClearColor")) {
            S.clear_color[0] = bits_f(a[0]); S.clear_color[1] = bits_f(a[1]);
            S.clear_color[2] = bits_f(a[2]); S.clear_color[3] = bits_f(a[3]);
            return 0;
        }
        if (EQ("glClearDepthf")) {
            S.clear_depth = bits_f(a[0]);
            return 0;
        }
        if (EQ("glClearStencil")) {
            S.clear_stencil = (int32_t)a[0];
            return 0;
        }
        if (EQ("glCullFace")) { S.cull_mode = a[0]; return 0; }
        if (EQ("glColorMask")) {
            S.color_mask[0] = a[0] != 0; S.color_mask[1] = a[1] != 0;
            S.color_mask[2] = a[2] != 0; S.color_mask[3] = a[3] != 0;
            return 0;
        }
        break;
    case 'S':
        if (EQ("glScissor")) {
            S.scissor[0] = (int32_t)a[0]; S.scissor[1] = (int32_t)a[1];
            S.scissor[2] = (int32_t)a[2]; S.scissor[3] = (int32_t)a[3];
            return 0;
        }
        if (EQ("glStencilFunc")) {
            S.stencil_func = S.stencil_func_b = a[0];
            S.stencil_ref = S.stencil_ref_b = a[1];
            S.stencil_mask = S.stencil_mask_b = a[2];
            return 0;
        }
        if (EQ("glStencilOp")) {
            S.stencil_fail = S.stencil_fail_b = a[0];
            S.stencil_dpfail = S.stencil_dpfail_b = a[1];
            S.stencil_dppass = S.stencil_dppass_b = a[2];
            return 0;
        }
        if (EQ("glStencilMask")) {
            S.stencil_wmask = S.stencil_wmask_b = a[0];
            return 0;
        }
        break;
    case 'T':
        if (!strncmp(name, "glTexParameter", 14))
            return tex_parameter_gl(name, a);
        break;
    case 'F':
        if (EQ("glFrontFace")) { S.front_face = a[0]; return 0; }
        if (EQ("glFlush") || EQ("glFinish"))
            return 0;
        break;
    case 'G':
        if (EQ("glGetError")) {
            uint32_t e = S.error;
            S.error = 0;
            return e;
        }
        break;
    case 'L':
        if (EQ("glLineWidth")) { S.line_width = bits_f(a[0]); return 0; }
        break;
    case 'P':
        if (EQ("glPixelStorei")) {
            if (a[0] == GL_UNPACK_ALIGNMENT)
                S.unpack_alignment = (int32_t)a[1];
            else if (a[0] == GL_PACK_ALIGNMENT)
                S.pack_alignment = (int32_t)a[1];
            return 0;
        }
        break;
    }
    /* --- shaders/programas --- */
    if (EQ("glCreateShader")) {
        Shader *s = shader_by_id(g_next_id, 1);
        if (s)
            s->type = a[0];
        return g_next_id++;
    }
    if (EQ("glCreateProgram")) {
        prog_by_id(g_next_id, 1);
        return g_next_id++;
    }
    if (EQ("glShaderSource")) {
        Shader *s = shader_by_id(a[0], 1);
        if (s) {
            free(s->source);
            s->source = NULL;
            int32_t count = (int32_t)a[1];
            size_t total = 0;
            for (int32_t i = 0; i < count && i < 64; i++) {
                uint32_t sp = guest_rd32(a[2] + (uint32_t)i * 4);
                int32_t len = a[3] ? (int32_t)guest_rd32(a[3] + (uint32_t)i * 4)
                                   : -1;
                if (len < 0) {
                    char tmp[8192];
                    if (guest_read_str(sp, tmp, sizeof tmp))
                        total += strlen(tmp);
                } else {
                    total += (size_t)len;
                }
            }
            s->source = (char *)calloc(total + 1, 1);
            if (s->source) {
                size_t off = 0;
                for (int32_t i = 0; i < count && i < 64; i++) {
                    uint32_t sp = guest_rd32(a[2] + (uint32_t)i * 4);
                    int32_t len = a[3]
                                      ? (int32_t)guest_rd32(a[3] +
                                                            (uint32_t)i * 4)
                                      : -1;
                    if (len < 0) {
                        char tmp[8192];
                        if (guest_read_str(sp, tmp, sizeof tmp)) {
                            size_t n = strlen(tmp);
                            memcpy(s->source + off, tmp, n);
                            off += n;
                        }
                    } else if (guest_ok(sp, (uint32_t)len)) {
                        memcpy(s->source + off, guest_ptr(sp), (size_t)len);
                        off += (size_t)len;
                    }
                }
                s->source[off] = 0;
            }
        }
        return 0;
    }
    if (EQ("glAttachShader")) {
        Program *p = prog_by_id(a[0], 1);
        Shader *s = shader_by_id(a[1], 0);
        if (p && s) {
            if (s->type == GL_VERTEX_SHADER)
                p->vs = a[1];
            else
                p->fs = a[1];
        }
        return 0;
    }
    if (EQ("glDetachShader") || EQ("glCompileShader") ||
        EQ("glValidateProgram"))
        return 0;
    if (EQ("glLinkProgram")) {
        Program *p = prog_by_id(a[0], 1);
        if (p)
            prog_classify(p);
        return 0;
    }
    if (EQ("glUseProgram")) {
        S.program = a[0];
        return 0;
    }
    if (EQ("glDeleteShader") || EQ("glDeleteProgram"))
        return 0;
    if (EQ("glBindAttribLocation")) {
        Program *p = prog_by_id(a[0], 1);
        char nm[128];
        if (p)
            p->loc_pos = p->loc_col = p->loc_uv = -2;
        if (p && guest_read_str(a[2], nm, sizeof nm)) {
            for (int i = 0; i < p->n_binds; i++)
                if (strcmp(p->binds[i].name, nm) == 0) {
                    p->binds[i].loc = (int32_t)a[1];
                    return 0;
                }
            if (p->n_binds < MAX_BINDINGS) {
                p->binds[p->n_binds].name = dup_str(nm);
                p->binds[p->n_binds].loc = (int32_t)a[1];
                p->n_binds++;
            }
        }
        return 0;
    }
    if (EQ("glGetAttribLocation")) {
        Program *p = prog_by_id(a[0], 1);
        char nm[128];
        if (!p || !guest_read_str(a[1], nm, sizeof nm))
            return (uint32_t)-1;
        int loc = attrib_loc_for(p, (const char *const[]){nm}, 1, -1);
        if (loc < 0) {
            /* Sem bind previo: atribui o proximo livre estavel. */
            static const struct { const char *n; int l; } known[] = {
                {"a_position", 0}, {"inVert", 0}, {"a_color", 1},
                {"a_texCoord", 2}, {"a_texcoord", 2}, {"inUV0", 2},
            };
            loc = 3;
            for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
                if (strcmp(nm, known[i].n) == 0)
                    loc = known[i].l;
            if (p->n_binds < MAX_BINDINGS) {
                p->binds[p->n_binds].name = dup_str(nm);
                p->binds[p->n_binds].loc = loc;
                p->n_binds++;
            }
        }
        return (uint32_t)loc;
    }
    if (EQ("glGetUniformLocation")) {
        Program *p = prog_by_id(a[0], 1);
        char nm[128];
        if (!p || !guest_read_str(a[1], nm, sizeof nm))
            return (uint32_t)-1;
        Uniform *u = uniform_by_name(p, nm, 1);
        return u ? (uint32_t)u->loc : (uint32_t)-1;
    }
    if (EQ("glGetShaderiv") || EQ("glGetProgramiv")) {
        int32_t v = (a[1] == GL_COMPILE_STATUS || a[1] == GL_LINK_STATUS ||
                     a[1] == GL_VALIDATE_STATUS)
                        ? 1
                        : 0;
        guest_wr32(a[2], (uint32_t)v);
        return 0;
    }
    if (EQ("glGetShaderInfoLog") || EQ("glGetProgramInfoLog")) {
        if (a[2])
            guest_wr32(a[2], 0);
        if (guest_ok(a[3], 1))
            guest_ptr(a[3])[0] = 0;
        return 0;
    }
    if (EQ("glGetActiveUniform") || EQ("glGetActiveAttrib")) {
        Program *p = prog_by_id(a[0], 0);
        const char *nm = "";
        if (p && EQ("glGetActiveUniform") && (int32_t)a[1] < p->n_uniforms)
            nm = p->uniforms[a[1]].name;
        if (a[3])
            guest_wr32(a[3], (uint32_t)strlen(nm));
        if (a[4])
            guest_wr32(a[4], 1);
        if (a[5])
            guest_wr32(a[5], GL_FLOAT);
        if (guest_ok(a[6], 1)) {
            size_t cap = a[2] ? a[2] : 1;
            size_t n = strlen(nm);
            if (n >= cap)
                n = cap - 1;
            memcpy(guest_ptr(a[6]), nm, n);
            guest_ptr(a[6])[n] = 0;
        }
        return 0;
    }
    /* --- uniforms --- */
    if (!strncmp(name, "glUniform", 9))
        return handle_uniform(name, a);
    if (EQ("glVertexAttrib1f") || EQ("glVertexAttrib2f") ||
        EQ("glVertexAttrib3f") || EQ("glVertexAttrib4f")) {
        int loc = (int)a[0];
        if (loc >= 0 && loc < MAX_ATTRIBS) {
            int n = name[14] - '0';
            S.generic_attrib[loc][0] = bits_f(a[1]);
            if (n > 1) S.generic_attrib[loc][1] = bits_f(a[2]);
            if (n > 2) S.generic_attrib[loc][2] = bits_f(a[3]);
            if (n > 3) S.generic_attrib[loc][3] = bits_f(a[4]);
        }
        return 0;
    }
    if (!strncmp(name, "glVertexAttrib", 14) && strstr(name, "fv")) {
        int loc = (int)a[0];
        int n = name[14] >= '1' && name[14] <= '4' ? name[14] - '0' : 1;
        if (loc >= 0 && loc < MAX_ATTRIBS)
            for (int i = 0; i < n; i++)
                S.generic_attrib[loc][i] =
                    bits_f(guest_rd32(a[1] + (uint32_t)i * 4));
        return 0;
    }
    /* --- texturas --- */
    if (EQ("glGenTextures") || EQ("glGenBuffers") ||
        EQ("glGenFramebuffers") || EQ("glGenRenderbuffers")) {
        int32_t n = (int32_t)a[0];
        for (int32_t i = 0; i < n && i < 4096; i++) {
            uint32_t id = g_next_id++;
            guest_wr32(a[1] + (uint32_t)i * 4, id);
            if (EQ("glGenTextures")) tex_by_id(id, 1);
            else if (EQ("glGenBuffers")) buf_by_id(id, 1);
            else if (EQ("glGenFramebuffers")) fbo_by_id(id, 1);
            else rbo_by_id(id, 1);
        }
        return 0;
    }
    if (EQ("glActiveTexture")) {
        int unit = (int)a[0] - GL_TEXTURE0;
        if (unit >= 0 && unit < MAX_UNITS)
            S.active_unit = unit;
        return 0;
    }
    if (EQ("glBindTexture")) {
        if (a[0] == GL_TEXTURE_2D)
            S.bound_tex[S.active_unit] = a[1];
        return 0;
    }
    if (EQ("glTexImage2D") || EQ("glCompressedTexImage2D")) {
        int compressed = EQ("glCompressedTexImage2D");
        /* TexImage2D(target,level,internalformat,w,h,border,format,type,px)
         * Compressed(target,level,internalformat,w,h,border,size,data) */
        int level = (int32_t)a[1];
        uint32_t internal = a[2];
        int w = (int32_t)a[3], h = (int32_t)a[4];
        uint32_t format = compressed ? internal : a[6];
        uint32_t type = compressed ? 0 : a[7];
        uint32_t px = compressed ? a[7] : a[8];
        uint32_t image_size = compressed ? a[6] : 0;
        Texture *t = tex_by_id(S.bound_tex[S.active_unit], 1);
        if (t) {
            static uint32_t logged_fmt[32];
            static int n_logged;
            int seen = 0;
            for (int i = 0; i < n_logged; i++)
                if (logged_fmt[i] == (internal << 8 | (type & 0xFF)))
                    seen = 1;
            if (!seen && n_logged < 32) {
                logged_fmt[n_logged++] = internal << 8 | (type & 0xFF);
                glog("gl360: TexImage interno 0x%04X formato 0x%04X tipo "
                     "0x%04X ex. %dx%d nivel %d%s",
                     internal, format, type, w, h, level,
                     compressed ? " comprimida" : "");
            }
            uint8_t *rgba = decode_image(format, type, w, h, px,
                                         compressed, image_size);
            if (rgba)
                tex_set_level(t, level, w, h, rgba);
            if (level == 0)
                t->rendered_fbo = 0;
        }
        return 0;
    }
    if (EQ("glTexSubImage2D") || EQ("glCompressedTexSubImage2D")) {
        int compressed = EQ("glCompressedTexSubImage2D");
        int level = (int32_t)a[1];
        int xoff = (int32_t)a[2], yoff = (int32_t)a[3];
        int w = (int32_t)a[4], h = (int32_t)a[5];
        uint32_t format = compressed ? a[6] : a[6];
        uint32_t type = compressed ? 0 : a[7];
        uint32_t px = compressed ? a[8] : a[8];
        uint32_t image_size = compressed ? a[7] : 0;
        Texture *t = tex_by_id(S.bound_tex[S.active_unit], 0);
        if (t && level >= 0 && level < MAX_LEVELS && t->rgba[level]) {
            uint8_t *rgba = decode_image(format, type, w, h, px,
                                         compressed, image_size);
            if (rgba) {
                for (int y = 0; y < h; y++) {
                    int dy = yoff + y;
                    if (dy < 0 || dy >= t->lh[level])
                        continue;
                    for (int x = 0; x < w; x++) {
                        int dx = xoff + x;
                        if (dx < 0 || dx >= t->lw[level])
                            continue;
                        memcpy(t->rgba[level] + (dy * t->lw[level] + dx) * 4,
                               rgba + (y * w + x) * 4, 4);
                    }
                }
                free(rgba);
                t->dirty = 1; g_tex_dirty_seq++;
            }
        }
        return 0;
    }
    if (EQ("glTexParameteri") || EQ("glTexParameterf") ||
        EQ("glTexParameteriv") || EQ("glTexParameterfv"))
        return tex_parameter_gl(name, a);
    if (EQ("glGenerateMipmap")) {
        Texture *t = tex_by_id(S.bound_tex[S.active_unit], 0);
        tex_generate_mipmaps(t);
        return 0;
    }
    if (EQ("glDeleteTextures")) {
        int32_t n = (int32_t)a[0];
        for (int32_t i = 0; i < n && i < 4096; i++) {
            uint32_t id = guest_rd32(a[1] + (uint32_t)i * 4);
            Texture *t = tex_by_id(id, 0);
            if (t) {
                tex_free_levels(t);
#if defined(__XSDK__)
                if (t->gpu_ok) {
                    xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
                    xsdk_texture_free(&t->gpu);
                    t->gpu_ok = 0;
                }
#endif
                for (int u = 0; u < MAX_UNITS; u++)
                    if (S.bound_tex[u] == id)
                        S.bound_tex[u] = 0;
            }
        }
        return 0;
    }
    if (EQ("glCopyTexImage2D") || EQ("glCopyTexSubImage2D")) {
        glog("gl360: %s nao implementado (copia do framebuffer)", name);
        return 0;
    }
    /* --- buffers/attribs --- */
    if (EQ("glBindBuffer")) {
        if (a[0] == GL_ARRAY_BUFFER)
            S.array_buffer = a[1];
        else if (a[0] == GL_ELEMENT_ARRAY_BUFFER)
            S.element_buffer = a[1];
        return 0;
    }
    if (EQ("glBufferData") || EQ("glBufferSubData"))
        return buffer_data_gl(name, a);
    if (EQ("glDeleteBuffers")) {
        int32_t n = (int32_t)a[0];
        for (int32_t i = 0; i < n && i < 4096; i++) {
            Buffer *b = buf_by_id(guest_rd32(a[1] + (uint32_t)i * 4), 0);
            if (b) {
                free(b->data);
                b->data = NULL;
                b->size = 0;
                b->cap = 0;
            }
        }
        return 0;
    }
    if (EQ("glVertexAttribPointer")) {
        int loc = (int)a[0];
        if (loc >= 0 && loc < MAX_ATTRIBS) {
            Attrib *at = &S.attribs[loc];
            at->size = (int32_t)a[1];
            at->type = a[2];
            at->normalized = a[3] != 0;
            at->stride = (int32_t)a[4];
            at->ptr = a[5];
            at->buffer = S.array_buffer;
        }
        return 0;
    }
    if (EQ("glEnableVertexAttribArray")) {
        if ((int)a[0] >= 0 && (int)a[0] < MAX_ATTRIBS)
            S.attribs[a[0]].enabled = 1;
        return 0;
    }
    if (EQ("glDisableVertexAttribArray")) {
        if ((int)a[0] >= 0 && (int)a[0] < MAX_ATTRIBS)
            S.attribs[a[0]].enabled = 0;
        return 0;
    }
    /* --- desenho --- */
    if (EQ("glDrawArrays"))
        return draw_arrays_gl(a);
    if (EQ("glDrawElements"))
        return draw_elements_gl(a);
    /* --- estado fixo --- */
    if (EQ("glViewport")) {
        S.viewport[0] = (int32_t)a[0]; S.viewport[1] = (int32_t)a[1];
        S.viewport[2] = (int32_t)a[2]; S.viewport[3] = (int32_t)a[3];
        return 0;
    }
    if (EQ("glScissor")) {
        S.scissor[0] = (int32_t)a[0]; S.scissor[1] = (int32_t)a[1];
        S.scissor[2] = (int32_t)a[2]; S.scissor[3] = (int32_t)a[3];
        return 0;
    }
    if (EQ("glClearColor")) {
        S.clear_color[0] = bits_f(a[0]); S.clear_color[1] = bits_f(a[1]);
        S.clear_color[2] = bits_f(a[2]); S.clear_color[3] = bits_f(a[3]);
        return 0;
    }
    if (EQ("glClearDepthf")) {
        S.clear_depth = bits_f(a[0]);
        return 0;
    }
    if (EQ("glClearStencil")) {
        S.clear_stencil = (int32_t)a[0];
        return 0;
    }
    if (EQ("glClear"))
        return clear_gl(a);
    if (EQ("glEnable") || EQ("glDisable"))
        return cap_enable_gl(EQ("glEnable"), a);
    if (EQ("glBlendFunc")) {
        S.blend_src_rgb = S.blend_src_a = a[0];
        S.blend_dst_rgb = S.blend_dst_a = a[1];
        return 0;
    }
    if (EQ("glBlendFuncSeparate")) {
        S.blend_src_rgb = a[0]; S.blend_dst_rgb = a[1];
        S.blend_src_a = a[2]; S.blend_dst_a = a[3];
        return 0;
    }
    if (EQ("glBlendEquation")) {
        S.blend_eq_rgb = S.blend_eq_a = a[0];
        return 0;
    }
    if (EQ("glBlendEquationSeparate")) {
        S.blend_eq_rgb = a[0]; S.blend_eq_a = a[1];
        return 0;
    }
    if (EQ("glBlendColor")) {
        S.blend_color[0] = bits_f(a[0]); S.blend_color[1] = bits_f(a[1]);
        S.blend_color[2] = bits_f(a[2]); S.blend_color[3] = bits_f(a[3]);
        return 0;
    }
    if (EQ("glDepthFunc")) { S.depth_func = a[0]; return 0; }
    if (EQ("glDepthMask")) { S.depth_mask = a[0] != 0; return 0; }
    if (EQ("glDepthRangef")) {
        S.depth_range[0] = bits_f(a[0]);
        S.depth_range[1] = bits_f(a[1]);
        return 0;
    }
    if (EQ("glStencilFunc")) {
        S.stencil_func = S.stencil_func_b = a[0];
        S.stencil_ref = S.stencil_ref_b = a[1];
        S.stencil_mask = S.stencil_mask_b = a[2];
        return 0;
    }
    if (EQ("glStencilFuncSeparate")) {
        if (a[0] == GL_FRONT || a[0] == GL_FRONT_AND_BACK) {
            S.stencil_func = a[1]; S.stencil_ref = a[2];
            S.stencil_mask = a[3];
        }
        if (a[0] == GL_BACK || a[0] == GL_FRONT_AND_BACK) {
            S.stencil_func_b = a[1]; S.stencil_ref_b = a[2];
            S.stencil_mask_b = a[3];
        }
        return 0;
    }
    if (EQ("glStencilOp")) {
        S.stencil_fail = S.stencil_fail_b = a[0];
        S.stencil_dpfail = S.stencil_dpfail_b = a[1];
        S.stencil_dppass = S.stencil_dppass_b = a[2];
        return 0;
    }
    if (EQ("glStencilOpSeparate")) {
        if (a[0] == GL_FRONT || a[0] == GL_FRONT_AND_BACK) {
            S.stencil_fail = a[1]; S.stencil_dpfail = a[2];
            S.stencil_dppass = a[3];
        }
        if (a[0] == GL_BACK || a[0] == GL_FRONT_AND_BACK) {
            S.stencil_fail_b = a[1]; S.stencil_dpfail_b = a[2];
            S.stencil_dppass_b = a[3];
        }
        return 0;
    }
    if (EQ("glStencilMask")) {
        S.stencil_wmask = S.stencil_wmask_b = a[0];
        return 0;
    }
    if (EQ("glStencilMaskSeparate")) {
        if (a[0] == GL_FRONT || a[0] == GL_FRONT_AND_BACK)
            S.stencil_wmask = a[1];
        if (a[0] == GL_BACK || a[0] == GL_FRONT_AND_BACK)
            S.stencil_wmask_b = a[1];
        return 0;
    }
    if (EQ("glCullFace")) { S.cull_mode = a[0]; return 0; }
    if (EQ("glFrontFace")) { S.front_face = a[0]; return 0; }
    if (EQ("glColorMask")) {
        S.color_mask[0] = a[0] != 0; S.color_mask[1] = a[1] != 0;
        S.color_mask[2] = a[2] != 0; S.color_mask[3] = a[3] != 0;
        return 0;
    }
    if (EQ("glLineWidth")) { S.line_width = bits_f(a[0]); return 0; }
    if (EQ("glPixelStorei")) {
        if (a[0] == GL_UNPACK_ALIGNMENT)
            S.unpack_alignment = (int32_t)a[1];
        else if (a[0] == GL_PACK_ALIGNMENT)
            S.pack_alignment = (int32_t)a[1];
        return 0;
    }
    if (EQ("glPolygonOffset") || EQ("glHint") ||
        EQ("glSampleCoverage") || EQ("glReleaseShaderCompiler") ||
        EQ("glShaderBinary") || EQ("glFlush") || EQ("glFinish"))
        return 0;
    /* --- FBO/RBO --- */
    if (EQ("glBindFramebuffer")) {
        S.fbo = a[1];
        if (a[1])
            fbo_by_id(a[1], 1);
        return 0;
    }
    if (EQ("glBindRenderbuffer")) {
        S.rbo = a[1];
        if (a[1])
            rbo_by_id(a[1], 1);
        return 0;
    }
    if (EQ("glFramebufferTexture2D")) {
        Fbo *f = fbo_by_id(S.fbo, 1);
        if (f && a[1] == GL_COLOR_ATTACHMENT0) {
            f->color_tex = a[3];
            f->color_rbo = 0;
        }
        return 0;
    }
    if (EQ("glFramebufferRenderbuffer")) {
        Fbo *f = fbo_by_id(S.fbo, 1);
        if (f && a[1] == GL_COLOR_ATTACHMENT0) {
            f->color_rbo = a[3];
            f->color_tex = 0;
        }
        return 0;
    }
    if (EQ("glRenderbufferStorage")) {
        Rbo *r = rbo_by_id(S.rbo, 1);
        if (r) {
            r->w = (int32_t)a[2];
            r->h = (int32_t)a[3];
            free(r->rgba);
            r->rgba = (uint8_t *)calloc((size_t)(r->w > 0 ? r->w : 1) *
                                            (r->h > 0 ? r->h : 1),
                                        4);
        }
        return 0;
    }
    if (EQ("glCheckFramebufferStatus"))
        return 0x8CD5; /* GL_FRAMEBUFFER_COMPLETE */
    if (EQ("glDeleteFramebuffers") || EQ("glDeleteRenderbuffers"))
        return 0;
    /* --- consultas --- */
    if (EQ("glGetError")) {
        uint32_t e = S.error;
        S.error = 0;
        return e;
    }
    if (EQ("glGetString")) {
        /* Strings fixas sao do s3e360 (guest_fixed_str); aqui so o
         * marcador p/ o dispatch nao cair no stub generico. */
        return 0;
    }
    if (EQ("glGetIntegerv")) {
        uint32_t p = a[1];
        switch (a[0]) {
        case GL_VIEWPORT:
            guest_wr32(p, (uint32_t)S.viewport[0]);
            guest_wr32(p + 4, (uint32_t)S.viewport[1]);
            guest_wr32(p + 8, (uint32_t)S.viewport[2]);
            guest_wr32(p + 12, (uint32_t)S.viewport[3]);
            break;
        case GL_SCISSOR_BOX:
            guest_wr32(p, (uint32_t)S.scissor[0]);
            guest_wr32(p + 4, (uint32_t)S.scissor[1]);
            guest_wr32(p + 8, (uint32_t)S.scissor[2]);
            guest_wr32(p + 12, (uint32_t)S.scissor[3]);
            break;
        case 0x0D33: guest_wr32(p, 2048); break; /* MAX_TEXTURE_SIZE */
        case 0x84E8: guest_wr32(p, 2048); break; /* MAX_RENDERBUFFER_SIZE */
        case 0x8869: guest_wr32(p, MAX_ATTRIBS); break;
        case 0x8872: guest_wr32(p, MAX_UNITS); break;
        case 0x8B4D: guest_wr32(p, MAX_UNITS); break;
        case 0x8DFB: guest_wr32(p, 0); break;
        case 0x8DFC: guest_wr32(p, 8); break;
        case 0x8DFD: guest_wr32(p, 128); break;
        case 0x8DFE: guest_wr32(p, 64); break;
        case 0x84E0:
            guest_wr32(p, GL_TEXTURE0 + (uint32_t)S.active_unit);
            break;
        case 0x8069: /* TEXTURE_BINDING_2D */
            guest_wr32(p, S.bound_tex[S.active_unit]);
            break;
        case 0x8894: guest_wr32(p, S.array_buffer); break;
        case 0x8895: guest_wr32(p, S.element_buffer); break;
        case 0x8CA6: guest_wr32(p, S.fbo); break;
        case 0x8CA7: guest_wr32(p, S.rbo); break;
        case 0x8B8D: guest_wr32(p, S.program); break;
        case 0x0D52: case 0x0D53: case 0x0D54: case 0x0D55:
            guest_wr32(p, 8);
            break;
        case 0x0D56: guest_wr32(p, 24); break;
        case 0x0D57: guest_wr32(p, 8); break;
        default:
            guest_wr32(p, 0);
            break;
        }
        return 0;
    }
    if (EQ("glGetFloatv")) {
        uint32_t p = a[1];
        float vals[4] = {0, 0, 0, 0};
        int n = 1;
        if (a[0] == GL_VIEWPORT || a[0] == GL_SCISSOR_BOX) {
            const int *box = a[0] == GL_VIEWPORT ? S.viewport : S.scissor;
            for (int i = 0; i < 4; i++)
                vals[i] = (float)box[i];
            n = 4;
        } else if (a[0] == 0x0B70) { /* DEPTH_RANGE */
            vals[0] = S.depth_range[0];
            vals[1] = S.depth_range[1];
            n = 2;
        } else if (a[0] == 0x0C22) { /* COLOR_CLEAR_VALUE */
            memcpy(vals, S.clear_color, sizeof vals);
            n = 4;
        } else if (a[0] == 0x0B22) { /* LINE_WIDTH */
            vals[0] = S.line_width;
        }
        for (int i = 0; i < n; i++) {
            uint32_t u;
            memcpy(&u, &vals[i], 4);
            guest_wr32(p + (uint32_t)i * 4, u);
        }
        return 0;
    }
    if (EQ("glGetBooleanv")) {
        int v = 0;
        if (a[0] == GL_BLEND) v = S.blend;
        else if (a[0] == GL_DEPTH_TEST) v = S.depth_test;
        else if (a[0] == GL_STENCIL_TEST) v = S.stencil_test;
        else if (a[0] == GL_SCISSOR_TEST) v = S.scissor_test;
        else if (a[0] == GL_CULL_FACE) v = S.cull;
        if (guest_ok(a[1], 1))
            guest_ptr(a[1])[0] = (uint8_t)v;
        return 0;
    }
    if (EQ("glIsEnabled")) {
        switch (a[0]) {
        case GL_BLEND: return S.blend != 0;
        case GL_DEPTH_TEST: return S.depth_test != 0;
        case GL_STENCIL_TEST: return S.stencil_test != 0;
        case GL_SCISSOR_TEST: return S.scissor_test != 0;
        case GL_CULL_FACE: return S.cull != 0;
        default: return 0;
        }
    }
    if (!strncmp(name, "glIs", 4))
        return 1;
    if (EQ("glReadPixels")) {
        int x = (int32_t)a[0], y = (int32_t)a[1];
        int w = (int32_t)a[2], h = (int32_t)a[3];
        uint32_t format = a[4], type = a[5], px = a[6];
        if (type != GL_UNSIGNED_BYTE || w <= 0 || h <= 0)
            return 0;
        int bpp = format == GL_RGBA || format == GL_BGRA ? 4
                  : format == GL_RGB ? 3 : 1;
        int align = S.pack_alignment ? S.pack_alignment : 1;
        int row = (w * bpp + align - 1) / align * align;
        if (!guest_ok(px, (uint32_t)row * h))
            return 0;
#if defined(__XSDK__)
        /* Sem readback da eDRAM nesta etapa: zera (logado uma vez). */
        static int logged;
        if (!logged) {
            logged = 1;
            glog("gl360: glReadPixels no console sem readback; zerando");
        }
        memset(guest_ptr(px), 0, (size_t)row * h);
#else
        Target t = current_target();
        for (int ry = 0; ry < h; ry++) {
            int sy = S.fbo ? y + ry : t.h - 1 - (y + ry);
            uint8_t *d = guest_ptr(px) + ry * row;
            for (int rx = 0; rx < w; rx++) {
                int sx = x + rx;
                uint8_t rgba[4] = {0, 0, 0, 255};
                if (t.rgba && sx >= 0 && sx < t.w && sy >= 0 && sy < t.h)
                    memcpy(rgba, t.rgba + (sy * t.w + sx) * 4, 4);
                if (format == GL_RGBA) {
                    memcpy(d + rx * 4, rgba, 4);
                } else if (format == GL_BGRA) {
                    d[rx * 4] = rgba[2]; d[rx * 4 + 1] = rgba[1];
                    d[rx * 4 + 2] = rgba[0]; d[rx * 4 + 3] = rgba[3];
                } else if (format == GL_RGB) {
                    memcpy(d + rx * 3, rgba, 3);
                } else if (format == GL_ALPHA) {
                    d[rx] = rgba[3];
                } else {
                    d[rx] = rgba[0];
                }
            }
        }
#endif
        return 0;
    }
    /* Resto (GL1 fixo, queries, etc.): stub silencioso; o dispatch do
     * s3e360 ja loga a primeira chamada de cada import. */
    return 0;
}
