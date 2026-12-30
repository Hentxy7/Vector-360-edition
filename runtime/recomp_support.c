/* Ver recomp_support.h. Simbolos que o C gerado pelo recomp.py espera do
 * host (rt.h): recomp_mem, recomp_lookup, recomp_call_external,
 * recomp_unimplemented, recomp_missed_jump, recomp_register_module e as
 * variaveis de monitor exclusivo/TLS. Import chamado cai no runtime
 * s3e360 (runtime/s3e360.c), que implementa a fronteira s3e/GL/EGL. */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../build/recomp/rt.h"
#include "recomp_support.h"
#include "s3e360.h"
#include "s3e_loader360.h"

static v360_log_fn g_log;
void recomp_support_set_log(v360_log_fn fn) { g_log = fn; }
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

/* --- simbolos do rt.h --- */
uint8_t *recomp_mem;
__thread uint32_t recomp_excl_addr, recomp_excl_val;
__thread int recomp_excl_valid;
__thread uint64_t recomp_excl_val64;
__thread uint32_t recomp_tpidruro;

GuestFn recomp_lookup_vector(uint32_t a);
const char *recomp_import_name_vector(uint32_t a);

void recomp_register_module(const char *name, GuestFn (*lookup)(uint32_t),
                            const char *(*import_name)(uint32_t),
                            int (*is_arm)(uint32_t))
{
    (void)lookup;
    (void)import_name;
    (void)is_arm;
    slog("recomp: modulo registrado: %s", name);
}

GuestFn recomp_lookup(uint32_t a) { return recomp_lookup_vector(a); }

const char *recomp_import_name(uint32_t a) { return recomp_import_name_vector(a); }

/* Ring de ultimas funcoes guest entradas (host compilado com
 * -DRECOMP_VERIFY; no console ENTER e no-op e isto nunca e chamado). */
static uint32_t g_enter_ring[128];
static uint32_t g_enter_lr[128];
static uint32_t g_enter_pos;
void recomp_enter(Cpu *c, uint32_t addr)
{
    g_enter_ring[g_enter_pos & 127] = addr;
    g_enter_lr[g_enter_pos & 127] = c->r[14];
    g_enter_pos++;
}
static uint32_t g_pc_ring[256];
static uint32_t g_pc_pos;
void recomp_trace(Cpu *c, uint32_t addr)
{
    (void)c;
    g_pc_ring[g_pc_pos++ & 255] = addr;
}
static void dump_enter_ring(void)
{
    for (uint32_t i = 0; i < 32 && i < g_enter_pos; i++)
        slog("recomp: enter[-%u]=%08X lr=%08X", i + 1,
             g_enter_ring[(g_enter_pos - 1 - i) & 127],
             g_enter_lr[(g_enter_pos - 1 - i) & 127]);
    for (uint32_t i = 0; i < 48 && i < g_pc_pos; i++)
        slog("recomp: pc[-%u]=%08X", i + 1,
             g_pc_ring[(g_pc_pos - 1 - i) & 255]);
}

#if !defined(__PPC__) && !defined(_XBOX)
#include <signal.h>
#include <execinfo.h>
#include <unistd.h>
static void segv_handler(int sig, siginfo_t *info, void *uc)
{
    (void)sig; (void)uc;
    slog("recomp: SIGSEGV host fault=%p guest=%08X; ultimas funcoes guest:",
         info ? info->si_addr : NULL,
         info ? (uint32_t)((uint8_t *)info->si_addr - recomp_mem) : 0);
    dump_enter_ring();
    void *bt[24];
    int n = backtrace(bt, 24);
    backtrace_symbols_fd(bt, n, 2);
    _exit(139);
}
__attribute__((constructor)) static void install_segv(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}
#endif

static void guest_longjmp(Cpu *c);


/* Folhas minusculas de vtable nao descobertas pelo frontend (ex.
 * mov r0,#0; bx lr em 0x4A2A83C0, chamado ao carregar o menu): emula
 * a sequencia curta direto da memoria guest em vez de parar. O
 * frontend ja aprendeu o padrao (folha_vtable); isto cobre builds
 * com objetos traduzidos anteriores e variantes nao previstas. */
static int try_tiny_leaf(Cpu *c, uint32_t addr)
{
    if (!recomp_mem || (addr & 3) || addr < 0x4A000000u ||
        addr >= 0x4A370000u)
        return 0;
    uint32_t r[16];
    memcpy(r, c->r, sizeof r);
    for (int i = 0; i < 8; i++) {
        uint32_t w = s3e360_rd32le(recomp_mem + addr + (uint32_t)i * 4);
        if (w == 0xE12FFF1Eu) { /* bx lr */
            memcpy(c->r, r, sizeof r);
            static uint32_t seen[64];
            static int nseen;
            for (int k = 0; k < nseen; k++)
                if (seen[k] == addr)
                    return 1;
            if (nseen < 64) {
                seen[nseen++] = addr;
                slog("recomp: folha vtable emulada em 0x%08X (%d instr)",
                     addr, i + 1);
            }
            return 1;
        }
        uint32_t rd = (w >> 12) & 0xF, rn = (w >> 16) & 0xF;
        uint32_t imm8 = w & 0xFF, rot = ((w >> 8) & 0xF) * 2;
        uint32_t imm = rot ? (imm8 >> rot) | (imm8 << (32 - rot)) : imm8;
        if ((w & 0xFFF0F000u) == 0xE3A00000u && rd <= 12) {
            r[rd] = imm; /* mov rd,#imm */
        } else if ((w & 0xFFF0F000u) == 0xE3E00000u && rd <= 12) {
            r[rd] = ~imm; /* mvn rd,#imm */
        } else if ((w & 0xFFF0FFF0u) == 0xE1A00000u && rd <= 12) {
            r[rd] = r[w & 0xF]; /* mov rd,rm */
        } else if (((w & 0xFFF0F000u) == 0xE2800000u ||
                    (w & 0xFFF0F000u) == 0xE2400000u) &&
                   rd <= 12 && rn <= 13) {
            r[rd] = (w & 0xFFF0F000u) == 0xE2800000u ? r[rn] + imm
                                                      : r[rn] - imm;
        } else if ((w & 0x0F700000u) == 0x05100000u && rd <= 12 &&
                   rn <= 13) {
            /* ldr/ldrb/str/strb rd,[rn,#+/-imm] sem writeback */
            uint32_t ea = (w & 0x00800000u) ? r[rn] + (w & 0xFFF)
                                            : r[rn] - (w & 0xFFF);
            if (ea < 0x4A000000u || ea >= 0x52000000u)
                return 0;
            int load = (w & 0x00100000u) != 0;
            int byte = (w & 0x00400000u) != 0;
            if (load)
                r[rd] = byte ? recomp_mem[ea]
                             : s3e360_rd32le(recomp_mem + ea);
            else if (byte)
                recomp_mem[ea] = (uint8_t)r[rd];
            else
                s3e360_wr32le(recomp_mem + ea, r[rd]);
        } else if ((w & 0xFFFF8000u) == 0xE8BD8000u) {
            /* pop {...,pc}: restaura e retorna */
            uint32_t sp = r[13];
            for (int k = 0; k < 15; k++)
                if (w & (1u << k)) {
                    if (sp < 0x4A000000u || sp >= 0x52000000u)
                        return 0;
                    r[k] = s3e360_rd32le(recomp_mem + sp);
                    sp += 4;
                }
            r[13] = sp + 4; /* pula o pc salvo */
            memcpy(c->r, r, sizeof r);
            slog("recomp: folha vtable (pop pc) emulada em 0x%08X", addr);
            return 1;
        } else {
            return 0;
        }
    }
    return 0;
}

/* Interpretador ARM de reserva p/ funcoes nao descobertas pelo
 * frontend (orfas de vtable etc., ex. 0x4A0DDE04 chamada ao apertar
 * Play na selecao de fase). Executa instrucao a instrucao sobre o
 * mesmo Cpu/memoria guest do codigo traduzido; BL p/ funcao
 * traduzida chama o C gerado, BL p/ import despacha no runtime, BL
 * p/ outra orfa recursa aqui. Retorna 1 se a funcao retornou
 * (bx lr / pop pc / tail-call), 0 se encontrou instrucao nao
 * suportada (loga endereco+opcode p/ estender). Nao e caminho de
 * desempenho: so cobre o que a traducao nao viu. */
static int g_interp_depth;

static uint32_t interp_rd32(uint32_t a)
{
    return s3e360_rd32le(recomp_mem + a);
}
static void interp_wr32(uint32_t a, uint32_t v)
{
    s3e360_wr32le(recomp_mem + a, v);
}
static int interp_cond(Cpu *c, uint32_t cond)
{
    switch (cond) {
    case 0x0: return c->z;
    case 0x1: return !c->z;
    case 0x2: return c->c;
    case 0x3: return !c->c;
    case 0x4: return c->n;
    case 0x5: return !c->n;
    case 0x6: return c->v;
    case 0x7: return !c->v;
    case 0x8: return c->c && !c->z;
    case 0x9: return !c->c || c->z;
    case 0xA: return c->n == c->v;
    case 0xB: return c->n != c->v;
    case 0xC: return !c->z && c->n == c->v;
    case 0xD: return c->z || c->n != c->v;
    default: return 1;
    }
}
static void interp_flags_nz(Cpu *c, uint32_t v)
{
    c->n = (v >> 31) & 1;
    c->z = v == 0;
}
static uint32_t interp_add_flags(Cpu *c, uint32_t a, uint32_t b,
                                 uint32_t carry, int set)
{
    uint64_t r = (uint64_t)a + b + carry;
    if (set) {
        interp_flags_nz(c, (uint32_t)r);
        c->c = (uint32_t)(r >> 32);
        c->v = ((a ^ (uint32_t)r) & (b ^ (uint32_t)r)) >> 31;
    }
    return (uint32_t)r;
}
/* Barrel shifter: retorna valor, carry_out em *carry (se shift). */
static uint32_t interp_shift(Cpu *c, uint32_t val, uint32_t type,
                             uint32_t amt, int by_reg, uint32_t *carry)
{
    *carry = c->c;
    if (amt == 0 && !by_reg) {
        if (type == 0)
            return val;
        amt = 32; /* lsr/asr #0 = 32; ror #0 = rrx */
        if (type == 3) {
            *carry = val & 1;
            return (c->c << 31) | (val >> 1);
        }
    }
    if (amt == 0)
        return val;
    switch (type) {
    case 0: /* lsl */
        if (amt >= 32) {
            *carry = amt == 32 ? val & 1 : 0;
            return 0;
        }
        *carry = (val >> (32 - amt)) & 1;
        return val << amt;
    case 1: /* lsr */
        if (amt >= 32) {
            *carry = amt == 32 ? val >> 31 : 0;
            return 0;
        }
        *carry = (val >> (amt - 1)) & 1;
        return val >> amt;
    case 2: /* asr */
        if (amt >= 32) {
            *carry = val >> 31;
            return (uint32_t)((int32_t)val >> 31);
        }
        *carry = ((int32_t)val >> (amt - 1)) & 1;
        return (uint32_t)((int32_t)val >> amt);
    default: /* ror */
        amt &= 31;
        if (!amt)
            return val;
        *carry = (val >> (amt - 1)) & 1;
        return (val >> amt) | (val << (32 - amt));
    }
}

/* --- VFP escalar (single+double) p/ o interpretador de reserva ---
 * Codigo Cocos2d-x softfp: float/double em registradores VFP dentro da
 * funcao, passagem em registradores core. O estado e o MESMO do codigo
 * traduzido (c->vfp / c->fpscr do rt.h), nao um banco separado: orfa
 * chamada de funcao traduzida (e vice-versa) ve s0-s31/d0-d31 e o
 * FPSCR continuos, inclusive d8-d15 callee-saved. Acesso pelas views
 * da union iguais as do C gerado (s[]/f[] p/ single, d[]/fd[] p/
 * double); no host LE s[2n]/s[2n+1] sao as metades baixa/alta de d[n],
 * no PowerPC BE a union troca as metades -- quirk ja existente no
 * codigo traduzido (ver rt.h), mantido aqui p/ consistencia com ele
 * em vez de divergir so no interpretador.
 * Cobertura conferida contra o censo do binario: 36450 das 36451
 * instrucoes VFP dos comentarios do C gerado (full_part*.c) caem nas
 * formas abaixo; a unica fora e um vfmalo.f32 (FMA VFPv4, 1 ocorrencia
 * condicional) -- cai no log de nao suportado. VCVT de ponto fixo e
 * VRINT nao ocorrem no binario (0 no censo) e tambem nao sao cobertos.
 * Retorna 1 se executou, 0 se nao suporta (quem chama loga pc/opcode/
 * funcao e para: pular a instrucao desincronizaria sp/estado FP em
 * silencio, pior que parar com log claro). */
static float vfp_canon32(float x)
{
    if (x != x) {
        uint32_t b = 0x7fc00000u;
        memcpy(&x, &b, 4);
    }
    return x;
}
static double vfp_canon64(double x)
{
    if (x != x) {
        uint64_t b = 0x7ff8000000000000ull;
        memcpy(&x, &b, 8);
    }
    return x;
}
/* Imediato VFPExpandImm: imm8 = sinal, bit de expoente replicado,
 * 2 bits de expoente, 4 de mantissa. */
static uint32_t vfp_imm32(uint32_t imm8)
{
    uint32_t sign = (imm8 >> 7) & 1, b = (imm8 >> 6) & 1;
    uint32_t exp = ((!b) << 7) | (b ? 0x7Cu : 0) | ((imm8 >> 4) & 3);
    return (sign << 31) | (exp << 23) | ((imm8 & 0xF) << 19);
}
static uint64_t vfp_imm64(uint32_t imm8)
{
    uint32_t sign = (imm8 >> 7) & 1, b = (imm8 >> 6) & 1;
    uint32_t exp = ((!b) << 10) | (b ? 0x3FCu : 0) | ((imm8 >> 4) & 3);
    return ((uint64_t)sign << 63) | ((uint64_t)exp << 52) |
           ((uint64_t)(imm8 & 0xF) << 48);
}
static void vfp_cmp(Cpu *c, double a, double b)
{
    uint32_t f;
    if (a != a || b != b)
        f = 0x3; /* NZCV=0011, igual ao VCMP do rt.h */
    else if (a == b)
        f = 0x6;
    else if (a < b)
        f = 0x8;
    else
        f = 0x2;
    c->fpscr = (c->fpscr & 0x0fffffffu) | (f << 28);
}

static int interp_vfp(Cpu *c, uint32_t pc, uint32_t w)
{
    uint32_t cp = (w >> 8) & 0xF;
    if ((w >> 28) == 0xF || (cp != 0xA && cp != 0xB))
        return 0;
    int dbl = cp == 0xB;
    /* indices ja com o bit de extensao (D/N/M) de cada campo */
    uint32_t vd_s = (((w >> 12) & 0xF) << 1) | ((w >> 22) & 1);
    uint32_t vn_s = (((w >> 16) & 0xF) << 1) | ((w >> 7) & 1);
    uint32_t vm_s = ((w & 0xF) << 1) | ((w >> 5) & 1);
    uint32_t vd_d = (((w >> 22) & 1) << 4) | ((w >> 12) & 0xF);
    uint32_t vn_d = (((w >> 7) & 1) << 4) | ((w >> 16) & 0xF);
    uint32_t vm_d = (((w >> 5) & 1) << 4) | (w & 0xF);

    /* coprocessador load/store: bits27-25=110 */
    if (((w >> 25) & 7) == 6) {
        /* vmov Rt,Rt2,Dm / Dm,Rt,Rt2 (cpB) e Rt,Rt2,Sm,Sm+1 (cpA):
         * 1100 010L Rt2 Rt cp M001 Vm */
        if (((w >> 24) & 0xF) == 0xC && ((w >> 21) & 7) == 2 &&
            ((w >> 6) & 3) == 0 && (w & 0x10u)) {
            uint32_t rt = (w >> 12) & 0xF, rt2 = (w >> 16) & 0xF;
            if (rt == 15 || rt2 == 15)
                return 0;
            if (dbl) {
                if (w & 0x00100000u) { /* p/ core: Rt=baixo, Rt2=alto */
                    c->r[rt] = (uint32_t)c->vfp.d[vm_d];
                    c->r[rt2] = (uint32_t)(c->vfp.d[vm_d] >> 32);
                } else {
                    c->vfp.d[vm_d] =
                        ((uint64_t)c->r[rt2] << 32) | c->r[rt];
                }
            } else {
                if (vm_s + 1 > 31)
                    return 0;
                if (w & 0x00100000u) {
                    c->r[rt] = c->vfp.s[vm_s];
                    c->r[rt2] = c->vfp.s[vm_s + 1];
                } else {
                    c->vfp.s[vm_s] = c->r[rt];
                    c->vfp.s[vm_s + 1] = c->r[rt2];
                }
            }
            return 1;
        }
        int P = (w >> 24) & 1, U = (w >> 23) & 1;
        int Wb = (w >> 21) & 1, L = (w >> 20) & 1;
        uint32_t rn = (w >> 16) & 0xF, imm8 = w & 0xFF;
        uint32_t base = rn == 15 ? pc + 8 : c->r[rn];
        if (P && !Wb) { /* vldr/vstr registrador unico, [Rn,#+/-imm8*4] */
            uint32_t ea = U ? base + imm8 * 4 : base - imm8 * 4;
            if (dbl) {
                if (L)
                    c->vfp.d[vd_d] = (uint64_t)interp_rd32(ea) |
                                     ((uint64_t)interp_rd32(ea + 4) << 32);
                else {
                    interp_wr32(ea, (uint32_t)c->vfp.d[vd_d]);
                    interp_wr32(ea + 4, (uint32_t)(c->vfp.d[vd_d] >> 32));
                }
            } else {
                if (L)
                    c->vfp.s[vd_s] = interp_rd32(ea);
                else
                    interp_wr32(ea, c->vfp.s[vd_s]);
            }
            return 1;
        }
        /* vldm/vstm (vpush = stmdb sp!, vpop = ldmia sp!): imm8 conta
         * palavras de 32 bits; double consome imm8/2 registradores
         * (imm8 impar = fldmiax/fstmiax antigo: (imm8-1)/2 regs). */
        uint32_t count, total = imm8 * 4;
        if (dbl) {
            count = (imm8 & 1) ? (imm8 - 1) / 2 : imm8 / 2;
            if (!count || vd_d + count > 32)
                return 0;
            total = count * 8;
        } else {
            count = imm8;
            if (!count || vd_s + count > 32)
                return 0;
        }
        if (Wb && rn == 15)
            return 0;
        uint32_t a = U ? base + (P ? 4 : 0)
                       : base - total + (P ? 0 : 4);
        for (uint32_t k = 0; k < count; k++) {
            if (dbl) {
                if (L)
                    c->vfp.d[vd_d + k] =
                        (uint64_t)interp_rd32(a) |
                        ((uint64_t)interp_rd32(a + 4) << 32);
                else {
                    interp_wr32(a, (uint32_t)c->vfp.d[vd_d + k]);
                    interp_wr32(a + 4,
                                (uint32_t)(c->vfp.d[vd_d + k] >> 32));
                }
                a += 8;
            } else {
                if (L)
                    c->vfp.s[vd_s + k] = interp_rd32(a);
                else
                    interp_wr32(a, c->vfp.s[vd_s + k]);
                a += 4;
            }
        }
        if (Wb)
            c->r[rn] = U ? base + total : base - total;
        return 1;
    }

    if (((w >> 24) & 0xF) != 0xE)
        return 0;
    /* vmov Rt,Sn / Sn,Rt: 1110 000L Vn Rt 1010 N001 0000 */
    if (((w >> 21) & 7) == 0 && cp == 0xA && ((w >> 4) & 7) == 1) {
        uint32_t rt = (w >> 12) & 0xF;
        if (rt == 15)
            return 0;
        if (w & 0x00100000u)
            c->r[rt] = c->vfp.s[vn_s];
        else
            c->vfp.s[vn_s] = c->r[rt];
        return 1;
    }
    /* vmrs/vmsr: 1110 111L reg Rt 1010 00010000; reg1=FPSCR,
     * Rt=15 no vmrs = APSR_nzcv (o uso do jogo, apos vcmp/vcmpe) */
    if (((w >> 21) & 7) == 7 && cp == 0xA && (w & 0xFF) == 0x10) {
        uint32_t reg = (w >> 16) & 0xF, rt = (w >> 12) & 0xF;
        if (w & 0x00100000u) { /* vmrs */
            uint32_t v;
            if (reg == 1)
                v = c->fpscr;
            else if (reg == 0)
                v = 0; /* FPSID: nao usado pelo jogo */
            else if (reg == 8)
                v = 0x40000000u; /* FPEXC.EN */
            else
                return 0;
            if (rt == 15) {
                if (reg != 1)
                    return 0;
                c->n = c->fpscr >> 31;
                c->z = (c->fpscr >> 30) & 1;
                c->c = (c->fpscr >> 29) & 1;
                c->v = (c->fpscr >> 28) & 1;
            } else {
                c->r[rt] = v;
            }
        } else { /* vmsr */
            if (rt == 15)
                return 0;
            if (reg == 1)
                c->fpscr = c->r[rt];
            else if (reg != 8)
                return 0; /* FPEXC: aceita e ignora */
        }
        return 1;
    }
    /* dois registradores / imediato: bit23=1, bits21-20=11,
     * opc1=bits19-16, opc2=bits7-6 (00 = vmov imediato) */
    if ((w & 0x00800000u) && ((w >> 20) & 3) == 3) {
        uint32_t opc1 = (w >> 16) & 0xF, opc2 = (w >> 6) & 3;
        if (opc2 == 0) { /* vmov.f32/f64 Vd,#imm8 */
            uint32_t imm8 = (opc1 << 4) | (w & 0xF);
            if (dbl)
                c->vfp.d[vd_d] = vfp_imm64(imm8);
            else
                c->vfp.s[vd_s] = vfp_imm32(imm8);
            return 1;
        }
        if (opc1 == 0 && opc2 == 1) { /* vmov reg */
            if (dbl)
                c->vfp.d[vd_d] = c->vfp.d[vm_d];
            else
                c->vfp.s[vd_s] = c->vfp.s[vm_s];
            return 1;
        }
        if (opc1 == 0 && opc2 == 3) { /* vabs (bits, preserva NaN) */
            if (dbl)
                c->vfp.d[vd_d] =
                    c->vfp.d[vm_d] & 0x7fffffffffffffffull;
            else
                c->vfp.s[vd_s] = c->vfp.s[vm_s] & 0x7fffffffu;
            return 1;
        }
        if (opc1 == 1 && opc2 == 1) { /* vneg (bits) */
            if (dbl)
                c->vfp.d[vd_d] =
                    c->vfp.d[vm_d] ^ 0x8000000000000000ull;
            else
                c->vfp.s[vd_s] = c->vfp.s[vm_s] ^ 0x80000000u;
            return 1;
        }
        if (opc1 == 1 && opc2 == 3) { /* vsqrt */
            if (dbl)
                c->vfp.fd[vd_d] = vfp_canon64(sqrt(c->vfp.fd[vm_d]));
            else
                c->vfp.f[vd_s] = vfp_canon32(sqrtf(c->vfp.f[vm_s]));
            return 1;
        }
        if (opc1 == 4 || opc1 == 5) { /* vcmp/vcmpe reg ou #0 */
            if (opc2 != 1 && opc2 != 3)
                return 0;
            double a = dbl ? c->vfp.fd[vd_d] : c->vfp.f[vd_s];
            double b = opc1 == 5 ? 0.0
                       : dbl     ? c->vfp.fd[vm_d]
                                 : c->vfp.f[vm_s];
            vfp_cmp(c, a, b);
            return 1;
        }
        if (opc1 == 7 && opc2 == 3) { /* vcvt f32<->f64 (cp=origem) */
            if (dbl)
                c->vfp.f[vd_s] = vfp_canon32((float)c->vfp.fd[vm_d]);
            else
                c->vfp.fd[vd_d] = vfp_canon64((double)c->vfp.f[vm_s]);
            return 1;
        }
        if (opc1 == 8) { /* vcvt float de int (cp=destino, origem Sn) */
            if (opc2 != 1 && opc2 != 3)
                return 0;
            double v = opc2 == 3
                           ? (double)(int32_t)c->vfp.s[vm_s]
                           : (double)c->vfp.s[vm_s];
            if (dbl)
                c->vfp.fd[vd_d] = v;
            else
                c->vfp.f[vd_s] = (float)v;
            return 1;
        }
        if ((opc1 == 12 || opc1 == 13) && opc2 == 3) {
            /* vcvt u32/s32 de float (cp=origem, destino Sn; trunca,
             * satura, NaN->0, igual F2S/F2U do codigo traduzido) */
            double v = dbl ? c->vfp.fd[vm_d] : c->vfp.f[vm_s];
            c->vfp.s[vd_s] = opc1 == 13 ? (uint32_t)F2S(v) : F2U(v);
            return 1;
        }
        return 0;
    }
    /* tres registradores: bit4=0; chave (bit23,bit21,bit20,bit6) */
    if (w & 0x10u)
        return 0;
    uint32_t key = (((w >> 23) & 1) << 3) | (((w >> 21) & 1) << 2) |
                   (((w >> 20) & 1) << 1) | ((w >> 6) & 1);
    /* 000x vmla/vmls, 001x vnmls/vnmla, 0100 vmul, 0101 vnmul,
     * 0110 vadd, 0111 vsub, 1000 vdiv */
    if (dbl) {
        double a = c->vfp.fd[vn_d], b = c->vfp.fd[vm_d], r;
        switch (key) {
        case 0x0: case 0x1: case 0x2: case 0x3: {
            /* produto arredondado antes da soma, como o hardware
             * (volatile impede FMA fundido mesmo sem -ffp-contract) */
            volatile double p = a * b;
            double acc = c->vfp.fd[vd_d];
            if (key & 2)
                acc = -acc;
            r = acc + ((key & 1) ? -p : p);
            break;
        }
        case 0x4: r = a * b; break;
        case 0x5: r = -(a * b); break;
        case 0x6: r = a + b; break;
        case 0x7: r = a - b; break;
        case 0x8: r = a / b; break;
        default: return 0;
        }
        c->vfp.fd[vd_d] = vfp_canon64(r);
    } else {
        float a = c->vfp.f[vn_s], b = c->vfp.f[vm_s], r;
        switch (key) {
        case 0x0: case 0x1: case 0x2: case 0x3: {
            volatile float p = a * b;
            float acc = c->vfp.f[vd_s];
            if (key & 2)
                acc = -acc;
            r = acc + ((key & 1) ? -p : p);
            break;
        }
        case 0x4: r = a * b; break;
        case 0x5: r = -(a * b); break;
        case 0x6: r = a + b; break;
        case 0x7: r = a - b; break;
        case 0x8: r = a / b; break;
        default: return 0;
        }
        c->vfp.f[vd_s] = vfp_canon32(r);
    }
    return 1;
}

static int arm_interp(Cpu *c, uint32_t addr);

static int interp_call(Cpu *c, uint32_t target)
{
    GuestFn fn = recomp_lookup(target);
    if (fn) {
        fn(c);
        return !c->stop;
    }
    if (recomp_import_name_vector(target)) {
        recomp_call_external(c, target);
        return !c->stop;
    }
    return arm_interp(c, target);
}

static int arm_interp(Cpu *c, uint32_t addr)
{
    if (!recomp_mem || (addr & 3) || addr < 0x4A000000u ||
        addr >= 0x4A400000u || g_interp_depth >= 32)
        return 0;
    static uint32_t seen[128];
    static int nseen;
    int known = 0;
    for (int k = 0; k < nseen; k++)
        if (seen[k] == addr)
            known = 1;
    if (!known && nseen < 128) {
        seen[nseen++] = addr;
        slog("recomp: interpretando funcao nao traduzida em 0x%08X", addr);
    }
    g_interp_depth++;
    uint32_t pc = addr;
    uint32_t entry_lr = c->r[14];
    int ok = 0;
    for (uint32_t steps = 0; steps < 20000000u; steps++) {
        uint32_t w = interp_rd32(pc);
        uint32_t cond = w >> 28;
        uint32_t next = pc + 4;
        if (cond != 0xF && !interp_cond(c, cond)) {
            pc = next;
            continue;
        }
        uint32_t op = (w >> 25) & 7;
        /* VFP escalar (coprocessadores 10/11): op 6 = load/store,
         * op 7 com bits27-24=1110 = data-processing/transferencias */
        if ((op == 6 || op == 7) && cond != 0xF &&
            (((w >> 8) & 0xF) == 0xA || ((w >> 8) & 0xF) == 0xB)) {
            if (!interp_vfp(c, pc, w))
                goto unsupported;
            pc = next;
            continue;
        }
        /* bx / blx registrador */
        if ((w & 0x0FFFFFF0u) == 0x012FFF10u ||
            (w & 0x0FFFFFF0u) == 0x012FFF30u) {
            uint32_t target = c->r[w & 0xF];
            if (target & 1)
                goto unsupported; /* thumb orfao: nao cobre */
            if ((w & 0x0FFFFFF0u) == 0x012FFF30u) { /* blx */
                c->r[14] = next;
                if (!interp_call(c, target))
                    goto out;
                pc = next;
                continue;
            }
            if (target == entry_lr || (w & 0xF) == 14) {
                ok = 1;
                goto out;
            }
            /* tail-call p/ funcao traduzida/import/outra orfa */
            ok = interp_call(c, target);
            goto out;
        }
        /* b / bl / blx imediato */
        if (op == 5) {
            int32_t off = (int32_t)(w << 8) >> 6;
            uint32_t target = pc + 8 + (uint32_t)off;
            if (cond == 0xF)
                target += (w & 0x01000000u) ? 2 : 0;
            if (w & 0x01000000u) { /* bl */
                c->r[14] = next;
                if (target >= 0x4A000000u && target < 0x4A400000u &&
                    !recomp_lookup(target) &&
                    !recomp_import_name_vector(target)) {
                    /* chamada interna: continua interpretando no
                     * mesmo frame (evita recursao por BL local) */
                    if (!arm_interp(c, target))
                        goto out;
                } else if (!interp_call(c, target)) {
                    goto out;
                }
                pc = next;
            } else {
                pc = target;
            }
            continue;
        }
        /* ldm / stm (push/pop inclusos) */
        if (op == 4) {
            int P = (w >> 24) & 1, U = (w >> 23) & 1;
            int S = (w >> 22) & 1, Wb = (w >> 21) & 1, L = (w >> 20) & 1;
            uint32_t rn = (w >> 16) & 0xF, list = w & 0xFFFF;
            if (S)
                goto unsupported;
            int count = __builtin_popcount(list);
            uint32_t base = c->r[rn];
            uint32_t start = U ? base + (P ? 4 : 0)
                               : base - 4u * (uint32_t)count + (P ? 0 : 4);
            uint32_t a = start;
            uint32_t newpc = 0;
            int has_pc = 0;
            for (int k = 0; k < 16; k++) {
                if (!(list & (1u << k)))
                    continue;
                if (L) {
                    uint32_t v = interp_rd32(a);
                    if (k == 15) {
                        newpc = v;
                        has_pc = 1;
                    } else {
                        c->r[k] = v;
                    }
                } else {
                    interp_wr32(a, k == 15 ? pc + 8 : c->r[k]);
                }
                a += 4;
            }
            if (Wb && !(L && (list & (1u << rn))))
                c->r[rn] = U ? base + 4u * (uint32_t)count
                             : base - 4u * (uint32_t)count;
            if (has_pc) {
                if (newpc == entry_lr || newpc == 0) {
                    ok = 1;
                    goto out;
                }
                if (newpc & 1)
                    goto unsupported;
                pc = newpc & ~3u;
                continue;
            }
            pc = next;
            continue;
        }
        /* ldr/str imediato ou registrador */
        if (op == 2 || op == 3) {
            if (op == 3 && (w & 0x10u))
                goto unsupported; /* undefined/media */
            int P = (w >> 24) & 1, U = (w >> 23) & 1, B = (w >> 22) & 1;
            int Wb = (w >> 21) & 1, L = (w >> 20) & 1;
            uint32_t rn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF;
            uint32_t off;
            if (op == 2) {
                off = w & 0xFFF;
            } else {
                uint32_t carry;
                uint32_t rm = w & 0xF;
                uint32_t val = rm == 15 ? pc + 8 : c->r[rm];
                off = interp_shift(c, val, (w >> 5) & 3, (w >> 7) & 0x1F,
                                   0, &carry);
            }
            uint32_t base = rn == 15 ? pc + 8 : c->r[rn];
            uint32_t ea = P ? (U ? base + off : base - off) : base;
            if (L) {
                uint32_t v = B ? recomp_mem[ea] : interp_rd32(ea & ~3u);
                if (!B && (ea & 3)) /* ldr nao alinhado = ror */
                    v = (v >> (8 * (ea & 3))) | (v << (32 - 8 * (ea & 3)));
                if (rd == 15) {
                    if (v == entry_lr || v == 0) {
                        ok = 1;
                        goto out;
                    }
                    pc = v & ~3u;
                    if (P && Wb && rn != 15)
                        c->r[rn] = U ? base + off : base - off;
                    continue;
                }
                c->r[rd] = v;
            } else {
                uint32_t v = rd == 15 ? pc + 8 : c->r[rd];
                if (B)
                    recomp_mem[ea] = (uint8_t)v;
                else
                    interp_wr32(ea & ~3u, v);
            }
            if ((!P || Wb) && rn != 15 && !(L && rd == rn))
                c->r[rn] = U ? base + off : base - off;
            pc = next;
            continue;
        }
        if (op == 0 || op == 1) {
            /* multiply */
            if (op == 0 && ((w >> 22) & 0x3F) == 0 &&
                ((w >> 4) & 0xF) == 9) {
                uint32_t rd = (w >> 16) & 0xF, rn = (w >> 12) & 0xF;
                uint32_t rs = (w >> 8) & 0xF, rm = w & 0xF;
                uint32_t v = c->r[rm] * c->r[rs];
                if (w & 0x00200000u)
                    v += c->r[rn];
                c->r[rd] = v;
                if (w & 0x00100000u)
                    interp_flags_nz(c, v);
                pc = next;
                continue;
            }
            /* multiply long */
            if (op == 0 && ((w >> 23) & 0x1F) == 1 &&
                ((w >> 4) & 0xF) == 9) {
                uint32_t rdhi = (w >> 16) & 0xF, rdlo = (w >> 12) & 0xF;
                uint32_t rs = (w >> 8) & 0xF, rm = w & 0xF;
                uint64_t v;
                int sign = (w >> 22) & 1, acc = (w >> 21) & 1;
                if (sign)
                    v = (uint64_t)((int64_t)(int32_t)c->r[rm] *
                                   (int64_t)(int32_t)c->r[rs]);
                else
                    v = (uint64_t)c->r[rm] * c->r[rs];
                if (acc)
                    v += ((uint64_t)c->r[rdhi] << 32) | c->r[rdlo];
                c->r[rdlo] = (uint32_t)v;
                c->r[rdhi] = (uint32_t)(v >> 32);
                if (w & 0x00100000u) {
                    c->n = (uint32_t)(v >> 63);
                    c->z = v == 0;
                }
                pc = next;
                continue;
            }
            /* halfword / signed load-store */
            if (op == 0 && ((w >> 25) & 7) == 0 &&
                ((w >> 7) & 1) && ((w >> 4) & 1) &&
                ((w >> 5) & 3) != 0 && !((w >> 24) & 1 && ((w >> 22) & 1) == 0 && ((w >> 20) & 1) == 0)) {
                int P = (w >> 24) & 1, U = (w >> 23) & 1;
                int I = (w >> 22) & 1, Wb = (w >> 21) & 1, L = (w >> 20) & 1;
                uint32_t rn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF;
                uint32_t sh = (w >> 5) & 3;
                uint32_t off = I ? (((w >> 8) & 0xF) << 4) | (w & 0xF)
                                 : c->r[w & 0xF];
                uint32_t base = rn == 15 ? pc + 8 : c->r[rn];
                uint32_t ea = P ? (U ? base + off : base - off) : base;
                if (!L && sh != 1)
                    goto unsupported; /* ldrd/strd fora */
                if (L) {
                    uint32_t v;
                    if (sh == 1)
                        v = recomp_mem[ea] | (recomp_mem[ea + 1] << 8);
                    else if (sh == 2)
                        v = (uint32_t)(int32_t)(int8_t)recomp_mem[ea];
                    else
                        v = (uint32_t)(int32_t)(int16_t)(
                            recomp_mem[ea] | (recomp_mem[ea + 1] << 8));
                    c->r[rd] = v;
                } else {
                    recomp_mem[ea] = (uint8_t)c->r[rd];
                    recomp_mem[ea + 1] = (uint8_t)(c->r[rd] >> 8);
                }
                if ((!P || Wb) && rn != 15 && !(L && rd == rn))
                    c->r[rn] = U ? base + off : base - off;
                pc = next;
                continue;
            }
            /* movw / movt */
            if (op == 1 && ((w >> 20) & 0xFF) == 0x30) {
                uint32_t rd = (w >> 12) & 0xF;
                c->r[rd] = (((w >> 16) & 0xF) << 12) | (w & 0xFFF);
                pc = next;
                continue;
            }
            if (op == 1 && ((w >> 20) & 0xFF) == 0x34) {
                uint32_t rd = (w >> 12) & 0xF;
                c->r[rd] = (c->r[rd] & 0xFFFF) |
                           ((((w >> 16) & 0xF) << 12) | (w & 0xFFF)) << 16;
                pc = next;
                continue;
            }
            /* clz / rev / extend */
            if ((w & 0x0FFF0FF0u) == 0x016F0F10u) {
                uint32_t rd = (w >> 12) & 0xF;
                c->r[rd] = c->r[w & 0xF]
                               ? (uint32_t)__builtin_clz(c->r[w & 0xF])
                               : 32;
                pc = next;
                continue;
            }
            if ((w & 0x0FF000F0u) == 0x06B00030u ||
                (w & 0x0FF000F0u) == 0x06F00030u) {
                uint32_t rd = (w >> 12) & 0xF, v = c->r[w & 0xF];
                c->r[rd] = (w & 0x00400000u)
                               ? __builtin_bswap32(v)
                               : ((v & 0xFF) << 8) | ((v >> 8) & 0xFF) |
                                     (v & 0xFFFF0000u);
                pc = next;
                continue;
            }
            if ((w & 0x0F800FF0u) == 0x06800070u ||
                (w & 0x0F800FF0u) == 0x06C00070u) {
                /* sxtb/sxth/uxtb/uxth com rotacao */
                uint32_t rd = (w >> 12) & 0xF;
                uint32_t v = c->r[w & 0xF];
                uint32_t rot = ((w >> 10) & 3) * 8;
                if (rot)
                    v = (v >> rot) | (v << (32 - rot));
                int sign = !((w >> 22) & 1), half = (w >> 21) & 1;
                if (half)
                    v = sign ? (uint32_t)(int32_t)(int16_t)v : v & 0xFFFF;
                else
                    v = sign ? (uint32_t)(int32_t)(int8_t)v : v & 0xFF;
                c->r[rd] = v;
                pc = next;
                continue;
            }
            /* data processing */
            if (op == 0 && ((w >> 4) & 1) && ((w >> 7) & 1))
                goto unsupported; /* extra load/store ja tratado */
            uint32_t opcode = (w >> 21) & 0xF;
            int S = (w >> 20) & 1;
            uint32_t rn = (w >> 16) & 0xF, rd = (w >> 12) & 0xF;
            uint32_t a = rn == 15 ? pc + 8 : c->r[rn];
            uint32_t b, carry = c->c;
            if (op == 1) {
                uint32_t imm8 = w & 0xFF, rot = ((w >> 8) & 0xF) * 2;
                b = rot ? (imm8 >> rot) | (imm8 << (32 - rot)) : imm8;
                if (rot)
                    carry = b >> 31;
            } else if (w & 0x10u) {
                uint32_t amt = c->r[(w >> 8) & 0xF] & 0xFF;
                uint32_t rm = w & 0xF;
                b = interp_shift(c, rm == 15 ? pc + 8 : c->r[rm],
                                 (w >> 5) & 3, amt, 1, &carry);
            } else {
                uint32_t rm = w & 0xF;
                b = interp_shift(c, rm == 15 ? pc + 8 : c->r[rm],
                                 (w >> 5) & 3, (w >> 7) & 0x1F, 0, &carry);
            }
            uint32_t r = 0;
            int write = 1, logical = 0;
            switch (opcode) {
            case 0x0: r = a & b; logical = 1; break;
            case 0x1: r = a ^ b; logical = 1; break;
            case 0x2: r = interp_add_flags(c, a, ~b, 1, S); break;
            case 0x3: r = interp_add_flags(c, b, ~a, 1, S); break;
            case 0x4: r = interp_add_flags(c, a, b, 0, S); break;
            case 0x5: r = interp_add_flags(c, a, b, c->c, S); break;
            case 0x6: r = interp_add_flags(c, a, ~b, c->c, S); break;
            case 0x7: r = interp_add_flags(c, b, ~a, c->c, S); break;
            case 0x8: r = a & b; logical = 1; write = 0; break;
            case 0x9: r = a ^ b; logical = 1; write = 0; break;
            case 0xA: r = interp_add_flags(c, a, ~b, 1, 1); write = 0; break;
            case 0xB: r = interp_add_flags(c, a, b, 0, 1); write = 0; break;
            case 0xC: r = a | b; logical = 1; break;
            case 0xD: r = b; logical = 1; break;
            case 0xE: r = a & ~b; logical = 1; break;
            default: r = ~b; logical = 1; break;
            }
            if (logical && (S || !write)) {
                interp_flags_nz(c, r);
                c->c = carry;
            }
            if (write) {
                if (rd == 15) {
                    if (S)
                        goto unsupported; /* subs pc,lr: retorno de exc */
                    if (r == entry_lr || r == 0) {
                        ok = 1;
                        goto out;
                    }
                    pc = r & ~3u;
                    continue;
                }
                c->r[rd] = r;
            }
            pc = next;
            continue;
        }
        goto unsupported;
    }
    slog("recomp: interpretador estourou teto em 0x%08X (pc 0x%08X)", addr,
         pc);
    goto out;
unsupported:
    /* Parada deliberada, nao pulo da instrucao: seguir sem executar
     * desincronizaria sp/registradores em silencio e o erro apareceria
     * longe da causa. O log nomeia pc/opcode/funcao p/ estender a
     * cobertura; quem chamou (recomp_call_external/missed_jump) para a
     * sessao com os registradores despejados. */
    slog("recomp: interpretador sem suporte p/ opcode %08X em 0x%08X "
         "(funcao 0x%08X, sp=%08X lr=%08X r0=%08X r1=%08X); parando",
         interp_rd32(pc), pc, addr, c->r[13], c->r[14], c->r[0],
         c->r[1]);
out:
    g_interp_depth--;
    return ok;
}

void recomp_call_external(Cpu *c, uint32_t addr)
{
#ifdef RECOMP_VERIFY
    /* Canario de depuracao do boot no host (fora do build do console). */
    static uint32_t canary;
    uint32_t now = 2166136261u;
    for (uint32_t a = 0x4A3EC000u; a < 0x4A3EC4ACu; a += 4)
        now = (now ^ s3e360_rd32le(recomp_mem + a)) * 16777619u;
    if (!canary)
        canary = now;
    else if (now != canary) {
        slog("recomp: CANARIO init_array mudou %08X -> %08X antes de import 0x%08X lr=%08X",
             canary, now, addr, c->r[14]);
        for (uint32_t a = 0x4A3EC000u; a < 0x4A3EC4ACu; a += 4) {
            uint32_t v = s3e360_rd32le(recomp_mem + a);
            if (!(v >= 0x4A000000u && v < 0x4A370000u))
                slog("recomp: CANARIO entrada %08X = %08X", a, v);
        }
        canary = now;
    }
#endif
    /* oficial1.1: cache addr->nome (hash da tabela de imports rodava
     * em todo import, ~2400-4400/fr na fase) + guarda barata antes
     * do strcmp do longjmp. */
    static struct { uint32_t addr; const char *name; } icache[4096];
    uint32_t islot = ((addr >> 2) * 2654435761u) >> 20;
    const char *name;
    if (icache[islot].addr == addr && icache[islot].name)
        name = icache[islot].name;
    else {
        name = recomp_import_name_vector(addr);
        if (name) {
            icache[islot].addr = addr;
            icache[islot].name = name;
        }
    }
    if (name && name[0] == 'l' && strcmp(name, "longjmp") == 0) {
        guest_longjmp(c);
        return;
    }
    if (s3e360_dispatch(c, addr, name))
        return;
    if (try_tiny_leaf(c, addr))
        return;
    if (arm_interp(c, addr))
        return;
    slog("recomp: chamada externa desconhecida guest 0x%08X (nome %s); parando",
         addr, name ? name : "(nenhum)");
    slog("recomp: regs r0=%08X r1=%08X r2=%08X r3=%08X sp=%08X lr=%08X",
         c->r[0], c->r[1], c->r[2], c->r[3], c->r[13], c->r[14]);
    slog("recomp: regs r4=%08X r5=%08X r6=%08X r7=%08X r8=%08X r9=%08X r10=%08X r11=%08X",
         c->r[4], c->r[5], c->r[6], c->r[7], c->r[8], c->r[9], c->r[10], c->r[11]);
    for (int i = 0; i < 16; i++)
        slog("recomp: stack[sp+%d]=%08X", i * 4,
             s3e360_rd32le(recomp_mem + c->r[13] + i * 4));
    dump_enter_ring();
    c->stop = 1;
    s3e360_request_stop();
}

void recomp_unimplemented(Cpu *c, uint32_t addr)
{
    slog("recomp: UNIMPL em 0x%08X (instrucao nao suportada); parando", addr);
    c->stop = 1;
    s3e360_request_stop();
}

void recomp_missed_jump(Cpu *c, uint32_t addr, int thumb)
{
    if (!thumb && try_tiny_leaf(c, addr))
        return;
    if (!thumb && arm_interp(c, addr))
        return;
    slog("recomp: salto p/ endereco nao traduzido 0x%08X (thumb=%d); parando",
         addr, thumb);
    slog("recomp: regs r0=%08X r1=%08X r2=%08X r3=%08X sp=%08X lr=%08X",
         c->r[0], c->r[1], c->r[2], c->r[3], c->r[13], c->r[14]);
    c->stop = 1;
    s3e360_request_stop();
}

/* setjmp/longjmp guest: buffer guest (r0) -> frame host. O setjmp vira
 * stub nomeado no frontend e o recomp emite _setjmp no frame do
 * chamador; aqui guardamos os registradores que o longjmp devolve. */
#define MAX_JMP_BUFS 64
static RecompJmp g_jmps[MAX_JMP_BUFS];
static int g_jmps_used;

RecompJmp *recomp_setjmp_begin(Cpu *c)
{
    uint32_t buf = c->r[0];
    RecompJmp *rj = NULL;
    for (int i = 0; i < g_jmps_used; i++)
        if (g_jmps[i].guest == buf)
            rj = &g_jmps[i];
    if (!rj) {
        if (g_jmps_used >= MAX_JMP_BUFS) {
            slog("recomp: setjmp buffers demais, reusando o primeiro");
            rj = &g_jmps[0];
        } else {
            rj = &g_jmps[g_jmps_used++];
        }
    }
    rj->guest = buf;
    memcpy(rj->r, c->r, sizeof rj->r);
    memcpy(rj->d, &c->vfp.d[8], sizeof rj->d);
    rj->fpscr = c->fpscr;
    return rj;
}

static void guest_longjmp(Cpu *c)
{
    uint32_t buf = c->r[0];
    int val = (int)c->r[1];
    for (int i = 0; i < g_jmps_used; i++) {
        if (g_jmps[i].guest == buf) {
            RecompJmp *rj = &g_jmps[i];
            memcpy(c->r, rj->r, sizeof c->r);
            memcpy(&c->vfp.d[8], rj->d, sizeof rj->d);
            c->fpscr = rj->fpscr;
            c->r[0] = val ? (uint32_t)val : 1;
            _longjmp(rj->host, 1);
        }
    }
    slog("recomp: longjmp p/ buffer desconhecido %08X; parando", buf);
    c->stop = 1;
    s3e360_request_stop();
}

/* --- arena guest --- */
#define ARENA_SIZE (128u * 1024u * 1024u) /* leve4: heap maior, OOM ultima fase */

bool recomp_arena_init(const uint8_t *image, uint32_t image_file_size,
                       uint32_t image_mem_size, uint32_t link_base,
                       const uint8_t *ptr_binds, uint32_t num_ptr_binds)
{
    uint8_t *arena = calloc(1, ARENA_SIZE);
    if (!arena) {
        slog("recomp: FAIL arena guest de %u bytes nao alocou", ARENA_SIZE);
        return false;
    }
    recomp_mem = arena - link_base;
    memcpy(arena, image, image_file_size);
    slog("recomp: arena guest %u bytes em host 0x%08X = guest 0x%08X..0x%08X",
         ARENA_SIZE, (uint32_t)(uintptr_t)arena, link_base, link_base + ARENA_SIZE);
    slog("recomp: imagem copiada sem relocacao (%u/%u bytes)",
         image_file_size, image_mem_size);

    uint32_t ok = 0, bad = 0;
    for (uint32_t i = 0; i < num_ptr_binds; i++) {
        const uint8_t *e = ptr_binds + (size_t)i * 6;
        uint32_t off = ((uint32_t)s3e360_rd16le(e) << 16) | s3e360_rd16le(e + 2);
        if ((off & 3) || off + 4 > image_mem_size) {
            bad++;
            continue;
        }
        s3e360_wr32le(arena + off, link_base + off); /* self-pointer */
        ok++;
    }
    slog("recomp: slots de import com self-pointer: %u ok, %u invalidos", ok, bad);
    return bad == 0;
}
