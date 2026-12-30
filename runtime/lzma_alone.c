/* Decoder LZMA1 "alone" — implementacao propria da especificacao publica
 * do formato (range coder + modelos de probabilidade). Ver lzma_alone.h.
 * Validado no host contra o Vector.s3e real e streams gerados por python. */
#include "lzma_alone.h"

#include <string.h>

#define PROB_INIT 1024u /* 2048/2 */
#define NUM_STATES 12
#define NUM_POS_SLOT_BITS 6
#define NUM_LEN_TO_POS_STATES 4
#define END_POS_MODEL_INDEX 14
#define NUM_ALIGN_BITS 4
#define MATCH_MIN_LEN 2

typedef struct {
    const uint8_t *src;
    size_t src_len;
    size_t src_pos;
    uint32_t range;
    uint32_t code;
    int truncated;
} RangeDec;

static uint8_t rd_byte(RangeDec *r)
{
    if (r->src_pos >= r->src_len) {
        r->truncated = 1;
        return 0;
    }
    return r->src[r->src_pos++];
}

static void rd_normalize(RangeDec *r)
{
    if (r->range < 0x01000000u) {
        r->range <<= 8;
        r->code = (r->code << 8) | rd_byte(r);
    }
}

/* Decodifica 1 bit com o modelo prob (probabilidade de 0, escala 2048). */
static uint32_t rd_bit(RangeDec *r, uint16_t *prob)
{
    uint32_t bound = (r->range >> 11) * (uint32_t)*prob;
    uint32_t bit;
    if (r->code < bound) {
        r->range = bound;
        *prob = (uint16_t)(*prob + ((2048u - *prob) >> 5));
        bit = 0;
    } else {
        r->code -= bound;
        r->range -= bound;
        *prob = (uint16_t)(*prob - (*prob >> 5));
        bit = 1;
    }
    rd_normalize(r);
    return bit;
}

/* Arvore de bits comum (MSB primeiro): probs[1..2^n-1]. */
static uint32_t rd_tree(RangeDec *r, uint16_t *probs, unsigned bits)
{
    uint32_t m = 1;
    for (unsigned i = 0; i < bits; i++)
        m = (m << 1) + rd_bit(r, &probs[m]);
    return m - (1u << bits);
}

/* Arvore reversa (LSB primeiro), usada em distancias. */
static uint32_t rd_tree_rev(RangeDec *r, uint16_t *probs, unsigned bits)
{
    uint32_t m = 1, value = 0;
    for (unsigned i = 0; i < bits; i++) {
        uint32_t bit = rd_bit(r, &probs[m]);
        m = (m << 1) + bit;
        value |= bit << i;
    }
    return value;
}

/* Bits diretos (sem modelo), MSB primeiro. */
static uint32_t rd_direct(RangeDec *r, unsigned bits)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < bits; i++) {
        r->range >>= 1;
        value <<= 1;
        if (r->code >= r->range) {
            r->code -= r->range;
            value |= 1;
        }
        rd_normalize(r);
    }
    return value;
}

typedef struct {
    uint16_t choice;
    uint16_t choice2;
    uint16_t low[16][8];  /* por posState (pb<=4) */
    uint16_t mid[16][8];
    uint16_t high[256];
} LenCoder;

static uint32_t decode_len(RangeDec *r, LenCoder *c, uint32_t pos_state)
{
    if (!rd_bit(r, &c->choice))
        return rd_tree(r, c->low[pos_state], 3);
    if (!rd_bit(r, &c->choice2))
        return 8 + rd_tree(r, c->mid[pos_state], 3);
    return 16 + rd_tree(r, c->high, 8);
}

typedef struct {
    unsigned lc, lp, pb;
    uint32_t pos_mask; /* (1<<pb)-1 */
    uint16_t is_match[NUM_STATES][16];
    uint16_t is_rep[NUM_STATES];
    uint16_t is_rep_g0[NUM_STATES];
    uint16_t is_rep_g1[NUM_STATES];
    uint16_t is_rep_g2[NUM_STATES];
    uint16_t is_rep_long[NUM_STATES][16];
    uint16_t pos_slot[NUM_LEN_TO_POS_STATES][1 << NUM_POS_SLOT_BITS];
    uint16_t spec_pos[114]; /* distancias medias; spec_pos[0] nao usado */
    uint16_t align_dec[1 << NUM_ALIGN_BITS];
    LenCoder len_coder;
    LenCoder rep_len_coder;
    /* Literais: 0x300 probs por contexto (lc+lp <= 4 => 16 contextos). */
    uint16_t literal[16][0x300];
} LzmaDec;

static void probs_init(uint16_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        p[i] = PROB_INIT;
}

static uint8_t decode_literal(RangeDec *r, LzmaDec *d, size_t pos, uint8_t prev,
                              int matched, uint8_t match_byte)
{
    uint32_t ctx = ((uint32_t)(pos & ((1u << d->lp) - 1u)) << d->lc) +
                   (d->lc ? (uint32_t)(prev >> (8 - d->lc)) : 0);
    uint16_t *probs = d->literal[ctx];
    uint32_t symbol = 1;
    if (matched) {
        while (symbol < 0x100) {
            uint32_t match_bit = (match_byte >> 7) & 1u;
            match_byte = (uint8_t)(match_byte << 1);
            uint32_t bit = rd_bit(r, &probs[0x100 + (match_bit << 8) + symbol]);
            symbol = (symbol << 1) + bit;
            if (match_bit != bit)
                break;
        }
    }
    while (symbol < 0x100)
        symbol = (symbol << 1) + rd_bit(r, &probs[symbol]);
    return (uint8_t)(symbol - 0x100);
}

long lzma_alone_declared_size(const uint8_t *src, size_t src_len)
{
    if (!src || src_len < 13 || src[0] >= 225)
        return -1;
    uint64_t size = 0;
    for (int i = 0; i < 8; i++)
        size |= (uint64_t)src[5 + i] << (8 * i);
    if (size == 0xFFFFFFFFFFFFFFFFull || size > 0x7FFFFFFFull)
        return -1;
    return (long)size;
}

long lzma_alone_decompress(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap)
{
    if (!src || !dst || src_len < 13 + 5)
        return -1;
    unsigned props = src[0];
    if (props >= 225)
        return -1;
    LzmaDec d;
    memset(&d, 0, sizeof d);
    d.lc = props % 9;
    props /= 9;
    d.lp = props % 5;
    d.pb = props / 5;
    if (d.lc + d.lp > 4)
        return -1;
    d.pos_mask = (1u << d.pb) - 1u;

    long declared = lzma_alone_declared_size(src, src_len);
    if (declared >= 0 && (size_t)declared > dst_cap)
        return -1;

    probs_init(&d.is_match[0][0], sizeof d.is_match / sizeof(uint16_t));
    probs_init(d.is_rep, NUM_STATES);
    probs_init(d.is_rep_g0, NUM_STATES);
    probs_init(d.is_rep_g1, NUM_STATES);
    probs_init(d.is_rep_g2, NUM_STATES);
    probs_init(&d.is_rep_long[0][0], sizeof d.is_rep_long / sizeof(uint16_t));
    probs_init(&d.pos_slot[0][0], sizeof d.pos_slot / sizeof(uint16_t));
    probs_init(d.spec_pos, 114);
    probs_init(d.align_dec, 1 << NUM_ALIGN_BITS);
    probs_init(&d.len_coder.choice, sizeof(LenCoder) / sizeof(uint16_t));
    probs_init(&d.rep_len_coder.choice, sizeof(LenCoder) / sizeof(uint16_t));
    probs_init(&d.literal[0][0], sizeof d.literal / sizeof(uint16_t));

    RangeDec r;
    r.src = src + 13;
    r.src_len = src_len - 13;
    r.src_pos = 0;
    r.range = 0xFFFFFFFFu;
    r.code = 0;
    r.truncated = 0;
    for (int i = 0; i < 5; i++)
        r.code = (r.code << 8) | rd_byte(&r);
    if (r.truncated)
        return -1;

    uint32_t reps[4] = {0, 0, 0, 0}; /* distancias-1 recentes */
    unsigned state = 0;
    size_t pos = 0;
    int prev_is_match = 0; /* literal apos match usa matched literal */

    for (;;) {
        if (declared >= 0 && pos >= (size_t)declared)
            break;
        if (pos >= dst_cap && declared < 0)
            return -1; /* sem marcador de fim dentro do buffer */
        uint32_t pos_state = (uint32_t)pos & d.pos_mask;

        if (!rd_bit(&r, &d.is_match[state][pos_state])) {
            uint8_t prev = pos ? dst[pos - 1] : 0;
            uint8_t match_byte = 0;
            if (prev_is_match) {
                if (reps[0] >= pos)
                    return -1;
                match_byte = dst[pos - reps[0] - 1];
            }
            if (pos >= dst_cap)
                return -1;
            dst[pos] = decode_literal(&r, &d, pos, prev, prev_is_match, match_byte);
            pos++;
            state = state < 4 ? 0 : state < 10 ? state - 3 : state - 6;
            prev_is_match = 0;
        } else {
            uint32_t len;
            if (rd_bit(&r, &d.is_rep[state])) {
                /* Rep match: reusa distancia recente. */
                if (pos == 0)
                    return -1;
                if (!rd_bit(&r, &d.is_rep_g0[state])) {
                    if (!rd_bit(&r, &d.is_rep_long[state][pos_state])) {
                        state = state < 7 ? 9 : 11;
                        len = 1; /* short rep */
                        if (reps[0] >= pos || pos >= dst_cap)
                            return -1;
                        dst[pos] = dst[pos - reps[0] - 1];
                        pos++;
                        prev_is_match = 1;
                        continue;
                    }
                } else {
                    uint32_t dist;
                    if (!rd_bit(&r, &d.is_rep_g1[state])) {
                        dist = reps[1];
                    } else {
                        if (!rd_bit(&r, &d.is_rep_g2[state])) {
                            dist = reps[2];
                        } else {
                            dist = reps[3];
                            reps[3] = reps[2];
                        }
                        reps[2] = reps[1];
                    }
                    reps[1] = reps[0];
                    reps[0] = dist;
                }
                len = decode_len(&r, &d.rep_len_coder, pos_state) + MATCH_MIN_LEN;
                state = state < 7 ? 8 : 11;
            } else {
                /* Match novo: comprimento + distancia. */
                reps[3] = reps[2];
                reps[2] = reps[1];
                reps[1] = reps[0];
                len = decode_len(&r, &d.len_coder, pos_state) + MATCH_MIN_LEN;
                state = state < 7 ? 7 : 10;
                uint32_t len_state = len - MATCH_MIN_LEN;
                if (len_state >= NUM_LEN_TO_POS_STATES)
                    len_state = NUM_LEN_TO_POS_STATES - 1;
                uint32_t slot = rd_tree(&r, d.pos_slot[len_state], NUM_POS_SLOT_BITS);
                if (slot < 4) {
                    reps[0] = slot;
                } else {
                    unsigned direct_bits = (slot >> 1) - 1;
                    uint32_t dist = (2u + (slot & 1u)) << direct_bits;
                    if (slot >= END_POS_MODEL_INDEX) {
                        dist += rd_direct(&r, direct_bits - NUM_ALIGN_BITS) << NUM_ALIGN_BITS;
                        dist += rd_tree_rev(&r, d.align_dec, NUM_ALIGN_BITS);
                        if (dist == 0xFFFFFFFFu) {
                            /* Marcador de fim. */
                            if (declared >= 0 && pos != (size_t)declared)
                                return -1;
                            return (long)pos;
                        }
                    } else {
                        dist += rd_tree_rev(&r, d.spec_pos + dist - slot - 1, direct_bits);
                    }
                    reps[0] = dist;
                }
            }
            if (reps[0] >= pos && !(pos == 0 && reps[0] == 0))
                return -1; /* distancia alem do inicio (dict vazio no inicio) */
            if (reps[0] >= pos)
                return -1;
            if (len > dst_cap - pos)
                return -1;
            for (uint32_t i = 0; i < len; i++, pos++)
                dst[pos] = dst[pos - reps[0] - 1];
            prev_is_match = 1;
        }
        if (r.truncated)
            return -1;
    }
    if (r.truncated)
        return -1;
    return (long)pos;
}
