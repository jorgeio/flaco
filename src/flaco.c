/* flaco. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* FLAC encoder, written from RFC 9639. Section numbers in the comments are that document's.
 * Integer arithmetic only. See flaco.h for the interface and README.md for how it works.
 *
 * ---- Map of this file, in order (docs/SOURCE-MAP.md has more) ----
 *   small helpers ......... bit lengths, integer square roots, 62-bit division, 128-bit products
 *   MD5 of the audio ...... md5_pcm, md5_finish: the signature in STREAMINFO (8.2)
 *   bits out, CRC-16 ...... put, put_s, put_rice: the bit writer; the frame CRC (9.3)
 *   samples of a channel .. fetch, fetch16: left, right, mid or side, a chunk at a time
 *   first look ............ collect: fixed predictors' sums, wasted bits, constant, peak (Stat)
 *   Rice partitions ....... rice_est, choose_part: parameters and partition order from sums
 *   residuals ............. res_fixed, res_lpc16/32/64, res_split, res_wide, and res_pass
 *   linear prediction ..... autocorr, levinson, quantise, lpc_solve, try_lpc, plan_lpc
 *   one channel ........... plan (fixed, linear prediction or verbatim), refine (more tapers)
 *   writing ............... write_sub, frame_header, frame (the stereo choice), frame_end
 *   varying block size .... vb_search, vb_block (levels 9 and 10)
 *   the interface ......... setup (the memory layout), flaco_mem, flaco_init, flaco_encode...
 *   out of order .......... flaco_at, flaco_flush, flaco_hash, flaco_account (for flaco_mt.c)
 *
 * A block's way through: encode_block -> frame -> for each channel, or for the four kinds of a
 * stereo pair: collect (one pass over the samples) -> plan (cheap estimates first; exact sums
 * only for candidates that can still win) -> refine (levels 6 and up) -> write_sub, whose
 * res_pass(PASS_WRITE) writes the residual.
 *
 * ---- Glossary ----
 *   kind ...... the channel a subframe codes: 0..7 the input's channels, K_MID or K_SIDE (4.2)
 *   slot ...... a kind's row in LpcMem: 0 left (or the only channel), 1 right, 2 mid, 3 side
 *   wasted .... low bits that are zero in every sample of the block (9.2.2); shifted out first
 *   bsub ...... bits per sample of a subframe: the input's, one more for side, less wasted bits
 *   M ......... one more than the largest sample magnitude of a channel, wasted bits out
 *   verb ...... the bits of the verbatim subframe: the ceiling every other plan has to beat
 *   Plan ...... all that is needed to write one subframe, and its bits (estimated, or counted);
 *               of the candidates for a subframe, the one with the fewest bits is kept.
 *               FramePlan: a stereo frame's two plans (for the search over block sizes)
 *   Stat ...... what the first look over a channel found (collect)
 *   folded .... a residual r as Rice codes it, unsigned: 2r for r >= 0, -2r - 1 below (FOLD)
 *   partition sums  e->sums: the folded residuals added up per partition, first for the finest
 *               partition order a plan allows (pf), then for each coarser order, pairs added;
 *               choose_part picks the order (pord) and rice_param each partition's parameter
 *               from them alone, without looking at the residual again
 *   kmax ...... the largest Rice parameter used: 14 (4-bit parameters) for sources of 16 bits
 *               or fewer, else 30
 *   fixed point  predictor coefficients carry CF (52) fraction bits until quantise rounds them
 *               to `prec` bits with `shift` fraction bits, as written (9.2.6); reflection
 *               coefficients 62 fraction bits (levinson); taper weights 15 (1.0 is 32768);
 *               autocorrelations are of samples scaled by 2^(15 - sh) (autocorr), and levinson
 *               scales them up again by 2^sr
 *   n16, wide . which arithmetic a predictor's residual is worked out in (lpc_arith)
 *   serial, ready, held  which plan the partition sums and the stored residual belong to (see
 *               res_pass); c16, C16_HALVES, C16_WHOLE: the channel copy of the top levels and
 *               its key (see res_pass)
 *   tapers, gate  see refine; vbs: see vb_search
 *
 * Figures in the comments (percentages, "on a library of 72 tracks", "on a Cortex-M3") are the
 * developer's own measurements, made while the code was written, and kept as the reason for a
 * choice. They are not guarantees, and other music or machines will give other numbers. */
#include "flaco.h"
#include <string.h>

#define ORD FLACO_LPC_ORDER
#define HIST (ORD < 8 ? 8 : ORD) /* samples of history kept in front of the work area */
#define CHUNK FLACO_CHUNK
#define K_MID 8 /* channel kinds past the plain channels 0..7 */
#define K_SIDE 9
#define CF 52 /* fraction bits of predictor coefficients before they are quantised */
#define INF (~(uint64_t)0)
#define VBS(e) (FLACO_VARBLOCK && (e)->vbs) /* this stream's blocks vary in size */
#define VB_MIN 512                          /* the smallest block made by cutting one in two */
#define VB_DEPTH 5 /* and how often a block is cut at most: 32 frames from one */
typedef char vb_cuts_fit[(1 << VB_DEPTH) <= FLACO_MAX_CUTS ? 1 : -1];
#define VB_FRAME 96 /* bits a frame costs besides its subframes, about */
#ifndef VB_SPLIT    /* (a block is tried as two when its halves' predictors promise */
#define VB_SPLIT 9  /* 1/2^VB_SPLIT fewer bits than its own) */
#endif
typedef char chunk_ok[CHUNK >= 64 && CHUNK <= 4096 && ORD >= 0 && ORD <= 32 ? 1 : -1];
enum { T_CONST, T_VERB, T_FIXED, T_LPC };
enum { PASS_SUM, PASS_WRITE, PASS_COUNT, PASS_PEEK };

typedef struct {
    const int16_t *p16;
    const int32_t *p32;
    unsigned ch;
} Src;

/* what each level turns on: highest linear-prediction order (0: fixed predictors only), finest Rice
 * partition order, stereo (0 none; the pair of left, right, mid, side chosen 1 from the fixed
 * predictors' sums, 2 from what linear prediction promises for each, 3 from all four fully
 * planned), extra predictor orders tried, most bits of coefficient precision, more tapers (see
 * refine: 1 each half of the block gets a predictor of its own to try, 2 each third as well, 3 each
 * pair of thirds as well) and how much the parts' predictors have to promise before they are tried
 * (the halves' predictors together 1/2^(gate+1) fewer bits than the block's own; 0: always tried),
 * whether blocks may be cut in two (see vb_search; the number is how much the halves have to
 * promise before that is tried), block size. The precision given here is a ceiling: each predictor
 * gets the precision its block is worth (see lpc_solve), and for sources of 16 bits or fewer no
 * more than lets a decoder work in 32 bits by the rule it goes by (see try_lpc): small players
 * decode such files fastest. Levels 0-8 are named after flac's and are about as much work. 9 is the
 * smallest this encoder makes inside the streamable subset (section 7); 10 leaves the subset where
 * that is smaller: up to 48 kHz it uses predictor orders above 12 and blocks above 4608 samples,
 * which some players will not take (above 48 kHz the subset allows both, and 9 does what 10 does).
 */
/* clang-format off */
static const struct {
    uint8_t order, max_partition_order, stereo, search, prec, tapers, gate, split;
    uint16_t block;
} levels[11] = {
    /* order pmax  stereo  search  prec  tapers  gate      split   block     level */
    {     0,    3,      0,      0,    0,      0,    0,         0,   1152 },   /*  0 */
    {     0,    4,      1,      0,    0,      0,    0,         0,   1152 },   /*  1 */
    {     0,    6,      1,      0,    0,      0,    0,         0,   4096 },   /*  2 */
    {     6,    5,      1,      0,   15,      0,    0,         0,   4096 },   /*  3 */
    {     8,    5,      1,      0,   15,      0,    0,         0,   4096 },   /*  4 */
    {     8,    6,      2,      0,   15,      0,    0,         0,   4096 },   /*  5 */
    {     8,    6,      3,      0,   15,      2,    6,         0,   4096 },   /*  6 */
    {    12,    6,      2,      0,   15,      2,    6,         0,   4096 },   /*  7 */
    {    12,    6,      3,      0,   15,      3,   10,         0,   4096 },   /*  8 */
    {    12,    6,      3,      1,   15,      3,    0,  VB_SPLIT,   4096 },   /*  9 */
    {    32,    8,      3,      3,   15,      3,    0,  VB_SPLIT,  16384 },   /* 10 */
};
/* clang-format on */

/* ------------------------------------------------------------------ small helpers */

static int bitlen32(uint32_t v)
{
    int n = 0;
    if (v >> 16) {
        n += 16;
        v >>= 16;
    }
    if (v >> 8) {
        n += 8;
        v >>= 8;
    }
    if (v >> 4) {
        n += 4;
        v >>= 4;
    }
    if (v >> 2) {
        n += 2;
        v >>= 2;
    }
    if (v >> 1) {
        n += 1;
        v >>= 1;
    }
    return n + (int)v;
}
static int bitlen64(uint64_t v)
{
    return v >> 32 ? 32 + bitlen32((uint32_t)(v >> 32)) : bitlen32((uint32_t)v);
}
/* trailing zero bits of v; v != 0 */
static int ctz32(uint32_t v)
{
    int n = 0;
    while (!(v & 1)) {
        v >>= 1;
        n++;
    }
    return n;
}

/* square root of a 32-bit number, rounded down: one result bit a step, no branch on the data */
static uint32_t isqrt32(uint32_t v)
{
    uint32_t r = 0;
    for (uint32_t bit = (uint32_t)1 << 30; bit; bit >>= 2) {
        const uint32_t t = r + bit, m = 0 - (uint32_t)(v >= t);
        v -= t & m;
        r = (r >> 1) + (bit & m);
    }
    return r;
}
/* The same of a 64-bit number, a half at a time: the root of the upper half (the number first
 * shifted up an even count so that this root has all its 16 bits), then the lower 16 bits by one
 * division of what is left by twice that root, and a step back if that overshot by one. */
static uint32_t isqrt64(uint64_t v)
{
    if (!(v >> 32)) {
        return isqrt32((uint32_t)v);
    }
    const int sh = (64 - bitlen64(v)) & ~1;
    v <<= sh;
    const uint32_t a1 = (uint32_t)(v >> 32), s1 = isqrt32(a1), r1 = a1 - s1 * s1;
    const uint64_t num = ((uint64_t)r1 << 16) | ((v >> 16) & 0xFFFF);
    const uint32_t q = (uint32_t)(num >> 1) / s1; /* num / (2 s1); num is below 2^33 */
    const uint64_t u = num - (uint64_t)q * 2 * s1;
    uint64_t s = ((uint64_t)s1 << 16) + q;
    if (((u << 16) | (v & 0xFFFF)) < (uint64_t)q * q) {
        s--;
    }
    return (uint32_t)(s >> (sh >> 1));
}

/* num * 2^62 / den, rounded down, for num < den < 2^62: long division with 32-bit digits, each
 * digit guessed from the divisor's upper half and put right (Knuth, vol. 2, 4.3.1, algorithm D) */
static uint64_t div62(uint64_t num, uint64_t den)
{
    const int s = 64 - bitlen64(den); /* 2..63: the divisor's top bit goes to the top */
    const uint64_t v = den << s, v1 = v >> 32, v0 = (uint32_t)v, B = (uint64_t)1 << 32;
    const uint64_t hi = ((num >> 2) << s) | ((num << 62) >> (64 - s)), lo = (num << 62) << s;
    const uint64_t u1 = lo >> 32, u0 = (uint32_t)lo;
    uint64_t q1 = hi / v1, rh = hi - q1 * v1;
    while (q1 >= B || q1 * v0 > (rh << 32 | u1)) {
        q1--;
        rh += v1;
        if (rh >= B) {
            break;
        }
    }
    const uint64_t mid = (hi << 32 | u1) - q1 * v;
    uint64_t q0 = mid / v1;
    rh = mid - q0 * v1;
    while (q0 >= B || q0 * v0 > (rh << 32 | u0)) {
        q0--;
        rh += v1;
        if (rh >= B) {
            break;
        }
    }
    return (q1 << 32) + q0;
}

/* (a * b) >> sh for 1 <= sh <= 63, the product taken exactly (128 bits), rounded down */
static int64_t mulsh(int64_t a, int64_t b, int sh)
{
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    uint64_t a0 = (uint32_t)ua, a1 = ua >> 32, b0 = (uint32_t)ub, b1 = ub >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    uint64_t lo = (mid << 32) | (uint32_t)p00;
    uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    if (a < 0) {
        hi -= ub;
    }
    if (b < 0) {
        hi -= ua;
    }
    return (int64_t)((lo >> sh) | (hi << (64 - sh)));
}
/* the same product, all 128 bits */
static void mul128(int64_t a, int64_t b, uint64_t *hi_, uint64_t *lo_)
{
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    uint64_t a0 = (uint32_t)ua, a1 = ua >> 32, b0 = (uint32_t)ub, b1 = ub >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    if (a < 0) {
        hi -= ub;
    }
    if (b < 0) {
        hi -= ua;
    }
    *lo_ = (mid << 32) | (uint32_t)p00;
    *hi_ = hi;
}

/* ------------------------------------------------------------- MD5 of the audio (8.2; RFC 1321) */

static const uint32_t md5_k[64] = {
    0xD76AA478, 0xE8C7B756, 0x242070DB, 0xC1BDCEEE, 0xF57C0FAF, 0x4787C62A, 0xA8304613, 0xFD469501,
    0x698098D8, 0x8B44F7AF, 0xFFFF5BB1, 0x895CD7BE, 0x6B901122, 0xFD987193, 0xA679438E, 0x49B40821,
    0xF61E2562, 0xC040B340, 0x265E5A51, 0xE9B6C7AA, 0xD62F105D, 0x02441453, 0xD8A1E681, 0xE7D3FBC8,
    0x21E1CDE6, 0xC33707D6, 0xF4D50D87, 0x455A14ED, 0xA9E3E905, 0xFCEFA3F8, 0x676F02D9, 0x8D2A4C8A,
    0xFFFA3942, 0x8771F681, 0x6D9D6122, 0xFDE5380C, 0xA4BEEA44, 0x4BDECFA9, 0xF6BB4B60, 0xBEBFBC70,
    0x289B7EC6, 0xEAA127FA, 0xD4EF3085, 0x04881D05, 0xD9D4D039, 0xE6DB99E5, 0x1FA27CF8, 0xC4AC5665,
    0xF4292244, 0x432AFF97, 0xAB9423A7, 0xFC93A039, 0x655B59C3, 0x8F0CCC92, 0xFFEFF47D, 0x85845DD1,
    0x6FA87E4F, 0xFE2CE6E0, 0xA3014314, 0x4E0811A1, 0xF7537E82, 0xBD3AF235, 0x2AD7D2BB, 0xEB86D391,
};

#define ROL(v, r) ((v) << (r) | (v) >> (32 - (r)))
/* Each step waits for b, the value the step before it made; the four functions are written so
 * that b passes through as few operations as it can (in G the two halves share no bit, so their
 * sum is their OR, and the half without b can be added early) */
#define MD5_STEP(F, a, b, c, d, x, k, r)                                                           \
    {                                                                                              \
        a += (x) + (k);                                                                            \
        a += F(b, c, d);                                                                           \
        a = b + ROL(a, r);                                                                         \
    }
#define MD5_STEPG(a, b, c, d, x, k, r)                                                             \
    {                                                                                              \
        a += (x) + (k) + (c & ~d);                                                                 \
        a += (b & d);                                                                              \
        a = b + ROL(a, r);                                                                         \
    }
#define MD5_F(b, c, d) (d ^ (b & (c ^ d)))
#define MD5_H(b, c, d) (b ^ (c ^ d))
#define MD5_I(b, c, d) (c ^ (b | ~d))

static void md5_block(FlacoMd5 *m, const uint8_t *p)
{
    uint32_t w[16], a = m->a, b = m->b, c = m->c, d = m->d;
    for (int i = 0; i < 16; i++) {
        w[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 |
               (uint32_t)p[4 * i + 3] << 24;
    }
    for (int i = 0; i < 16; i += 4) {
        MD5_STEP(MD5_F, a, b, c, d, w[i], md5_k[i], 7)
        MD5_STEP(MD5_F, d, a, b, c, w[i + 1], md5_k[i + 1], 12)
        MD5_STEP(MD5_F, c, d, a, b, w[i + 2], md5_k[i + 2], 17)
        MD5_STEP(MD5_F, b, c, d, a, w[i + 3], md5_k[i + 3], 22)
    }
    for (int i = 16; i < 32; i += 4) {
        MD5_STEPG(a, b, c, d, w[(5 * i + 1) & 15], md5_k[i], 5)
        MD5_STEPG(d, a, b, c, w[(5 * i + 6) & 15], md5_k[i + 1], 9)
        MD5_STEPG(c, d, a, b, w[(5 * i + 11) & 15], md5_k[i + 2], 14)
        MD5_STEPG(b, c, d, a, w[(5 * i + 16) & 15], md5_k[i + 3], 20)
    }
    for (int i = 32; i < 48; i += 4) {
        MD5_STEP(MD5_H, a, b, c, d, w[(3 * i + 5) & 15], md5_k[i], 4)
        MD5_STEP(MD5_H, d, a, b, c, w[(3 * i + 8) & 15], md5_k[i + 1], 11)
        MD5_STEP(MD5_H, c, d, a, b, w[(3 * i + 11) & 15], md5_k[i + 2], 16)
        MD5_STEP(MD5_H, b, c, d, a, w[(3 * i + 14) & 15], md5_k[i + 3], 23)
    }
    for (int i = 48; i < 64; i += 4) {
        MD5_STEP(MD5_I, a, b, c, d, w[(7 * i) & 15], md5_k[i], 6)
        MD5_STEP(MD5_I, d, a, b, c, w[(7 * i + 7) & 15], md5_k[i + 1], 10)
        MD5_STEP(MD5_I, c, d, a, b, w[(7 * i + 14) & 15], md5_k[i + 2], 15)
        MD5_STEP(MD5_I, b, c, d, a, w[(7 * i + 21) & 15], md5_k[i + 3], 21)
    }
    m->a += a;
    m->b += b;
    m->c += c;
    m->d += d;
}

static void md5_bytes(FlacoMd5 *m, const uint8_t *p, size_t n)
{
    m->bytes += n;
    if (m->n) {
        size_t k = 64 - m->n;
        if (k > n) {
            k = n;
        }
        memcpy(m->buf + m->n, p, k);
        m->n += (uint32_t)k;
        p += k;
        n -= k;
        if (m->n < 64) {
            return;
        }
        md5_block(m, m->buf);
        m->n = 0;
    }
    for (; n >= 64; p += 64, n -= 64) {
        md5_block(m, p);
    }
    memcpy(m->buf, p, n);
    m->n = (uint32_t)n;
}

/* the samples as 8.2 wants them hashed: interleaved, little-endian, each sign-extended to whole
 * bytes */
static void md5_pcm(Flaco *e, const Src *s, uint32_t n)
{
    FlacoMd5 *m = &e->md5;
    size_t count = (size_t)n * s->ch;
    unsigned by = (e->bits + 7u) / 8;
    static const uint16_t one = 1;
    if (s->p16 && by == 2 && *(const uint8_t *)&one) {
        md5_bytes(m, (const uint8_t *)s->p16, count * 2);
        return;
    }
    /* a whole number of samples of 1..4 bytes, and on the larger machines of 64-byte blocks too,
     * which then go to the hash from here without another copy */
#if UINTPTR_MAX > 0xFFFFFFFFu
    uint8_t t[192];
#else
    uint8_t t[60];
#endif
    size_t i = 0;
#define MD5_RUN(P, PER, STORE)                                                                     \
    for (; i + (PER) <= count; i += (PER)) {                                                       \
        uint8_t *d = t;                                                                            \
        for (size_t j = 0; j < (PER); j++) {                                                       \
            const uint32_t v = (uint32_t)(P)[i + j];                                               \
            STORE                                                                                  \
        }                                                                                          \
        md5_bytes(m, t, sizeof t);                                                                 \
    }
    if (s->p16) {
        if (by == 2) {
            MD5_RUN(s->p16, sizeof t / 2, d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); d += 2;)
        } else {
            MD5_RUN(s->p16, sizeof t, *d++ = (uint8_t)v;)
        }
    } else {
        if (by == 2) {
            MD5_RUN(s->p32, sizeof t / 2, d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); d += 2;)
        } else if (by == 3) {
            MD5_RUN(s->p32, sizeof t / 3, d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8);
                    d[2] = (uint8_t)(v >> 16); d += 3;)
        } else if (by == 4) {
            MD5_RUN(s->p32, sizeof t / 4, d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8);
                    d[2] = (uint8_t)(v >> 16); d[3] = (uint8_t)(v >> 24); d += 4;)
        } else {
            MD5_RUN(s->p32, sizeof t, *d++ = (uint8_t)v;)
        }
    }
    for (; i < count; i++) { /* what is left of the block */
        const uint32_t v = s->p16 ? (uint32_t)s->p16[i] : (uint32_t)s->p32[i];
        for (unsigned j = 0; j < by; j++) {
            t[j] = (uint8_t)(v >> (8 * j));
        }
        md5_bytes(m, t, by);
    }
}

static void md5_finish(FlacoMd5 *m, uint8_t out[16])
{
    uint64_t bits = m->bytes * 8;
    uint8_t pad[72] = { 0x80 };
    size_t k = (m->n < 56 ? 56 : 120) - m->n;
    for (int i = 0; i < 8; i++) {
        pad[k + (size_t)i] = (uint8_t)(bits >> (8 * i));
    }
    md5_bytes(m, pad, k + 8);
    uint32_t v[4] = { m->a, m->b, m->c, m->d };
    for (int i = 0; i < 16; i++) {
        out[i] = (uint8_t)(v[i >> 2] >> (8 * (i & 3)));
    }
}

/* ------------------------------------------------------------------ bits out, CRC-16 (9.3) */

/* CRC-16 tables, polynomial x^16 + x^15 + x^2 + 1 (9.3). Row k: the CRC of one byte followed by
 * k zero bytes, so eight bytes can be taken in one step. FLACO_CRC_SLICES 1 keeps only the
 * first row (512 bytes instead of 4096) for small devices; the result is the same. */
#ifndef FLACO_CRC_SLICES
#define FLACO_CRC_SLICES 8
#endif
static const uint16_t crc16_tab[FLACO_CRC_SLICES][256] = {
    {
        0x0000, 0x8005, 0x800F, 0x000A, 0x801B, 0x001E, 0x0014, 0x8011, 0x8033, 0x0036, 0x003C,
        0x8039, 0x0028, 0x802D, 0x8027, 0x0022, 0x8063, 0x0066, 0x006C, 0x8069, 0x0078, 0x807D,
        0x8077, 0x0072, 0x0050, 0x8055, 0x805F, 0x005A, 0x804B, 0x004E, 0x0044, 0x8041, 0x80C3,
        0x00C6, 0x00CC, 0x80C9, 0x00D8, 0x80DD, 0x80D7, 0x00D2, 0x00F0, 0x80F5, 0x80FF, 0x00FA,
        0x80EB, 0x00EE, 0x00E4, 0x80E1, 0x00A0, 0x80A5, 0x80AF, 0x00AA, 0x80BB, 0x00BE, 0x00B4,
        0x80B1, 0x8093, 0x0096, 0x009C, 0x8099, 0x0088, 0x808D, 0x8087, 0x0082, 0x8183, 0x0186,
        0x018C, 0x8189, 0x0198, 0x819D, 0x8197, 0x0192, 0x01B0, 0x81B5, 0x81BF, 0x01BA, 0x81AB,
        0x01AE, 0x01A4, 0x81A1, 0x01E0, 0x81E5, 0x81EF, 0x01EA, 0x81FB, 0x01FE, 0x01F4, 0x81F1,
        0x81D3, 0x01D6, 0x01DC, 0x81D9, 0x01C8, 0x81CD, 0x81C7, 0x01C2, 0x0140, 0x8145, 0x814F,
        0x014A, 0x815B, 0x015E, 0x0154, 0x8151, 0x8173, 0x0176, 0x017C, 0x8179, 0x0168, 0x816D,
        0x8167, 0x0162, 0x8123, 0x0126, 0x012C, 0x8129, 0x0138, 0x813D, 0x8137, 0x0132, 0x0110,
        0x8115, 0x811F, 0x011A, 0x810B, 0x010E, 0x0104, 0x8101, 0x8303, 0x0306, 0x030C, 0x8309,
        0x0318, 0x831D, 0x8317, 0x0312, 0x0330, 0x8335, 0x833F, 0x033A, 0x832B, 0x032E, 0x0324,
        0x8321, 0x0360, 0x8365, 0x836F, 0x036A, 0x837B, 0x037E, 0x0374, 0x8371, 0x8353, 0x0356,
        0x035C, 0x8359, 0x0348, 0x834D, 0x8347, 0x0342, 0x03C0, 0x83C5, 0x83CF, 0x03CA, 0x83DB,
        0x03DE, 0x03D4, 0x83D1, 0x83F3, 0x03F6, 0x03FC, 0x83F9, 0x03E8, 0x83ED, 0x83E7, 0x03E2,
        0x83A3, 0x03A6, 0x03AC, 0x83A9, 0x03B8, 0x83BD, 0x83B7, 0x03B2, 0x0390, 0x8395, 0x839F,
        0x039A, 0x838B, 0x038E, 0x0384, 0x8381, 0x0280, 0x8285, 0x828F, 0x028A, 0x829B, 0x029E,
        0x0294, 0x8291, 0x82B3, 0x02B6, 0x02BC, 0x82B9, 0x02A8, 0x82AD, 0x82A7, 0x02A2, 0x82E3,
        0x02E6, 0x02EC, 0x82E9, 0x02F8, 0x82FD, 0x82F7, 0x02F2, 0x02D0, 0x82D5, 0x82DF, 0x02DA,
        0x82CB, 0x02CE, 0x02C4, 0x82C1, 0x8243, 0x0246, 0x024C, 0x8249, 0x0258, 0x825D, 0x8257,
        0x0252, 0x0270, 0x8275, 0x827F, 0x027A, 0x826B, 0x026E, 0x0264, 0x8261, 0x0220, 0x8225,
        0x822F, 0x022A, 0x823B, 0x023E, 0x0234, 0x8231, 0x8213, 0x0216, 0x021C, 0x8219, 0x0208,
        0x820D, 0x8207, 0x0202,
    },
#if FLACO_CRC_SLICES == 8
    {
        0x0000, 0x8603, 0x8C03, 0x0A00, 0x9803, 0x1E00, 0x1400, 0x9203, 0xB003, 0x3600, 0x3C00,
        0xBA03, 0x2800, 0xAE03, 0xA403, 0x2200, 0xE003, 0x6600, 0x6C00, 0xEA03, 0x7800, 0xFE03,
        0xF403, 0x7200, 0x5000, 0xD603, 0xDC03, 0x5A00, 0xC803, 0x4E00, 0x4400, 0xC203, 0x4003,
        0xC600, 0xCC00, 0x4A03, 0xD800, 0x5E03, 0x5403, 0xD200, 0xF000, 0x7603, 0x7C03, 0xFA00,
        0x6803, 0xEE00, 0xE400, 0x6203, 0xA000, 0x2603, 0x2C03, 0xAA00, 0x3803, 0xBE00, 0xB400,
        0x3203, 0x1003, 0x9600, 0x9C00, 0x1A03, 0x8800, 0x0E03, 0x0403, 0x8200, 0x8006, 0x0605,
        0x0C05, 0x8A06, 0x1805, 0x9E06, 0x9406, 0x1205, 0x3005, 0xB606, 0xBC06, 0x3A05, 0xA806,
        0x2E05, 0x2405, 0xA206, 0x6005, 0xE606, 0xEC06, 0x6A05, 0xF806, 0x7E05, 0x7405, 0xF206,
        0xD006, 0x5605, 0x5C05, 0xDA06, 0x4805, 0xCE06, 0xC406, 0x4205, 0xC005, 0x4606, 0x4C06,
        0xCA05, 0x5806, 0xDE05, 0xD405, 0x5206, 0x7006, 0xF605, 0xFC05, 0x7A06, 0xE805, 0x6E06,
        0x6406, 0xE205, 0x2006, 0xA605, 0xAC05, 0x2A06, 0xB805, 0x3E06, 0x3406, 0xB205, 0x9005,
        0x1606, 0x1C06, 0x9A05, 0x0806, 0x8E05, 0x8405, 0x0206, 0x8009, 0x060A, 0x0C0A, 0x8A09,
        0x180A, 0x9E09, 0x9409, 0x120A, 0x300A, 0xB609, 0xBC09, 0x3A0A, 0xA809, 0x2E0A, 0x240A,
        0xA209, 0x600A, 0xE609, 0xEC09, 0x6A0A, 0xF809, 0x7E0A, 0x740A, 0xF209, 0xD009, 0x560A,
        0x5C0A, 0xDA09, 0x480A, 0xCE09, 0xC409, 0x420A, 0xC00A, 0x4609, 0x4C09, 0xCA0A, 0x5809,
        0xDE0A, 0xD40A, 0x5209, 0x7009, 0xF60A, 0xFC0A, 0x7A09, 0xE80A, 0x6E09, 0x6409, 0xE20A,
        0x2009, 0xA60A, 0xAC0A, 0x2A09, 0xB80A, 0x3E09, 0x3409, 0xB20A, 0x900A, 0x1609, 0x1C09,
        0x9A0A, 0x0809, 0x8E0A, 0x840A, 0x0209, 0x000F, 0x860C, 0x8C0C, 0x0A0F, 0x980C, 0x1E0F,
        0x140F, 0x920C, 0xB00C, 0x360F, 0x3C0F, 0xBA0C, 0x280F, 0xAE0C, 0xA40C, 0x220F, 0xE00C,
        0x660F, 0x6C0F, 0xEA0C, 0x780F, 0xFE0C, 0xF40C, 0x720F, 0x500F, 0xD60C, 0xDC0C, 0x5A0F,
        0xC80C, 0x4E0F, 0x440F, 0xC20C, 0x400C, 0xC60F, 0xCC0F, 0x4A0C, 0xD80F, 0x5E0C, 0x540C,
        0xD20F, 0xF00F, 0x760C, 0x7C0C, 0xFA0F, 0x680C, 0xEE0F, 0xE40F, 0x620C, 0xA00F, 0x260C,
        0x2C0C, 0xAA0F, 0x380C, 0xBE0F, 0xB40F, 0x320C, 0x100C, 0x960F, 0x9C0F, 0x1A0C, 0x880F,
        0x0E0C, 0x040C, 0x820F,
    },
    {
        0x0000, 0x8017, 0x802B, 0x003C, 0x8053, 0x0044, 0x0078, 0x806F, 0x80A3, 0x00B4, 0x0088,
        0x809F, 0x00F0, 0x80E7, 0x80DB, 0x00CC, 0x8143, 0x0154, 0x0168, 0x817F, 0x0110, 0x8107,
        0x813B, 0x012C, 0x01E0, 0x81F7, 0x81CB, 0x01DC, 0x81B3, 0x01A4, 0x0198, 0x818F, 0x8283,
        0x0294, 0x02A8, 0x82BF, 0x02D0, 0x82C7, 0x82FB, 0x02EC, 0x0220, 0x8237, 0x820B, 0x021C,
        0x8273, 0x0264, 0x0258, 0x824F, 0x03C0, 0x83D7, 0x83EB, 0x03FC, 0x8393, 0x0384, 0x03B8,
        0x83AF, 0x8363, 0x0374, 0x0348, 0x835F, 0x0330, 0x8327, 0x831B, 0x030C, 0x8503, 0x0514,
        0x0528, 0x853F, 0x0550, 0x8547, 0x857B, 0x056C, 0x05A0, 0x85B7, 0x858B, 0x059C, 0x85F3,
        0x05E4, 0x05D8, 0x85CF, 0x0440, 0x8457, 0x846B, 0x047C, 0x8413, 0x0404, 0x0438, 0x842F,
        0x84E3, 0x04F4, 0x04C8, 0x84DF, 0x04B0, 0x84A7, 0x849B, 0x048C, 0x0780, 0x8797, 0x87AB,
        0x07BC, 0x87D3, 0x07C4, 0x07F8, 0x87EF, 0x8723, 0x0734, 0x0708, 0x871F, 0x0770, 0x8767,
        0x875B, 0x074C, 0x86C3, 0x06D4, 0x06E8, 0x86FF, 0x0690, 0x8687, 0x86BB, 0x06AC, 0x0660,
        0x8677, 0x864B, 0x065C, 0x8633, 0x0624, 0x0618, 0x860F, 0x8A03, 0x0A14, 0x0A28, 0x8A3F,
        0x0A50, 0x8A47, 0x8A7B, 0x0A6C, 0x0AA0, 0x8AB7, 0x8A8B, 0x0A9C, 0x8AF3, 0x0AE4, 0x0AD8,
        0x8ACF, 0x0B40, 0x8B57, 0x8B6B, 0x0B7C, 0x8B13, 0x0B04, 0x0B38, 0x8B2F, 0x8BE3, 0x0BF4,
        0x0BC8, 0x8BDF, 0x0BB0, 0x8BA7, 0x8B9B, 0x0B8C, 0x0880, 0x8897, 0x88AB, 0x08BC, 0x88D3,
        0x08C4, 0x08F8, 0x88EF, 0x8823, 0x0834, 0x0808, 0x881F, 0x0870, 0x8867, 0x885B, 0x084C,
        0x89C3, 0x09D4, 0x09E8, 0x89FF, 0x0990, 0x8987, 0x89BB, 0x09AC, 0x0960, 0x8977, 0x894B,
        0x095C, 0x8933, 0x0924, 0x0918, 0x890F, 0x0F00, 0x8F17, 0x8F2B, 0x0F3C, 0x8F53, 0x0F44,
        0x0F78, 0x8F6F, 0x8FA3, 0x0FB4, 0x0F88, 0x8F9F, 0x0FF0, 0x8FE7, 0x8FDB, 0x0FCC, 0x8E43,
        0x0E54, 0x0E68, 0x8E7F, 0x0E10, 0x8E07, 0x8E3B, 0x0E2C, 0x0EE0, 0x8EF7, 0x8ECB, 0x0EDC,
        0x8EB3, 0x0EA4, 0x0E98, 0x8E8F, 0x8D83, 0x0D94, 0x0DA8, 0x8DBF, 0x0DD0, 0x8DC7, 0x8DFB,
        0x0DEC, 0x0D20, 0x8D37, 0x8D0B, 0x0D1C, 0x8D73, 0x0D64, 0x0D58, 0x8D4F, 0x0CC0, 0x8CD7,
        0x8CEB, 0x0CFC, 0x8C93, 0x0C84, 0x0CB8, 0x8CAF, 0x8C63, 0x0C74, 0x0C48, 0x8C5F, 0x0C30,
        0x8C27, 0x8C1B, 0x0C0C,
    },
    {
        0x0000, 0x9403, 0xA803, 0x3C00, 0xD003, 0x4400, 0x7800, 0xEC03, 0x2003, 0xB400, 0x8800,
        0x1C03, 0xF000, 0x6403, 0x5803, 0xCC00, 0x4006, 0xD405, 0xE805, 0x7C06, 0x9005, 0x0406,
        0x3806, 0xAC05, 0x6005, 0xF406, 0xC806, 0x5C05, 0xB006, 0x2405, 0x1805, 0x8C06, 0x800C,
        0x140F, 0x280F, 0xBC0C, 0x500F, 0xC40C, 0xF80C, 0x6C0F, 0xA00F, 0x340C, 0x080C, 0x9C0F,
        0x700C, 0xE40F, 0xD80F, 0x4C0C, 0xC00A, 0x5409, 0x6809, 0xFC0A, 0x1009, 0x840A, 0xB80A,
        0x2C09, 0xE009, 0x740A, 0x480A, 0xDC09, 0x300A, 0xA409, 0x9809, 0x0C0A, 0x801D, 0x141E,
        0x281E, 0xBC1D, 0x501E, 0xC41D, 0xF81D, 0x6C1E, 0xA01E, 0x341D, 0x081D, 0x9C1E, 0x701D,
        0xE41E, 0xD81E, 0x4C1D, 0xC01B, 0x5418, 0x6818, 0xFC1B, 0x1018, 0x841B, 0xB81B, 0x2C18,
        0xE018, 0x741B, 0x481B, 0xDC18, 0x301B, 0xA418, 0x9818, 0x0C1B, 0x0011, 0x9412, 0xA812,
        0x3C11, 0xD012, 0x4411, 0x7811, 0xEC12, 0x2012, 0xB411, 0x8811, 0x1C12, 0xF011, 0x6412,
        0x5812, 0xCC11, 0x4017, 0xD414, 0xE814, 0x7C17, 0x9014, 0x0417, 0x3817, 0xAC14, 0x6014,
        0xF417, 0xC817, 0x5C14, 0xB017, 0x2414, 0x1814, 0x8C17, 0x803F, 0x143C, 0x283C, 0xBC3F,
        0x503C, 0xC43F, 0xF83F, 0x6C3C, 0xA03C, 0x343F, 0x083F, 0x9C3C, 0x703F, 0xE43C, 0xD83C,
        0x4C3F, 0xC039, 0x543A, 0x683A, 0xFC39, 0x103A, 0x8439, 0xB839, 0x2C3A, 0xE03A, 0x7439,
        0x4839, 0xDC3A, 0x3039, 0xA43A, 0x983A, 0x0C39, 0x0033, 0x9430, 0xA830, 0x3C33, 0xD030,
        0x4433, 0x7833, 0xEC30, 0x2030, 0xB433, 0x8833, 0x1C30, 0xF033, 0x6430, 0x5830, 0xCC33,
        0x4035, 0xD436, 0xE836, 0x7C35, 0x9036, 0x0435, 0x3835, 0xAC36, 0x6036, 0xF435, 0xC835,
        0x5C36, 0xB035, 0x2436, 0x1836, 0x8C35, 0x0022, 0x9421, 0xA821, 0x3C22, 0xD021, 0x4422,
        0x7822, 0xEC21, 0x2021, 0xB422, 0x8822, 0x1C21, 0xF022, 0x6421, 0x5821, 0xCC22, 0x4024,
        0xD427, 0xE827, 0x7C24, 0x9027, 0x0424, 0x3824, 0xAC27, 0x6027, 0xF424, 0xC824, 0x5C27,
        0xB024, 0x2427, 0x1827, 0x8C24, 0x802E, 0x142D, 0x282D, 0xBC2E, 0x502D, 0xC42E, 0xF82E,
        0x6C2D, 0xA02D, 0x342E, 0x082E, 0x9C2D, 0x702E, 0xE42D, 0xD82D, 0x4C2E, 0xC028, 0x542B,
        0x682B, 0xFC28, 0x102B, 0x8428, 0xB828, 0x2C2B, 0xE02B, 0x7428, 0x4828, 0xDC2B, 0x3028,
        0xA42B, 0x982B, 0x0C28,
    },
    {
        0x0000, 0x807B, 0x80F3, 0x0088, 0x81E3, 0x0198, 0x0110, 0x816B, 0x83C3, 0x03B8, 0x0330,
        0x834B, 0x0220, 0x825B, 0x82D3, 0x02A8, 0x8783, 0x07F8, 0x0770, 0x870B, 0x0660, 0x861B,
        0x8693, 0x06E8, 0x0440, 0x843B, 0x84B3, 0x04C8, 0x85A3, 0x05D8, 0x0550, 0x852B, 0x8F03,
        0x0F78, 0x0FF0, 0x8F8B, 0x0EE0, 0x8E9B, 0x8E13, 0x0E68, 0x0CC0, 0x8CBB, 0x8C33, 0x0C48,
        0x8D23, 0x0D58, 0x0DD0, 0x8DAB, 0x0880, 0x88FB, 0x8873, 0x0808, 0x8963, 0x0918, 0x0990,
        0x89EB, 0x8B43, 0x0B38, 0x0BB0, 0x8BCB, 0x0AA0, 0x8ADB, 0x8A53, 0x0A28, 0x9E03, 0x1E78,
        0x1EF0, 0x9E8B, 0x1FE0, 0x9F9B, 0x9F13, 0x1F68, 0x1DC0, 0x9DBB, 0x9D33, 0x1D48, 0x9C23,
        0x1C58, 0x1CD0, 0x9CAB, 0x1980, 0x99FB, 0x9973, 0x1908, 0x9863, 0x1818, 0x1890, 0x98EB,
        0x9A43, 0x1A38, 0x1AB0, 0x9ACB, 0x1BA0, 0x9BDB, 0x9B53, 0x1B28, 0x1100, 0x917B, 0x91F3,
        0x1188, 0x90E3, 0x1098, 0x1010, 0x906B, 0x92C3, 0x12B8, 0x1230, 0x924B, 0x1320, 0x935B,
        0x93D3, 0x13A8, 0x9683, 0x16F8, 0x1670, 0x960B, 0x1760, 0x971B, 0x9793, 0x17E8, 0x1540,
        0x953B, 0x95B3, 0x15C8, 0x94A3, 0x14D8, 0x1450, 0x942B, 0xBC03, 0x3C78, 0x3CF0, 0xBC8B,
        0x3DE0, 0xBD9B, 0xBD13, 0x3D68, 0x3FC0, 0xBFBB, 0xBF33, 0x3F48, 0xBE23, 0x3E58, 0x3ED0,
        0xBEAB, 0x3B80, 0xBBFB, 0xBB73, 0x3B08, 0xBA63, 0x3A18, 0x3A90, 0xBAEB, 0xB843, 0x3838,
        0x38B0, 0xB8CB, 0x39A0, 0xB9DB, 0xB953, 0x3928, 0x3300, 0xB37B, 0xB3F3, 0x3388, 0xB2E3,
        0x3298, 0x3210, 0xB26B, 0xB0C3, 0x30B8, 0x3030, 0xB04B, 0x3120, 0xB15B, 0xB1D3, 0x31A8,
        0xB483, 0x34F8, 0x3470, 0xB40B, 0x3560, 0xB51B, 0xB593, 0x35E8, 0x3740, 0xB73B, 0xB7B3,
        0x37C8, 0xB6A3, 0x36D8, 0x3650, 0xB62B, 0x2200, 0xA27B, 0xA2F3, 0x2288, 0xA3E3, 0x2398,
        0x2310, 0xA36B, 0xA1C3, 0x21B8, 0x2130, 0xA14B, 0x2020, 0xA05B, 0xA0D3, 0x20A8, 0xA583,
        0x25F8, 0x2570, 0xA50B, 0x2460, 0xA41B, 0xA493, 0x24E8, 0x2640, 0xA63B, 0xA6B3, 0x26C8,
        0xA7A3, 0x27D8, 0x2750, 0xA72B, 0xAD03, 0x2D78, 0x2DF0, 0xAD8B, 0x2CE0, 0xAC9B, 0xAC13,
        0x2C68, 0x2EC0, 0xAEBB, 0xAE33, 0x2E48, 0xAF23, 0x2F58, 0x2FD0, 0xAFAB, 0x2A80, 0xAAFB,
        0xAA73, 0x2A08, 0xAB63, 0x2B18, 0x2B90, 0xABEB, 0xA943, 0x2938, 0x29B0, 0xA9CB, 0x28A0,
        0xA8DB, 0xA853, 0x2828,
    },
    {
        0x0000, 0xF803, 0x7003, 0x8800, 0xE006, 0x1805, 0x9005, 0x6806, 0x4009, 0xB80A, 0x300A,
        0xC809, 0xA00F, 0x580C, 0xD00C, 0x280F, 0x8012, 0x7811, 0xF011, 0x0812, 0x6014, 0x9817,
        0x1017, 0xE814, 0xC01B, 0x3818, 0xB018, 0x481B, 0x201D, 0xD81E, 0x501E, 0xA81D, 0x8021,
        0x7822, 0xF022, 0x0821, 0x6027, 0x9824, 0x1024, 0xE827, 0xC028, 0x382B, 0xB02B, 0x4828,
        0x202E, 0xD82D, 0x502D, 0xA82E, 0x0033, 0xF830, 0x7030, 0x8833, 0xE035, 0x1836, 0x9036,
        0x6835, 0x403A, 0xB839, 0x3039, 0xC83A, 0xA03C, 0x583F, 0xD03F, 0x283C, 0x8047, 0x7844,
        0xF044, 0x0847, 0x6041, 0x9842, 0x1042, 0xE841, 0xC04E, 0x384D, 0xB04D, 0x484E, 0x2048,
        0xD84B, 0x504B, 0xA848, 0x0055, 0xF856, 0x7056, 0x8855, 0xE053, 0x1850, 0x9050, 0x6853,
        0x405C, 0xB85F, 0x305F, 0xC85C, 0xA05A, 0x5859, 0xD059, 0x285A, 0x0066, 0xF865, 0x7065,
        0x8866, 0xE060, 0x1863, 0x9063, 0x6860, 0x406F, 0xB86C, 0x306C, 0xC86F, 0xA069, 0x586A,
        0xD06A, 0x2869, 0x8074, 0x7877, 0xF077, 0x0874, 0x6072, 0x9871, 0x1071, 0xE872, 0xC07D,
        0x387E, 0xB07E, 0x487D, 0x207B, 0xD878, 0x5078, 0xA87B, 0x808B, 0x7888, 0xF088, 0x088B,
        0x608D, 0x988E, 0x108E, 0xE88D, 0xC082, 0x3881, 0xB081, 0x4882, 0x2084, 0xD887, 0x5087,
        0xA884, 0x0099, 0xF89A, 0x709A, 0x8899, 0xE09F, 0x189C, 0x909C, 0x689F, 0x4090, 0xB893,
        0x3093, 0xC890, 0xA096, 0x5895, 0xD095, 0x2896, 0x00AA, 0xF8A9, 0x70A9, 0x88AA, 0xE0AC,
        0x18AF, 0x90AF, 0x68AC, 0x40A3, 0xB8A0, 0x30A0, 0xC8A3, 0xA0A5, 0x58A6, 0xD0A6, 0x28A5,
        0x80B8, 0x78BB, 0xF0BB, 0x08B8, 0x60BE, 0x98BD, 0x10BD, 0xE8BE, 0xC0B1, 0x38B2, 0xB0B2,
        0x48B1, 0x20B7, 0xD8B4, 0x50B4, 0xA8B7, 0x00CC, 0xF8CF, 0x70CF, 0x88CC, 0xE0CA, 0x18C9,
        0x90C9, 0x68CA, 0x40C5, 0xB8C6, 0x30C6, 0xC8C5, 0xA0C3, 0x58C0, 0xD0C0, 0x28C3, 0x80DE,
        0x78DD, 0xF0DD, 0x08DE, 0x60D8, 0x98DB, 0x10DB, 0xE8D8, 0xC0D7, 0x38D4, 0xB0D4, 0x48D7,
        0x20D1, 0xD8D2, 0x50D2, 0xA8D1, 0x80ED, 0x78EE, 0xF0EE, 0x08ED, 0x60EB, 0x98E8, 0x10E8,
        0xE8EB, 0xC0E4, 0x38E7, 0xB0E7, 0x48E4, 0x20E2, 0xD8E1, 0x50E1, 0xA8E2, 0x00FF, 0xF8FC,
        0x70FC, 0x88FF, 0xE0F9, 0x18FA, 0x90FA, 0x68F9, 0x40F6, 0xB8F5, 0x30F5, 0xC8F6, 0xA0F0,
        0x58F3, 0xD0F3, 0x28F0,
    },
    {
        0x0000, 0x8113, 0x8223, 0x0330, 0x8443, 0x0550, 0x0660, 0x8773, 0x8883, 0x0990, 0x0AA0,
        0x8BB3, 0x0CC0, 0x8DD3, 0x8EE3, 0x0FF0, 0x9103, 0x1010, 0x1320, 0x9233, 0x1540, 0x9453,
        0x9763, 0x1670, 0x1980, 0x9893, 0x9BA3, 0x1AB0, 0x9DC3, 0x1CD0, 0x1FE0, 0x9EF3, 0xA203,
        0x2310, 0x2020, 0xA133, 0x2640, 0xA753, 0xA463, 0x2570, 0x2A80, 0xAB93, 0xA8A3, 0x29B0,
        0xAEC3, 0x2FD0, 0x2CE0, 0xADF3, 0x3300, 0xB213, 0xB123, 0x3030, 0xB743, 0x3650, 0x3560,
        0xB473, 0xBB83, 0x3A90, 0x39A0, 0xB8B3, 0x3FC0, 0xBED3, 0xBDE3, 0x3CF0, 0xC403, 0x4510,
        0x4620, 0xC733, 0x4040, 0xC153, 0xC263, 0x4370, 0x4C80, 0xCD93, 0xCEA3, 0x4FB0, 0xC8C3,
        0x49D0, 0x4AE0, 0xCBF3, 0x5500, 0xD413, 0xD723, 0x5630, 0xD143, 0x5050, 0x5360, 0xD273,
        0xDD83, 0x5C90, 0x5FA0, 0xDEB3, 0x59C0, 0xD8D3, 0xDBE3, 0x5AF0, 0x6600, 0xE713, 0xE423,
        0x6530, 0xE243, 0x6350, 0x6060, 0xE173, 0xEE83, 0x6F90, 0x6CA0, 0xEDB3, 0x6AC0, 0xEBD3,
        0xE8E3, 0x69F0, 0xF703, 0x7610, 0x7520, 0xF433, 0x7340, 0xF253, 0xF163, 0x7070, 0x7F80,
        0xFE93, 0xFDA3, 0x7CB0, 0xFBC3, 0x7AD0, 0x79E0, 0xF8F3, 0x0803, 0x8910, 0x8A20, 0x0B33,
        0x8C40, 0x0D53, 0x0E63, 0x8F70, 0x8080, 0x0193, 0x02A3, 0x83B0, 0x04C3, 0x85D0, 0x86E0,
        0x07F3, 0x9900, 0x1813, 0x1B23, 0x9A30, 0x1D43, 0x9C50, 0x9F60, 0x1E73, 0x1183, 0x9090,
        0x93A0, 0x12B3, 0x95C0, 0x14D3, 0x17E3, 0x96F0, 0xAA00, 0x2B13, 0x2823, 0xA930, 0x2E43,
        0xAF50, 0xAC60, 0x2D73, 0x2283, 0xA390, 0xA0A0, 0x21B3, 0xA6C0, 0x27D3, 0x24E3, 0xA5F0,
        0x3B03, 0xBA10, 0xB920, 0x3833, 0xBF40, 0x3E53, 0x3D63, 0xBC70, 0xB380, 0x3293, 0x31A3,
        0xB0B0, 0x37C3, 0xB6D0, 0xB5E0, 0x34F3, 0xCC00, 0x4D13, 0x4E23, 0xCF30, 0x4843, 0xC950,
        0xCA60, 0x4B73, 0x4483, 0xC590, 0xC6A0, 0x47B3, 0xC0C0, 0x41D3, 0x42E3, 0xC3F0, 0x5D03,
        0xDC10, 0xDF20, 0x5E33, 0xD940, 0x5853, 0x5B63, 0xDA70, 0xD580, 0x5493, 0x57A3, 0xD6B0,
        0x51C3, 0xD0D0, 0xD3E0, 0x52F3, 0x6E03, 0xEF10, 0xEC20, 0x6D33, 0xEA40, 0x6B53, 0x6863,
        0xE970, 0xE680, 0x6793, 0x64A3, 0xE5B0, 0x62C3, 0xE3D0, 0xE0E0, 0x61F3, 0xFF00, 0x7E13,
        0x7D23, 0xFC30, 0x7B43, 0xFA50, 0xF960, 0x7873, 0x7783, 0xF690, 0xF5A0, 0x74B3, 0xF3C0,
        0x72D3, 0x71E3, 0xF0F0,
    },
    {
        0x0000, 0x1006, 0x200C, 0x300A, 0x4018, 0x501E, 0x6014, 0x7012, 0x8030, 0x9036, 0xA03C,
        0xB03A, 0xC028, 0xD02E, 0xE024, 0xF022, 0x8065, 0x9063, 0xA069, 0xB06F, 0xC07D, 0xD07B,
        0xE071, 0xF077, 0x0055, 0x1053, 0x2059, 0x305F, 0x404D, 0x504B, 0x6041, 0x7047, 0x80CF,
        0x90C9, 0xA0C3, 0xB0C5, 0xC0D7, 0xD0D1, 0xE0DB, 0xF0DD, 0x00FF, 0x10F9, 0x20F3, 0x30F5,
        0x40E7, 0x50E1, 0x60EB, 0x70ED, 0x00AA, 0x10AC, 0x20A6, 0x30A0, 0x40B2, 0x50B4, 0x60BE,
        0x70B8, 0x809A, 0x909C, 0xA096, 0xB090, 0xC082, 0xD084, 0xE08E, 0xF088, 0x819B, 0x919D,
        0xA197, 0xB191, 0xC183, 0xD185, 0xE18F, 0xF189, 0x01AB, 0x11AD, 0x21A7, 0x31A1, 0x41B3,
        0x51B5, 0x61BF, 0x71B9, 0x01FE, 0x11F8, 0x21F2, 0x31F4, 0x41E6, 0x51E0, 0x61EA, 0x71EC,
        0x81CE, 0x91C8, 0xA1C2, 0xB1C4, 0xC1D6, 0xD1D0, 0xE1DA, 0xF1DC, 0x0154, 0x1152, 0x2158,
        0x315E, 0x414C, 0x514A, 0x6140, 0x7146, 0x8164, 0x9162, 0xA168, 0xB16E, 0xC17C, 0xD17A,
        0xE170, 0xF176, 0x8131, 0x9137, 0xA13D, 0xB13B, 0xC129, 0xD12F, 0xE125, 0xF123, 0x0101,
        0x1107, 0x210D, 0x310B, 0x4119, 0x511F, 0x6115, 0x7113, 0x8333, 0x9335, 0xA33F, 0xB339,
        0xC32B, 0xD32D, 0xE327, 0xF321, 0x0303, 0x1305, 0x230F, 0x3309, 0x431B, 0x531D, 0x6317,
        0x7311, 0x0356, 0x1350, 0x235A, 0x335C, 0x434E, 0x5348, 0x6342, 0x7344, 0x8366, 0x9360,
        0xA36A, 0xB36C, 0xC37E, 0xD378, 0xE372, 0xF374, 0x03FC, 0x13FA, 0x23F0, 0x33F6, 0x43E4,
        0x53E2, 0x63E8, 0x73EE, 0x83CC, 0x93CA, 0xA3C0, 0xB3C6, 0xC3D4, 0xD3D2, 0xE3D8, 0xF3DE,
        0x8399, 0x939F, 0xA395, 0xB393, 0xC381, 0xD387, 0xE38D, 0xF38B, 0x03A9, 0x13AF, 0x23A5,
        0x33A3, 0x43B1, 0x53B7, 0x63BD, 0x73BB, 0x02A8, 0x12AE, 0x22A4, 0x32A2, 0x42B0, 0x52B6,
        0x62BC, 0x72BA, 0x8298, 0x929E, 0xA294, 0xB292, 0xC280, 0xD286, 0xE28C, 0xF28A, 0x82CD,
        0x92CB, 0xA2C1, 0xB2C7, 0xC2D5, 0xD2D3, 0xE2D9, 0xF2DF, 0x02FD, 0x12FB, 0x22F1, 0x32F7,
        0x42E5, 0x52E3, 0x62E9, 0x72EF, 0x8267, 0x9261, 0xA26B, 0xB26D, 0xC27F, 0xD279, 0xE273,
        0xF275, 0x0257, 0x1251, 0x225B, 0x325D, 0x424F, 0x5249, 0x6243, 0x7245, 0x0202, 0x1204,
        0x220E, 0x3208, 0x421A, 0x521C, 0x6216, 0x7210, 0x8232, 0x9234, 0xA23E, 0xB238, 0xC22A,
        0xD22C, 0xE226, 0xF220,
    },
#endif
};

/* the frame's CRC-16 follows the bytes as they leave the bit writer: no frame is ever held whole */
static void crc_pending(Flaco *e)
{
    uint32_t c = e->crc, i = e->crc_from;
    const uint8_t *p = e->buf;
#if FLACO_CRC_SLICES == 8
    for (; i + 8 <= e->n; i += 8) {
        c = crc16_tab[7][(c >> 8) ^ p[i]] ^ crc16_tab[6][(c & 0xFF) ^ p[i + 1]] ^
            crc16_tab[5][p[i + 2]] ^ crc16_tab[4][p[i + 3]] ^ crc16_tab[3][p[i + 4]] ^
            crc16_tab[2][p[i + 5]] ^ crc16_tab[1][p[i + 6]] ^ crc16_tab[0][p[i + 7]];
    }
#endif
    for (; i < e->n; i++) {
        c = ((c << 8) ^ crc16_tab[0][(c >> 8) ^ p[i]]) & 0xFFFF;
    }
    e->crc = c;
    e->crc_from = e->n;
}
static void out_flush(Flaco *e)
{
    crc_pending(e);
    if (e->n && !e->err && e->write(e->user, e->buf, e->n)) {
        e->err = FLACO_ERR_IO;
    }
    e->n = 0;
    e->crc_from = 0;
}
/* n bits, 1..32, most significant first; v has no bits above them */
static inline void put(Flaco *e, uint32_t v, int n)
{
    e->acc = e->acc << n | v;
    e->fill += (uint32_t)n;
    if (e->fill >= 32) {
        e->fill -= 32;
        uint32_t w = (uint32_t)(e->acc >> e->fill);
        if (e->n + 4 > FLACO_BUF) {
            out_flush(e);
        }
        uint8_t *p = e->buf + e->n;
        p[0] = (uint8_t)(w >> 24);
        p[1] = (uint8_t)(w >> 16);
        p[2] = (uint8_t)(w >> 8);
        p[3] = (uint8_t)w;
        e->n += 4;
        e->bytes += 4;
    }
}
static inline void put_s(Flaco *e, int32_t v, int n)
{
    put(e, n >= 32 ? (uint32_t)v : (uint32_t)v & (((uint32_t)1 << n) - 1), n);
}

/* n residuals with Rice parameter k (9.2.7.2): each folded, its high part in unary (zeros, then a
 * one), then k low bits. The bit writer's state is held in locals for the length of the run. On
 * 64-bit machines the codes go two at a time (the two joined first, so that the writer's own
 * state is touched once for both), each pair followed by a store of the eight bytes it may have
 * completed and a step of however many it did: no branch that depends on the data. */
#if UINTPTR_MAX > 0xFFFFFFFFu
#define RICE_STORE                                                                                 \
    do {                                                                                           \
        if (at > FLACO_BUF - 8) {                                                                  \
            e->bytes += at - e->n;                                                                 \
            e->n = at;                                                                             \
            out_flush(e);                                                                          \
            at = 0;                                                                                \
        }                                                                                          \
        const uint64_t v = acc << (64 - fill); /* (fill is 1..63 here) */                          \
        uint8_t *p = e->buf + at;                                                                  \
        p[0] = (uint8_t)(v >> 56);                                                                 \
        p[1] = (uint8_t)(v >> 48);                                                                 \
        p[2] = (uint8_t)(v >> 40);                                                                 \
        p[3] = (uint8_t)(v >> 32);                                                                 \
        p[4] = (uint8_t)(v >> 24);                                                                 \
        p[5] = (uint8_t)(v >> 16);                                                                 \
        p[6] = (uint8_t)(v >> 8);                                                                  \
        p[7] = (uint8_t)v;                                                                         \
        at += fill >> 3;                                                                           \
        fill &= 7;                                                                                 \
    } while (0)
#define RICE_DRAIN                                                                                 \
    while (fill >= 8) {                                                                            \
        fill -= 8;                                                                                 \
        if (at == FLACO_BUF) {                                                                     \
            e->bytes += at - e->n;                                                                 \
            e->n = at;                                                                             \
            out_flush(e);                                                                          \
            at = 0;                                                                                \
        }                                                                                          \
        e->buf[at++] = (uint8_t)(acc >> fill);                                                     \
    }
#else
#define RICE_STORE                                                                                 \
    do {                                                                                           \
        if (fill >= 32) {                                                                          \
            fill -= 32;                                                                            \
            uint32_t w = (uint32_t)(acc >> fill);                                                  \
            if (at + 4 > FLACO_BUF) {                                                              \
                e->bytes += at - e->n;                                                             \
                e->n = at;                                                                         \
                out_flush(e);                                                                      \
                at = 0;                                                                            \
            }                                                                                      \
            uint8_t *p = e->buf + at;                                                              \
            p[0] = (uint8_t)(w >> 24);                                                             \
            p[1] = (uint8_t)(w >> 16);                                                             \
            p[2] = (uint8_t)(w >> 8);                                                              \
            p[3] = (uint8_t)w;                                                                     \
            at += 4;                                                                               \
        }                                                                                          \
    } while (0)
#define RICE_DRAIN
#endif
static void put_rice(Flaco *e, const int32_t *r, uint32_t n, int k)
{
    uint64_t acc = e->acc;
    uint32_t fill = e->fill, at = e->n, i = 0;
    const uint32_t mask = ((uint32_t)1 << k) - 1, top = (uint32_t)1 << k;
    RICE_DRAIN
    while (i < n) {
#if UINTPTR_MAX > 0xFFFFFFFFu
        if (i + 1 < n) {
            const uint32_t z0 = ((uint32_t)r[i] << 1) ^ (uint32_t)(r[i] >> 31),
                           z1 = ((uint32_t)r[i + 1] << 1) ^ (uint32_t)(r[i + 1] >> 31);
            const uint32_t l0 = (z0 >> k) + 1 + (uint32_t)k, l1 = (z1 >> k) + 1 + (uint32_t)k;
            if (l0 + l1 <= 56) { /* (nearly always) */
                acc = acc << (l0 + l1) | (uint64_t)(top | (z0 & mask)) << l1 | (top | (z1 & mask));
                fill += l0 + l1;
                RICE_STORE;
                i += 2;
                continue;
            }
        }
#endif
        const uint32_t z = ((uint32_t)r[i] << 1) ^ (uint32_t)(r[i] >> 31);
        uint32_t q = z >> k;
        const uint32_t len = q + 1 + (uint32_t)k;
        i++;
        if (len > 32) { /* rare: a long run of zeros first */
            e->acc = acc;
            e->fill = fill;
            e->bytes += at - e->n;
            e->n = at;
            for (; q >= 32; q -= 32) {
                put(e, 0, 32);
            }
            put(e, 1, (int)q + 1);
            if (k) {
                put(e, z & mask, k);
            }
            acc = e->acc;
            fill = e->fill;
            at = e->n;
            RICE_DRAIN
            continue;
        }
        acc = acc << len | top | (z & mask);
        fill += len;
        RICE_STORE;
    }
    e->acc = acc;
    e->fill = fill;
    e->bytes += at - e->n;
    e->n = at;
}

/* ------------------------------------------------------------------ the samples of one channel */

/* n samples from sample `pos` on of the left, right, mid or side channel (4.2), shifted right by
 * sh. (The loops count in size_t: with a 32-bit count a compiler has to allow for 2 * i wrapping
 * round, and then cannot take the samples a vector at a time.) */
#define FETCH(T, P, EXPR)                                                                          \
    do {                                                                                           \
        const T *const p = (P);                                                                    \
        for (size_t i = 0; i < n; i++)                                                             \
            d[i] = EXPR;                                                                           \
    } while (0)
#define FETCH_ALL(D)                                                                               \
    const size_t C = s->ch;                                                                        \
    if (s->p16) {                                                                                  \
        const int16_t *const b = s->p16 + (size_t)pos * C;                                         \
        if (kind < K_MID) {                                                                        \
            if (C == 2)                                                                            \
                FETCH(int16_t, b + kind, (D)(p[2 * i] >> sh));                                     \
            else                                                                                   \
                FETCH(int16_t, b + kind, (D)(p[i * C] >> sh));                                     \
        } else if (kind == K_MID)                                                                  \
            FETCH(int16_t, b, (D)(((p[2 * i] + p[2 * i + 1]) >> 1) >> sh));                        \
        else                                                                                       \
            FETCH(int16_t, b, (D)((p[2 * i] - p[2 * i + 1]) >> sh));                               \
    } else {                                                                                       \
        const int32_t *const b = s->p32 + (size_t)pos * C;                                         \
        if (kind < K_MID) {                                                                        \
            if (C == 2)                                                                            \
                FETCH(int32_t, b + kind, (D)(p[2 * i] >> sh));                                     \
            else                                                                                   \
                FETCH(int32_t, b + kind, (D)(p[i * C] >> sh));                                     \
        } else if (kind == K_MID)                                                                  \
            FETCH(int32_t, b,                                                                      \
                  (D)(((p[2 * i] >> 1) + (p[2 * i + 1] >> 1) + (p[2 * i] & p[2 * i + 1] & 1)) >>   \
                      sh));                                                                        \
        else                                                                                       \
            FETCH(int32_t, b, (D)((int32_t)((uint32_t)p[2 * i] - (uint32_t)p[2 * i + 1]) >> sh));  \
    }
static void fetch(const Src *s, int kind, uint32_t pos, uint32_t n, int sh, int32_t *restrict d)
{
    FETCH_ALL(int32_t)
}
#if FLACO_NARROW
/* the same into 16 bits, for a channel whose samples are known to fit */
static void fetch16(const Src *s, int kind, uint32_t pos, uint32_t n, int sh, int16_t *restrict d)
{
    FETCH_ALL(int16_t)
}
#endif

/* ------------------------------------------------------------------ first look at a channel */

/* What one pass over a channel's block finds out: for each fixed predictor (9.2.5) the sum of its
 * residual's magnitudes, whether the channel is constant, how many low bits are always zero
 * (wasted bits, 9.2.2), how large the samples get. part[]: the bits each fixed predictor's
 * residual should take if every stretch of CHUNK samples had its own Rice parameter. A block that
 * is quiet in one place and loud in another costs far less than its total suggests, and without
 * this the fixed predictors lost such blocks to linear prediction unseen (found on a library
 * track where flac's file was 0.4% smaller: it had fixed predictors in 600 subframes, ours 120). */
typedef struct {
    uint64_t sum[5], big[5], part[5];
    uint32_t orv, mag, ne;
    int32_t first;
} Stat;

static inline uint64_t abs64(int64_t v)
{
    return v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
}

/* sample t < 4 of the block: only the predictors that have their history yet */
static void stat_head(const int32_t *p, uint32_t t, Stat *st)
{
    int64_t d[4], a = p[0];
    d[0] = a;
    d[1] = t >= 1 ? a - p[-1] : 0;
    d[2] = t >= 2 ? a - 2 * (int64_t)p[-1] + p[-2] : 0;
    d[3] = t >= 3 ? a - 3 * (int64_t)p[-1] + 3 * (int64_t)p[-2] - p[-3] : 0;
    for (uint32_t k = 0; k <= t; k++) {
        uint64_t u = abs64(d[k]);
        st->sum[k] += u;
        st->big[k] |= u;
    }
    st->orv |= (uint32_t)p[0];
    st->mag |= (uint32_t)(p[0] ^ (p[0] >> 31));
    st->ne |= (uint32_t)(p[0] ^ st->first);
}

/* the rest, when 32-bit sums of up to `lim` residuals cannot overflow (frames of 26 bits or
 * fewer) */
static void stat_narrow(const int32_t *p, uint32_t n, uint32_t lim, Stat *st)
{
    uint32_t orv = st->orv, mag = st->mag, ne = st->ne;
    const int32_t first = st->first;
    while (n) {
        uint32_t m = n < lim ? n : lim, s0 = 0, s1 = 0, s2 = 0, s3 = 0, s4 = 0;
        for (int32_t i = 0; i < (int32_t)m; i++) {
            int32_t a = p[i], b = p[i - 1], c = p[i - 2], d = p[i - 3], f = p[i - 4];
            int32_t d1 = a - b, d2 = d1 - b + c, d3 = d2 - b + 2 * c - d,
                    d4 = d3 - b + 3 * c - 3 * d + f;
            s0 += (uint32_t)(a < 0 ? -a : a);
            s1 += (uint32_t)(d1 < 0 ? -d1 : d1);
            s2 += (uint32_t)(d2 < 0 ? -d2 : d2);
            s3 += (uint32_t)(d3 < 0 ? -d3 : d3);
            s4 += (uint32_t)(d4 < 0 ? -d4 : d4);
            orv |= (uint32_t)a;
            mag |= (uint32_t)(a ^ (a >> 31));
            ne |= (uint32_t)(a ^ first);
        }
        st->sum[0] += s0;
        st->sum[1] += s1;
        st->sum[2] += s2;
        st->sum[3] += s3;
        st->sum[4] += s4;
        p += m;
        n -= m;
    }
    st->orv = orv;
    st->mag = mag;
    st->ne = ne;
}

/* the rest, for frames of 27 to 32 bits: 64-bit arithmetic, and a note of how large each
 * predictor's residual gets, because a residual must stay inside 32 bits (9.2.7.3) */
static void stat_wide(const int32_t *p, uint32_t n, Stat *st)
{
    for (int32_t i = 0; i < (int32_t)n; i++) {
        int64_t a = p[i], b = p[i - 1], c = p[i - 2], d = p[i - 3], f = p[i - 4];
        int64_t v[5] = { a, a - b, a - 2 * b + c, a - 3 * b + 3 * c - d,
                         a - 4 * b + 6 * c - 4 * d + f };
        for (int k = 0; k < 5; k++) {
            uint64_t u = abs64(v[k]);
            st->sum[k] += u;
            st->big[k] |= u;
        }
        st->orv |= (uint32_t)p[i];
        st->mag |= (uint32_t)(p[i] ^ (p[i] >> 31));
        st->ne |= (uint32_t)(p[i] ^ st->first);
    }
}

static uint64_t rice_est(uint64_t z, uint32_t cnt, int kmax, int *kp);

static void collect(Flaco *e, const Src *s, int kind, uint32_t n, Stat *st)
{
    uint64_t was[5] = { 0, 0, 0, 0, 0 };
    int bsub = e->bits + (kind == K_SIDE), wide = e->bits > 26;
    uint32_t lim = bsub <= 17 ? 4096 : bsub >= 29 ? 1 : (uint32_t)1 << (29 - bsub);
    int32_t *x = e->work + HIST;
    memset(st, 0, sizeof *st);
    for (uint32_t pos = 0, m; pos < n; pos += m) {
        m = n - pos < CHUNK ? n - pos : CHUNK;
        fetch(s, kind, pos, m, 0, x);
        uint32_t i = 0;
        if (!pos) {
            st->first = x[0];
            for (; i < m && i < 4; i++) {
                stat_head(x + i, i, st);
            }
        }
        if (i < m) {
            if (wide) {
                stat_wide(x + i, m - i, st);
            } else {
                stat_narrow(x + i, m - i, lim, st);
            }
        }
        for (int k = 0, kk; k < 5; k++) {
            st->part[k] += rice_est((st->sum[k] - was[k]) << 1, m, e->kmax, &kk) + 4;
            was[k] = st->sum[k];
        }
        if (pos + m < n) {
            memcpy(x - 4, x + m - 4, 4 * sizeof *x);
        }
    }
}

/* ------------------------------------------------------- Rice parameters and partitions (9.2.7) */

/* Bits that cnt residuals whose folded values add up to z will take, closely, with the best
 * parameter for them (*kp). With parameter k a residual z_i takes k + 1 + (z_i >> k) bits; the
 * sum of the (z_i >> k) is z >> k less what the shifts drop, half a unit each on average. */
/* (kmax: the largest parameter to choose. 30 is the format's; 14 keeps to the parameters of four
 * bits, which is all that has ever been written for sources of 16 bits or fewer, so that is all
 * some decoders have ever been given) */
static uint64_t rice_est(uint64_t z, uint32_t cnt, int kmax, int *kp)
{
    int k, lo, hi;
    uint64_t best = INF;
    *kp = 0;
    if (!cnt) {
        return 0;
    }
    k = bitlen64(z) - bitlen32(cnt); /* then the k with cnt * 2^k <= z < cnt * 2^(k+1), or 0 */
    if (k < 0) {
        k = 0;
    }
    if (k > kmax - 1) {
        k = kmax - 1;
    }
    while (k < kmax - 1 && (z >> (k + 1)) >= cnt) {
        k++;
    }
    while (k > 0 && (z >> k) < cnt) {
        k--;
    }
    lo = k ? k - 1 : 0;
    hi = k + 1;
    for (k = lo; k <= hi; k++) {
        uint64_t b = (uint64_t)cnt * (uint32_t)(k + 1) + (z >> k) - ((cnt - (cnt >> k)) >> 1);
        if (b < best) {
            best = b;
            *kp = k;
        }
    }
    return best;
}

typedef struct {
    uint8_t type, order, wasted, bsub, prec, shift, wide, pord, pf, m5, n16;
    int8_t kind;
    int32_t value;       /* constant subframe: the sample */
    uint32_t serial;     /* which pass over the residual left its sums in e->sums */
    uint64_t head, bits; /* bits before the coded residual; all bits (estimated) */
    int16_t q[ORD + 1];
} Plan;

/* finest partition order this block and predictor order allow */
static int finest(const Flaco *e, uint32_t n, int order)
{
    int p = 0;
    while (p < e->pmax && !((n >> p) & 1) && (n >> (p + 1)) > (uint32_t)order) {
        p++;
    }
    return p;
}
/* e->sums holds the finest partitions' sums first, then each coarser order's (pairs added) */
static uint64_t part_sum(const Flaco *e, const Plan *subplan, int p, uint32_t i)
{
    return e->sums[((uint32_t)2 << subplan->pf) - ((uint32_t)2 << p) + i];
}
/* partition order with the fewest estimated bits, from the sums of the finest partitions. Each
 * coarser order's sums are pairs of the finer one's (res_pass adds them up once), so trying
 * every order costs 2^(pf+1) - 1 calls of rice_est and no look at the residual. Ties keep the
 * finer order (the loop goes from fine to coarse and takes only a strictly smaller count). +6:
 * the residual's coding method and partition order fields. */
static uint64_t choose_part(const Flaco *e, uint32_t n, Plan *subplan)
{
    uint64_t best = INF;
    for (int p = subplan->pf; p >= 0; p--) {
        uint64_t bits = 0;
        int maxk = 0, k;
        for (uint32_t i = 0; i < (uint32_t)1 << p; i++) {
            bits += rice_est(part_sum(e, subplan, p, i), (n >> p) - (i ? 0 : subplan->order),
                             e->kmax, &k);
            if (k > maxk) {
                maxk = k;
            }
        }
        bits += (uint64_t)(maxk > 14 ? 5 : 4) << p;
        if (bits < best) {
            best = bits;
            subplan->pord = (uint8_t)p;
            subplan->m5 = maxk > 14;
        }
    }
    return best + 6;
}

/* ------------------------------------------------------------------ residuals */

#define FIXED0 x[i]
#define FIXED1 x[i] - x[i - 1]
#define FIXED2 x[i] - 2 * x[i - 1] + x[i - 2]
#define FIXED3 x[i] - 3 * x[i - 1] + 3 * x[i - 2] - x[i - 3]
#define FIXED4 x[i] - 4 * x[i - 1] + 6 * x[i - 2] - 4 * x[i - 3] + x[i - 4]
static void res_fixed(const int32_t *restrict x, int32_t *restrict o, uint32_t from, uint32_t m_,
                      int order)
{
    const int32_t m = (int32_t)m_;
    int32_t i = (int32_t)from;
    switch (order) {
    case 0:
        for (; i < m; i++) {
            o[i] = FIXED0;
        }
        break;
    case 1:
        for (; i < m; i++) {
            o[i] = FIXED1;
        }
        break;
    case 2:
        for (; i < m; i++) {
            o[i] = FIXED2;
        }
        break;
    case 3:
        for (; i < m; i++) {
            o[i] = FIXED3;
        }
        break;
    default:
        for (; i < m; i++) {
            o[i] = FIXED4;
        }
    }
}
/* the sum of the same residuals' folded values, nothing stored (see PASS_PEEK) */
#define FOLD(r) (((uint32_t)(r) << 1) ^ (uint32_t)((r) >> 31))
static uint64_t fixed_sum(const int32_t *x, uint32_t from, uint32_t m_, int order)
{
    const int32_t m = (int32_t)m_;
    int32_t i = (int32_t)from;
    uint64_t acc = 0;
    switch (order) {
    case 0:
        for (; i < m; i++) {
            const int32_t r = FIXED0;
            acc += FOLD(r);
        }
        break;
    case 1:
        for (; i < m; i++) {
            const int32_t r = FIXED1;
            acc += FOLD(r);
        }
        break;
    case 2:
        for (; i < m; i++) {
            const int32_t r = FIXED2;
            acc += FOLD(r);
        }
        break;
    case 3:
        for (; i < m; i++) {
            const int32_t r = FIXED3;
            acc += FOLD(r);
        }
        break;
    default:
        for (; i < m; i++) {
            const int32_t r = FIXED4;
            acc += FOLD(r);
        }
    }
    return acc;
}
static const int16_t fixed_c[5][4] = {
    { 0, 0, 0, 0 }, { 1, 0, 0, 0 }, { 2, -1, 0, 0 }, { 3, -3, 1, 0 }, { 4, -6, 4, -1 }
};

/* 64-bit sums; nonzero if a residual does not fit (9.2.7.3: magnitude below 2^31) */
static int res_wide(const int32_t *restrict x, int32_t *restrict o, uint32_t from, uint32_t m,
                    const int16_t *q, int order, int shift)
{
    uint64_t bad = 0;
    for (int32_t i = (int32_t)from; i < (int32_t)m; i++) {
        int64_t sum = 0;
        for (int j = 0; j < order; j++) {
            sum += (int64_t)q[j] * x[i - 1 - j];
        }
        int64_t r = x[i] - (sum >> shift);
        bad |= (uint64_t)(r + 0x7FFFFFFF) >> 32;
        o[i] = (int32_t)r;
    }
    return bad != 0;
}

#define LPC32(ORD)                                                                                 \
    for (; i < m; i++) {                                                                           \
        int32_t sum = 0;                                                                           \
        for (int j = 0; j < (ORD); j++)                                                            \
            sum += q[j] * x[i - 1 - j];                                                            \
        o[i] = x[i] - (sum >> shift);                                                              \
    }
#define LPC64(ORD)                                                                                 \
    for (; i < m; i++) {                                                                           \
        int64_t sum = 0;                                                                           \
        for (int j = 0; j < (ORD); j++)                                                            \
            sum += (int64_t)q[j] * x[i - 1 - j];                                                   \
        o[i] = (int32_t)(x[i] - (sum >> shift));                                                   \
    }
#define LPC_CASES(L)                                                                               \
    switch (order) {                                                                               \
    case 1:                                                                                        \
        L(1) break;                                                                                \
    case 2:                                                                                        \
        L(2) break;                                                                                \
    case 3:                                                                                        \
        L(3) break;                                                                                \
    case 4:                                                                                        \
        L(4) break;                                                                                \
    case 5:                                                                                        \
        L(5) break;                                                                                \
    case 6:                                                                                        \
        L(6) break;                                                                                \
    case 7:                                                                                        \
        L(7) break;                                                                                \
    case 8:                                                                                        \
        L(8) break;                                                                                \
    case 9:                                                                                        \
        L(9) break;                                                                                \
    case 10:                                                                                       \
        L(10) break;                                                                               \
    case 11:                                                                                       \
        L(11) break;                                                                               \
    case 12:                                                                                       \
        L(12) break;                                                                               \
    default:                                                                                       \
        L(order)                                                                                   \
    }
/* 32-bit sums, used only where the planner has shown they cannot overflow */
static void res_lpc32(const int32_t *restrict x, int32_t *restrict o, uint32_t from, uint32_t m_,
                      const int16_t *q, int order, int shift)
{
    const int32_t m = (int32_t)m_;
    int32_t i = (int32_t)from;
    LPC_CASES(LPC32)
}
#if FLACO_NARROW
/* the same from a 16-bit copy of the samples (the plan's n16: they fit). The products are of two
 * 16-bit numbers, which machines with 16-bit multipliers side by side do eight or more at a time */
static void res_lpc16(const int16_t *restrict x, int32_t *restrict o, uint32_t from, uint32_t m_,
                      const int16_t *q, int order, int shift)
{
    const int32_t m = (int32_t)m_;
    int32_t i = (int32_t)from;
    LPC_CASES(LPC32)
}
#endif
#if FLACO_NARROW && FLACO_SPLIT
/* For samples too wide for that, where the sums need 64 bits: each sample in two halves, the low
 * 12 bits (xl, never negative) and the rest (xh), both of which fit 16 bits. The predictor's sum
 * over each half fits 32 bits (the plan's n16 == 2 says so), and
 *     (2^12 sum_h + sum_l) >> shift
 * is put together from them in 32 bits: with sum_l = 2^12 c + f, 0 <= f < 2^12, it is
 * ((sum_h + c) << (12 - shift)) + (f >> shift) for shifts up to 12 and (sum_h + c) >> (shift - 12)
 * above, f being too small to carry. */
#define SPLIT_X                                                                                    \
    ((uint32_t)(int32_t)xh[i] << 12 | (uint32_t)xl[i]) /* the sample itself, from its halves */
#define SPLIT_LO(ORD)                                                                              \
    for (; i < m; i++) {                                                                           \
        int32_t sh = 0, sl = 0;                                                                    \
        for (int j = 0; j < (ORD); j++) {                                                          \
            sh += q[j] * xh[i - 1 - j];                                                            \
            sl += q[j] * xl[i - 1 - j];                                                            \
        }                                                                                          \
        o[i] = (int32_t)(SPLIT_X - ((((uint32_t)sh + (uint32_t)(sl >> 12)) << up) +                \
                                    (uint32_t)((sl & 4095) >> shift)));                            \
    }
#define SPLIT_HI(ORD)                                                                              \
    for (; i < m; i++) {                                                                           \
        int32_t sh = 0, sl = 0;                                                                    \
        for (int j = 0; j < (ORD); j++) {                                                          \
            sh += q[j] * xh[i - 1 - j];                                                            \
            sl += q[j] * xl[i - 1 - j];                                                            \
        }                                                                                          \
        o[i] = (int32_t)(SPLIT_X - (uint32_t)((sh + (sl >> 12)) >> down));                         \
    }
static void res_split(const int16_t *restrict xh, const int16_t *restrict xl, int32_t *restrict o,
                      uint32_t from, uint32_t m_, const int16_t *q, int order, int shift)
{
    const int32_t m = (int32_t)m_;
    const int up = 12 - shift, down = shift - 12;
    int32_t i = (int32_t)from;
    if (shift <= 12) {
        LPC_CASES(SPLIT_LO)
    } else {
        LPC_CASES(SPLIT_HI)
    }
}
#endif
/* 64-bit sums, where the planner has shown the residual fits 32 bits */
static void res_lpc64(const int32_t *restrict x, int32_t *restrict o, uint32_t from, uint32_t m_,
                      const int16_t *q, int order, int shift)
{
    const int32_t m = (int32_t)m_;
    int32_t i = (int32_t)from;
    LPC_CASES(LPC64)
}

static int rice_param(const Flaco *e, const Plan *subplan, uint32_t n, uint32_t i)
{
    int k;
    rice_est(part_sum(e, subplan, subplan->pord, i),
             (n >> subplan->pord) - (i ? 0 : subplan->order), e->kmax, &k);
    return k;
}

/* One pass over a channel's residual under a plan. PASS_SUM adds up the folded residuals of each
 * finest partition (e->sums); PASS_WRITE writes the coded residual; PASS_COUNT counts the bits
 * PASS_WRITE would write. Returns nonzero if the predictor cannot be used (a residual too large).
 * The residual is computed a chunk at a time; when the caller gave memory for a whole block of
 * it, the writing pass reads what the summing pass left there instead of computing it again.
 * PASS_PEEK is PASS_SUM for a fixed predictor that stores no residual: the one in memory stays
 * (e->held says whose it is), and if its plan wins after all, a PASS_SUM for it only has to add
 * that up again. Half the blocks of a level with linear prediction look at a fixed predictor
 * after the linear one and then keep the linear one; its residual used to be computed twice. */
/* In short:
 *   In ......... a plan (predictor, wasted bits, its finest partition order pf and, to write or
 *                count, the chosen order pord); the block's samples through s; n samples.
 *   Out ........ PASS_SUM, PASS_PEEK: e->sums for every partition order, subplan->serial,
 *                e->ready, e->held. PASS_WRITE: the coded residual. PASS_COUNT: *count, the bits
 *                PASS_WRITE would write. Returns nonzero if a residual does not fit in 32 bits
 *                (possible only for wide 2 plans): the plan cannot be used.
 *   State ...... e->serial counts the summing passes, and a plan keeps the number of its own in
 *                subplan->serial. e->ready: the plan whose sums are in e->sums and whose
 *                residual, when a whole block of it fits in e->res, is the one there (0: none).
 *                e->held: the plan whose whole-block residual is in e->res, whatever the sums.
 *   Invariants . PASS_WRITE and PASS_COUNT need the plan's own sums in e->sums: callers compare
 *                e->ready with subplan->serial and run PASS_SUM first if they differ.
 *                PASS_PEEK must store nothing: the residual in e->res is that of the plan the
 *                caller still holds (e->held), which may yet be written. After it e->ready is 0
 *                (the sums are the peeked plan's, the residual is not).
 *                A residual is reused only where e->res_n >= n (not with FLACO_NO_RESIDUAL).
 *   Fallback ... without room for a block (FLACO_NO_RESIDUAL, or blocks shorter than CHUNK)
 *                every pass works the residual out again, a chunk at a time, into e->res[0..].
 *   Cost ....... one pass over n samples, `order` taps a sample, CHUNK samples at a time in
 *                e->work behind HIST samples of history; then 2^pf additions for the coarser
 *                orders' sums. Separate full-block passes per step would cost more: keep it
 *                one fused pass. */
/* what the channel copy holds is part of its key: the kind as it is for 16-bit samples, and
 * well clear of every kind (K_SIDE is 9) for the two wider forms. (They were kind + 8 and + 16
 * at first: a right channel in halves then passed for a 16-bit side channel, and the residual
 * of quiet 24-bit music came out wrong at levels 8 to 10. Found on the second PC run.) */
/* The copy's whole key: (e->frames, kind or kind + C16_HALVES or kind + C16_WHOLE, the source's
 * address, n). Kinds are below 0x100, so the three forms never share a key; keep it so. Any part
 * that differs makes the copy again; flaco_init and flaco_at clear it (c16_frame 0xFFFFFFFF). */
enum { C16_HALVES = 0x100, C16_WHOLE = 0x200 };
static int res_pass(Flaco *e, const Src *s, uint32_t n, Plan *subplan, int pass, uint64_t *count)
{
    const int order = subplan->order, full = e->res_n >= n;
    const int sum = pass == PASS_SUM || pass == PASS_PEEK, peek = pass == PASS_PEEK;
    int stored = full && !peek &&
                 (pass == PASS_SUM ? subplan->serial && e->held == subplan->serial
                                   : e->ready == subplan->serial);
    const uint32_t per = n >> (sum ? subplan->pf : subplan->pord);
    int32_t *x = e->work + HIST;
    uint32_t left = per - (uint32_t)order, pi = 0;
    uint64_t acc = 0, bits = 0;
    int k = 0, bad = 0;
    const int pbits = subplan->m5 ? 5 : 4;
#if FLACO_NARROW
    int16_t *const x16 = e->work16[0] + HIST;
#endif
#if FLACO_NARROW && FLACO_SPLIT
    int16_t *const xlo = e->work16[1] + HIST;
#endif
    if (!sum) {
        k = rice_param(e, subplan, n, 0);
        if (pass == PASS_WRITE) {
            put(e, (uint32_t)k, pbits);
        } else {
            bits += (uint32_t)pbits;
        }
    }
#if FLACO_NARROW
    if (!stored && subplan->n16 == 1 && e->c16 && full) {
        /* the levels that try many predictors on a channel: its samples are brought together
         * once, in 16 bits, and each predictor runs over the whole block from there */
        const void *const src = s->p16 ? (const void *)s->p16 : (const void *)s->p32;
        if (e->c16_frame != e->frames || e->c16_kind != subplan->kind || e->c16_src != src ||
            e->c16_n != n) {
            fetch16(s, subplan->kind, 0, n, subplan->wasted, e->c16);
            e->c16_frame = e->frames;
            e->c16_kind = subplan->kind;
            e->c16_src = src;
            e->c16_n = n;
        }
        if (n > (uint32_t)order) {
            res_lpc16(e->c16, e->res, (uint32_t)order, n, subplan->q, order, subplan->shift);
        }
        stored = 1;
    }
#endif
#if FLACO_NARROW && FLACO_SPLIT
    if (!stored && subplan->n16 == 2 && e->c16 && e->bits > 16 && full) {
        /* the same for wider samples: their two halves, side by side */
        const void *const src = s->p16 ? (const void *)s->p16 : (const void *)s->p32;
        int16_t *const hi = e->c16, *const lo = e->c16 + n;
        if (e->c16_frame != e->frames || e->c16_kind != subplan->kind + C16_HALVES ||
            e->c16_src != src || e->c16_n != n) {
            for (uint32_t pos = 0, m; pos < n; pos += m) {
                m = n - pos < CHUNK ? n - pos : CHUNK;
                fetch(s, subplan->kind, pos, m, subplan->wasted, x);
                for (uint32_t i = 0; i < m; i++) {
                    hi[pos + i] = (int16_t)(x[i] >> 12);
                    lo[pos + i] = (int16_t)(x[i] & 4095);
                }
            }
            e->c16_frame = e->frames;
            e->c16_kind = subplan->kind + C16_HALVES;
            e->c16_src = src;
            e->c16_n = n;
        }
        if (n > (uint32_t)order) {
            res_split(hi, lo, e->res, (uint32_t)order, n, subplan->q, order, subplan->shift);
        }
        stored = 1;
    }
#endif
#if FLACO_NARROW
    if (!stored && !peek && subplan->type == T_LPC && subplan->wide == 1 && !subplan->n16 &&
        e->c16 && e->bits > 16 && full) {
        /* and where the halves are not used (FLACO_SPLIT 0, or sums too large for them): as they
         * are */
        const void *const src = s->p16 ? (const void *)s->p16 : (const void *)s->p32;
        int32_t *const c32 = (int32_t *)(void *)e->c16;
        if (e->c16_frame != e->frames || e->c16_kind != subplan->kind + C16_WHOLE ||
            e->c16_src != src || e->c16_n != n) {
            fetch(s, subplan->kind, 0, n, subplan->wasted, c32);
            e->c16_frame = e->frames;
            e->c16_kind = subplan->kind + C16_WHOLE;
            e->c16_src = src;
            e->c16_n = n;
        }
        if (n > (uint32_t)order) {
            res_lpc64(c32, e->res, (uint32_t)order, n, subplan->q, order, subplan->shift);
        }
        stored = 1;
    }
#endif
    for (uint32_t pos = 0, m; pos < n; pos += m) {
        m = n - pos < CHUNK ? n - pos : CHUNK;
        const uint32_t from = pos ? 0 : (uint32_t)order;
        int32_t *o = full ? e->res + pos : e->res;
#if FLACO_NARROW
        if (!stored && subplan->n16 == 1) {
            fetch16(s, subplan->kind, pos, m, subplan->wasted, x16);
            if (m > from) {
                res_lpc16(x16, o, from, m, subplan->q, order, subplan->shift);
            }
            if (pos + m < n) {
                memcpy(e->work16[0], x16 + m - HIST, HIST * sizeof *x16);
            }
        } else
#endif
            if (!stored) {
            fetch(s, subplan->kind, pos, m, subplan->wasted, x);
            if (m > from && !peek) {
                if (subplan->type == T_FIXED) {
                    if (!subplan->wide) {
                        res_fixed(x, o, from, m, order);
                    } else {
                        bad |= res_wide(x, o, from, m, fixed_c[order], order, 0);
                    }
                } else if (subplan->wide == 2) {
                    bad |= res_wide(x, o, from, m, subplan->q, order, subplan->shift);
                }
#if FLACO_NARROW && FLACO_SPLIT
                else if (subplan->n16 == 2) {
                    for (uint32_t i = 0; i < m; i++) {
                        x16[i] = (int16_t)(x[i] >> 12);
                        xlo[i] = (int16_t)(x[i] & 4095);
                    }
                    res_split(x16, xlo, o, from, m, subplan->q, order, subplan->shift);
                    if (pos + m < n) {
                        memcpy(e->work16[0], x16 + m - HIST, HIST * sizeof *x16);
                        memcpy(e->work16[1], xlo + m - HIST, HIST * sizeof *xlo);
                    }
                }
#endif
                else if (subplan->wide) {
                    res_lpc64(x, o, from, m, subplan->q, order, subplan->shift);
                } else {
                    res_lpc32(x, o, from, m, subplan->q, order, subplan->shift);
                }
            }
            if (pos + m < n && !peek) {
                memcpy(e->work, x + m - HIST, HIST * sizeof *x);
            }
        }
        for (uint32_t i = from; i < m;) {
            uint32_t c = m - i < left ? m - i : left, end = i + c;
            if (peek) {
                acc += fixed_sum(x, i, end, order);
                i = end;
            } else if (sum) {
                for (; i < end; i++) {
                    acc += FOLD(o[i]);
                }
            } else if (pass == PASS_WRITE) {
                put_rice(e, o + i, c, k);
                i = end;
            } else {
                for (; i < end; i++) {
                    bits += (FOLD(o[i]) >> k) + 1 + (uint32_t)k;
                }
            }
            left -= c;
            if (!left) {
                left = per;
                if (sum) {
                    e->sums[pi++] = acc;
                    acc = 0;
                } else if (++pi < (uint32_t)1 << subplan->pord) {
                    k = rice_param(e, subplan, n, pi);
                    if (pass == PASS_WRITE) {
                        put(e, (uint32_t)k, pbits);
                    } else {
                        bits += (uint32_t)pbits;
                    }
                }
            }
        }
        if (peek && pos + m < n) {
            /* (the samples were still wanted above) */
            memcpy(e->work, x + m - HIST, HIST * sizeof *x);
        }
    }
    if (sum) {
        uint64_t *lv = e->sums;
        for (int q = subplan->pf; q > 0; q--) { /* the coarser orders' sums */
            uint64_t *up = lv + ((size_t)1 << q);
            for (uint32_t i = 0; i < (uint32_t)1 << (q - 1); i++) {
                up[i] = lv[2 * i] + lv[2 * i + 1];
            }
            lv = up;
        }
        subplan->serial = ++e->serial;
        if (peek) {
            e->ready = 0; /* the sums are this plan's now, the residual in memory is not */
        } else {
            e->ready = bad ? 0 : subplan->serial;
            if (full) {
                e->held = e->ready;
            }
        }
    }
    if (count) {
        *count = bits;
    }
    return bad;
}

/* ------------------------------------------------------------------ linear prediction (9.2.6) */

/* what linear prediction promises for a channel: reflection coefficients, and for each order the
 * bits it should take (est[m]; INF where the recursion did not get) */
typedef struct {
    int64_t refl[ORD + 1];
    uint64_t est[ORD + 1], best;
    int maxo, prec;
    uint8_t frac[ORD + 1]; /* fraction bits each order's coefficients are worth (see lpc_solve) */
} Lpc;

/* linear prediction's working memory, in the caller's block rather than on the stack */
typedef struct {
    int64_t r[4][ORD + 1]; /* autocorrelations: left, right, mid, side, or one channel's in r[0] */
    int64_t a[ORD + 1], b[ORD + 1], c[ORD + 1], err[ORD + 1];
    Lpc lp[4], lpx, lpy;
    /* the same for each half of the block (levels with more tapers) */
    int64_t ra[4][ORD + 1], rb[4][ORD + 1];
    uint64_t w2a, w2b;
    int sh[4];
} LpcMem;

/* m samples' products with those 0..maxo places before them, added up for each distance.
 * On 64-bit machines the samples have had AC_BIAS added, so that every product is of two unsigned
 * 32-bit numbers (which more of them multiply several at a time than signed ones); what the bias
 * put into each sum is taken out again from the samples' plain sums. All of it is exact, modulo
 * 2^64. Two distances share a pass over the samples.
 * On 32-bit machines: the samples as they are, one at a time against all the distances (the
 * other way cost a Cortex-M3 2% more instructions at level 3). The sums are the same. */
#if UINTPTR_MAX > 0xFFFFFFFFu
#define AC_BIAS ((uint32_t)1 << 27)
static void acn(const int32_t *a, int32_t m, int64_t *acc, int maxo)
{
    const uint32_t *const u = (const uint32_t *)a;
    uint64_t s0 = 0, sk;
    int k = 0;
    for (int32_t i = 0; i < m; i++) {
        s0 += u[i];
    }
    sk = s0;
    for (; k < maxo; k += 2) {
        uint64_t t0 = 0, t1 = 0, sk1;
        const uint32_t *const v = u - k;
        for (int32_t i = 0; i < m; i++) {
            t0 += (uint64_t)u[i] * v[i];
            t1 += (uint64_t)u[i] * v[i - 1];
        }
        sk1 = sk + v[-1] - v[m - 1]; /* the sum of the samples one place further back */
        acc[k] = (int64_t)((uint64_t)acc[k] + t0 - (uint64_t)AC_BIAS * (s0 + sk) +
                           (uint64_t)m * AC_BIAS * AC_BIAS);
        acc[k + 1] = (int64_t)((uint64_t)acc[k + 1] + t1 - (uint64_t)AC_BIAS * (s0 + sk1) +
                               (uint64_t)m * AC_BIAS * AC_BIAS);
        if (k + 2 <= maxo) {
            sk = sk1 + v[-2] - v[m - 2];
        }
    }
    if (k == maxo) {
        uint64_t t0 = 0;
        const uint32_t *const v = u - k;
        for (int32_t i = 0; i < m; i++) {
            t0 += (uint64_t)u[i] * v[i];
        }
        acc[k] = (int64_t)((uint64_t)acc[k] + t0 - (uint64_t)AC_BIAS * (s0 + sk) +
                           (uint64_t)m * AC_BIAS * AC_BIAS);
    }
}
#else
#define AC_BIAS 0
#define COMMA ,
#define AC1(k) r##k += v * a[i - k];
#define ACN(NAME, DECL, BODY, OUT)                                                                 \
    static void NAME(const int32_t *a, int32_t m, int64_t *acc)                                    \
    {                                                                                              \
        int64_t DECL;                                                                              \
        for (int32_t i = 0; i < m; i++) {                                                          \
            const int64_t v = a[i];                                                                \
            BODY                                                                                   \
        }                                                                                          \
        OUT                                                                                        \
    }
#define ACO(k) acc[k] += r##k;
ACN(ac6, r0 = 0 COMMA r1 = 0 COMMA r2 = 0 COMMA r3 = 0 COMMA r4 = 0 COMMA r5 = 0 COMMA r6 = 0,
    AC1(0) AC1(1) AC1(2) AC1(3) AC1(4) AC1(5) AC1(6),
    ACO(0) ACO(1) ACO(2) ACO(3) ACO(4) ACO(5) ACO(6))
ACN(ac8,
    r0 = 0 COMMA r1 = 0 COMMA r2 = 0 COMMA r3 = 0 COMMA r4 = 0 COMMA r5 = 0 COMMA r6 = 0 COMMA r7 =
        0 COMMA r8 = 0,
    AC1(0) AC1(1) AC1(2) AC1(3) AC1(4) AC1(5) AC1(6) AC1(7) AC1(8),
    ACO(0) ACO(1) ACO(2) ACO(3) ACO(4) ACO(5) ACO(6) ACO(7) ACO(8))
ACN(ac12,
    r0 = 0 COMMA r1 = 0 COMMA r2 = 0 COMMA r3 = 0 COMMA r4 = 0 COMMA r5 = 0 COMMA r6 = 0 COMMA r7 =
        0 COMMA r8 = 0 COMMA r9 = 0 COMMA r10 = 0 COMMA r11 = 0 COMMA r12 = 0,
    AC1(0) AC1(1) AC1(2) AC1(3) AC1(4) AC1(5) AC1(6) AC1(7) AC1(8) AC1(9) AC1(10) AC1(11) AC1(12),
    ACO(0) ACO(1) ACO(2) ACO(3) ACO(4) ACO(5) ACO(6) ACO(7) ACO(8) ACO(9) ACO(10) ACO(11) ACO(12))
static void acn(const int32_t *a, int32_t m, int64_t *acc, int maxo)
{
    if (maxo == 8) {
        ac8(a, m, acc);
    } else if (maxo == 12) {
        ac12(a, m, acc);
    } else if (maxo == 6) {
        ac6(a, m, acc);
    } else {
        for (int k = 0; k <= maxo; k++) {
            int64_t t = 0;
            for (int32_t i = 0; i < m; i++) {
                t += (int64_t)a[i] * a[i - k];
            }
            acc[k] += t;
        }
    }
}
#endif
/* the taper's weights for a stretch of n samples: the rising quarter, 15 fraction bits */
static void taper_for(Flaco *e, uint32_t n)
{
    const uint32_t T = n / 4, R = ((uint32_t)1 << 30) / T;
    uint64_t W2 = 0;
    for (uint32_t j = 0; j < T; j++) {
        uint32_t u = ((2 * j + 1) * R) >> 16, u2 = (u * u) >> 15,
                 wq = (u2 * (3 * 32768 - 2 * u)) >> 15;
        if (wq > 32768) {
            wq = 32768;
        }
        e->win[j] = (uint16_t)wq;
        W2 += (uint64_t)wq * wq;
    }
    e->win_w2 = 2 * W2 + ((uint64_t)(n - 2 * T) << 30);
    e->win_n = n;
}

/* The block is tapered at both ends (a quarter of it each, a cubic rise in place of the usual
 * cosine, its weights worked out in integers once per block length) and correlated with itself at
 * lags 0..maxo. Samples are first scaled so that no sum can pass 2^61; mb: bits of the largest
 * magnitude. Returns the scale (right shift) used; *w2: the sum of the squared weights. */
/* n: the block; from, len: the stretch of it that is looked at (the whole block, or a part with
 * the same taper on its own ends, for a predictor fitted to that part) */
static int autocorr(Flaco *e, const Src *s, int kind, uint32_t n, uint32_t from, uint32_t len,
                    int mb, int maxo, int64_t *r, uint64_t *w2)
{
    const int lg = bitlen32(n - 1);
    int ab = (61 - lg) / 2, sh;
    const int narrow = mb + 15 <= 31;
    const uint32_t T = len / 4;
    int32_t *a = e->work + HIST;
    int64_t *const acc = r;
    if (e->win_n != len) {
        taper_for(e, len);
    }
    if (ab > 26) {
        ab = 26;
    }
    sh = mb + 15 - ab;
    if (sh < 0) {
        sh = 0;
    }
    for (int i = 0; i < HIST; i++) {
        e->work[i] = (int32_t)AC_BIAS; /* nothing before the stretch: zeros, biased */
    }
    for (int i = 0; i <= maxo; i++) {
        acc[i] = 0;
    }
    for (uint32_t pos = 0, m; pos < len; pos += m) {
        m = len - pos < CHUNK ? len - pos : CHUNK;
        fetch(s, kind, from + pos, m, 0, a);
        uint32_t i = 0, end = pos + m;
        const uint32_t rise = end < T ? end : T, flat = end < len - T ? end : len - T;
        if (pos < rise) {
            const uint16_t *w = e->win + pos;
            const uint32_t c = rise - pos;
            if (narrow) {
                for (uint32_t j = 0; j < c; j++) {
                    a[j] = (a[j] * (int32_t)w[j]) >> sh;
                }
            } else {
                for (uint32_t j = 0; j < c; j++) {
                    a[j] = (int32_t)(((int64_t)a[j] * (int32_t)w[j]) >> sh);
                }
            }
            i = c;
        }
        if (pos + i < flat) {
            const uint32_t c = flat - pos;
            if (sh <= 15) {
                for (; i < c; i++) {
                    a[i] = (int32_t)((uint32_t)a[i] << (15 - sh));
                }
            } else {
                for (; i < c; i++) {
                    a[i] >>= sh - 15;
                }
            }
        }
        if (i < m) {
            /* weights run backwards on the way down */
            const uint16_t *w = e->win + (len - 1 - pos);
            if (narrow) {
                for (ptrdiff_t j = (ptrdiff_t)i; j < (ptrdiff_t)m; j++) {
                    a[j] = (a[j] * (int32_t)w[-j]) >> sh;
                }
            } else {
                for (ptrdiff_t j = (ptrdiff_t)i; j < (ptrdiff_t)m; j++) {
                    a[j] = (int32_t)(((int64_t)a[j] * (int32_t)w[-j]) >> sh);
                }
            }
        }
        if (AC_BIAS) {
            for (i = 0; i < m; i++) {
                a[i] = (int32_t)((uint32_t)a[i] + AC_BIAS);
            }
        }
        acn(a, (int32_t)m, acc, maxo);
        if (pos + m < len) {
            memcpy(e->work, a + m - HIST, HIST * sizeof *a);
        }
    }
    *w2 = e->win_w2;
    return sh;
}

/* each half of the block under its own taper (the levels with more tapers; see refine) */
static int halves(Flaco *e, const Src *s, int kind, uint32_t n, int mb, int maxo, int slot)
{
    LpcMem *const lpc_workspace = e->lpc;
    lpc_workspace->sh[slot] =
        autocorr(e, s, kind, n, 0, n / 2, mb, maxo, lpc_workspace->ra[slot], &lpc_workspace->w2a);
    autocorr(e, s, kind, n, n / 2, n - n / 2, mb, maxo, lpc_workspace->rb[slot],
             &lpc_workspace->w2b);
    return lpc_workspace->sh[slot];
}

/* Levinson-Durbin recursion in fixed point. r: autocorrelation, r[0] > 0. refl[1..]: reflection
 * coefficients with 62 fraction bits. err[0..]: prediction error energy at each order, on the
 * scale of r shifted left by *sr. Returns the highest order reached (it stops where the numbers
 * stop making sense: error not positive, coefficient out of range). */
static int levinson(LpcMem *w, const int64_t *r, int maxo, int64_t *refl, int64_t *err, int *sr)
{
    int64_t *const R = w->a, *const c = w->b, *const t = w->c, E;
    const int s = 61 - bitlen64((uint64_t)r[0]);
    int m;
    for (int i = 0; i <= maxo; i++) {
        R[i] = (int64_t)((uint64_t)r[i] << s);
    }
    *sr = s;
    E = R[0];
    err[0] = E;
    for (m = 1; m <= maxo; m++) {
        /* A = R[m] - sum c[j] R[m-j], kept exactly in 128 bits until the end */
        uint64_t lo = (uint64_t)R[m] << CF, hi = (uint64_t)(R[m] >> (64 - CF));
        for (int j = 1; j < m; j++) {
            uint64_t ph, pl_;
            mul128(c[j], R[m - j], &ph, &pl_);
            hi -= ph + (lo < pl_);
            lo -= pl_;
        }
        int64_t top = (int64_t)hi >> (CF - 1);
        if (top != 0 && top != -1) {
            break;
        }
        int64_t A = (int64_t)((lo >> CF) | (hi << (64 - CF)));
        const uint64_t num = abs64(A), den = (uint64_t)E;
        if (num >= den) {
            break;
        }
        const uint64_t q = div62(num, den);
        int64_t k = A < 0 ? -(int64_t)q : (int64_t)q;
        int ok = 1;
        for (int j = 1; j < m; j++) {
            t[j] = c[j] - mulsh(k, c[m - j], 62);
            if (abs64(t[j]) >> (CF + 9)) {
                ok = 0;
            }
        }
        if (!ok) {
            break;
        }
        t[m] = k >> (62 - CF);
        E -= mulsh(k, mulsh(k, E, 62), 62);
        if (E <= 0) {
            break;
        }
        for (int j = 1; j <= m; j++) {
            c[j] = t[j];
        }
        refl[m] = k;
        err[m] = E;
    }
    return m - 1;
}

/* predictor coefficients c[1..order] (CF fraction bits) from the reflection coefficients */
static void stepup(const int64_t *refl, int order, int64_t *c, int64_t *t)
{
    for (int m = 1; m <= order; m++) {
        for (int j = 1; j < m; j++) {
            t[j] = c[j] - mulsh(refl[m], c[m - j], 62);
        }
        t[m] = refl[m] >> (62 - CF);
        for (int j = 1; j <= m; j++) {
            c[j] = t[j];
        }
    }
}

/* Coefficients rounded to `prec` bits with the largest shift that fits; each one's rounding error
 * is carried into the next, so the errors do not add up. Returns the shift, or -1 if they
 * cannot be written with this precision. */
static int quantise(const int64_t *c, int order, int prec, int16_t *q)
{
    uint64_t cmax = 0;
    for (int j = 1; j <= order; j++) {
        cmax |= abs64(c[j]);
    }
    int shift = prec - 1 - (bitlen64(cmax) - CF);
    if (shift > 15) {
        shift = 15;
    }
    if (shift < 0) {
        return -1;
    }
    const int down = CF - shift;
    const int64_t lim = ((int64_t)1 << (prec - 1)) - 1;
    int64_t carry = 0;
    for (int j = 1; j <= order; j++) {
        int64_t v = c[j] + carry, qv = (v + ((int64_t)1 << (down - 1))) >> down;
        if (qv > lim) {
            qv = lim;
        }
        if (qv < -lim - 1) {
            qv = -lim - 1;
        }
        carry = v - qv * ((int64_t)1 << down);
        q[j - 1] = (int16_t)qv;
    }
    return shift;
}

/* the folded residuals' expected sum for cnt samples, from the prediction error energy */
static uint64_t lpc_est_z(int64_t E, int sr, int sh, uint64_t w2, uint32_t cnt)
{
    uint64_t d = w2 >> 16, q;
    int s2 = 1 + 2 * sh - sr;
    if (!d) {
        d = 1;
    }
    q = (uint64_t)E / d; /* then q * 2^s2 = 2 * variance * 2^16 */
    if (s2 >= 0) {
        if (bitlen64(q) + s2 > 62) {
            q = (uint64_t)1 << 62;
        } else {
            q <<= s2;
        }
    } else {
        q = s2 <= -64 ? 0 : q >> -s2;
    }
    /* mean folded residual = sqrt(2 * variance) for a Laplace source */
    return ((uint64_t)isqrt64(q) * cnt) >> 8;
}

/* How wide the sums of this predictor get, which says how its residual may be worked out.
 * 32-bit arithmetic is exact if the taps' magnitudes times the largest sample stay below 2^30.
 * For sources of 16 bits or fewer that is asked for any samples the subframe's bit depth allows,
 * so a decoder can see it from the coefficients alone and need never take a 64-bit path (0 is
 * returned if it does not hold); deeper sources go to 64 bits here when the block's own peak
 * needs it (wide 2: each residual has to be checked for size).
 * M: one more than the largest magnitude. n16 1: the samples fit 16 bits; 2: the sums over the
 * samples' halves stay inside 2^30, see res_split; then the wider path's result is theirs to
 * the bit */
static int lpc_arith(const Flaco *e, Plan *p, uint32_t M)
{
    uint64_t sum = 0;
    for (int j = 0; j < p->order; j++) {
        sum += (uint32_t)(p->q[j] < 0 ? -p->q[j] : p->q[j]);
    }
    if (e->bits <= 16) {
        if (sum << (p->bsub - 1) > (uint32_t)1 << 30) {
            return 0;
        }
        p->wide = 0;
    } else {
        p->wide = sum * M <= (uint32_t)1 << 30                      ? 0
                  : ((sum * M) >> p->shift) + M < (uint32_t)1 << 30 ? 1
                                                                    : 2;
    }
    p->n16 = !FLACO_NARROW            ? 0
             : !p->wide && M <= 32768 ? 1
             : FLACO_SPLIT && p->wide == 1 && M <= (uint32_t)1 << 27 && sum <= (uint32_t)1 << 18 &&
                     sum * ((M >> 12) + 1) <= (uint32_t)1 << 30
                 ? 2
                 : 0;
    return 1;
}

/* quantise one order's predictor, run it, and keep the plan if it is the smallest so far */
static void try_lpc(Flaco *e, const Src *s, uint32_t n, const int64_t *refl, int order, int frac,
                    int cap, uint32_t M, const Plan *base, Plan *best)
{
    LpcMem *const w = e->lpc;
    int64_t *const c = w->a;
    Plan p = *base;
    int shift, prec;
    uint64_t cmax = 0;
    stepup(refl, order, c, w->b);
    for (int j = 1; j <= order; j++) {
        cmax |= abs64(c[j]);
    }
    prec = frac + 1 + bitlen64(cmax) - CF; /* sign, the bits before the point, the fraction */
    if (prec > cap) {
        prec = cap;
    }
    if (prec < 6) {
        prec = 6;
    }
    /* sources of 16 bits or fewer: subframe bits + precision + floor(log2 order) <= 32 at every
     * level. That is the rule decoders go by when they choose between 32-bit and 64-bit sums, and
     * flac holds its own files to it (on 64-bit machines flac's decoder showed no difference
     * either way; where 64-bit sums are dear it would) */
    if (e->bits <= 16 && prec > 33 - p.bsub - bitlen32((uint32_t)order)) {
        prec = 33 - p.bsub - bitlen32((uint32_t)order);
    }
    p.type = T_LPC;
    p.order = (uint8_t)order;
    p.pf = (uint8_t)finest(e, n, order);
    for (;; prec--) {
        if (prec < 5 || (shift = quantise(c, order, prec, p.q)) < 0) {
            return;
        }
        p.shift = (uint8_t)shift;
        if (lpc_arith(e, &p, M)) {
            break;
        }
    }
    uint32_t any = 0;
    for (int j = 0; j < order; j++) {
        any |= (uint32_t)(p.q[j] ^ (p.q[j] >> 31));
    }
    p.prec = (uint8_t)(bitlen32(any) + 1);
    if (res_pass(e, s, n, &p, PASS_SUM, 0)) {
        return;
    }
    p.head = 8u + p.wasted + (uint32_t)order * p.bsub + 9u + (uint32_t)order * p.prec;
    p.bits = p.head + choose_part(e, n, &p);
    if (p.bits < best->bits) {
        *best = p;
    }
}

static int lpc_maxo(const Flaco *e, uint32_t n)
{
    return (uint32_t)e->max_order > n / 4 ? (int)(n / 4) : e->max_order;
}

/* What linear prediction promises for a channel, before any predictor is run: the reflection
 * coefficients (levinson), and for each order m the estimated bits (l->est[m]: the residual's,
 * from the prediction error, plus the coefficients' at the precision worked out below) and the
 * fraction bits worth writing (l->frac[m]). l->best: the smallest, with the subframe header.
 * r: autocorrelation of the channel as it is (wasted bits still in), scaled by sh; w, bsub: the
 * channel's wasted bits and its bits per sample without them. Arithmetic: integers only; the
 * gain is measured in half bits from err[0] / err[m] (2^12 times it). */
static void lpc_solve(const Flaco *e, const int64_t *r, int maxo, int sh, uint64_t w2, uint32_t n,
                      int w, int bsub, Lpc *l)
{
    LpcMem *const lpc_workspace = e->lpc;
    int64_t *const err = lpc_workspace->err;
    int sr = 0;
    const int lgn = bitlen32(n) - 1;
    l->prec = e->prec;
    l->maxo = r[0] > 0 ? levinson(lpc_workspace, r, maxo, l->refl, err, &sr) : 0;
    l->best = INF;
    for (int m = 1; m <= l->maxo; m++) {
        int k, g2, f;
        /* How finely to write the coefficients. Rounding them to f fraction bits adds noise to the
         * residual: m coefficients, each off by a uniform error of variance 2^-2f / 12, times the
         * signal's power. Against the residual's own power that is x = m 2^G 2^-2f / 12, with
         * 2^G the prediction gain, and it costs about 0.72 x bits a sample. One more bit of
         * precision takes three quarters of that away and costs m bits in the header, so it pays
         * while 0.54 n x > m: f = (G + log2 n - 4.5) / 2. A strongly predictable block gets
         * fine coefficients and an ordinary one does not pay for bits that buy nothing. (Any one
         * fixed precision lost to this on every file tried: 12 bits by 0.03-0.04% on a library of
         * 72 tracks, where 13 and 14 were worse still, while a quiet solo track wanted 14.) */
        /* 2^12 times the gain */
        const uint64_t q = (uint64_t)err[0] / (((uint64_t)err[m] >> 12) + 1);
        g2 = 2 * (bitlen64(q) - 13);
        if (q < ((uint64_t)1 << 31) && bitlen64(q * q) > 2 * bitlen64(q) - 1) {
            g2++; /* half bits */
        }
        if (g2 < 0) {
            g2 = 0;
        }
        /* g2 in half bits; rounded up, less the half bit that measured best */
        f = (g2 + 2 * lgn - 8) / 4;
        if (f < 4) {
            f = 4;
        }
        if (f > 14) {
            f = 14;
        }
        l->frac[m] = (uint8_t)f;
        l->est[m] = rice_est(lpc_est_z(err[m], sr, sh - w, w2, n - (uint32_t)m), n - (uint32_t)m,
                             e->kmax, &k) +
                    (uint32_t)m * (uint32_t)(bsub + f + 2);
        if (l->est[m] < l->best) {
            l->best = l->est[m];
        }
    }
    if (l->best != INF) {
        l->best += 8u + (uint32_t)w + 15u + 4u;
    }
}

/* Runs the predictors that promise most: search + 1 of them, best estimate first (ties: the
 * lower order). Each is quantised and its residual summed (try_lpc); *best keeps the smallest
 * plan. Takes the orders it tries out of l->est (set to INF). */
static void plan_lpc(Flaco *e, const Src *s, uint32_t n, uint32_t M, const Plan *base, Lpc *l,
                     Plan *best, int search)
{
    for (int tries = 0; tries <= search; tries++) {
        int pick = 0;
        for (int m = 1; m <= l->maxo; m++) {
            if (l->est[m] != INF && (!pick || l->est[m] < l->est[pick])) {
                pick = m;
            }
        }
        if (!pick) {
            break;
        }
        l->est[pick] = INF;
        try_lpc(e, s, n, l->refl, pick, l->frac[pick], l->prec, M, base, best);
    }
}

/* -------------------------------------------------------- one channel of a block: what to write */

static uint64_t fixed_est(const Flaco *e, const Stat *st, uint32_t n, int w, int bsub, int *order)
{
    uint64_t best = INF;
    *order = -1;
    for (int k = 0; k <= 4 && (uint32_t)k < n; k++) {
        int kk;
        uint64_t b;
        if (st->big[k] >> 31) {
            continue;
        }
        b = rice_est((st->sum[k] << 1) >> w, n - (uint32_t)k, e->kmax, &kk);
        if (!w && st->part[k] < b) {
            b = st->part[k];
        }
        b += (uint32_t)(k * bsub);
        if (b < best) {
            best = b;
            *order = k;
        }
    }
    return best == INF ? INF : best + 18;
}

/* cheap estimate from the first look alone (used to choose the stereo mode at the faster levels) */
static uint64_t quick_est(const Flaco *e, int kind, uint32_t n, const Stat *st)
{
    int bsub = e->bits + (kind == K_SIDE), w, k;
    uint64_t b, verb;
    if (!st->ne) {
        return 8u + (uint32_t)bsub;
    }
    w = ctz32(st->orv);
    verb = 8u + (uint32_t)w + (uint64_t)n * (uint32_t)(bsub - w);
    b = fixed_est(e, st, n, w, bsub - w, &k);
    return b < verb ? b : verb;
}

/* The plan for one subframe: constant if the channel is; else the cheapest of the linear
 * predictors plan_lpc runs (lpc: their promise, if the caller worked it out already, as frame
 * does for a stereo pair), the best fixed predictor (summed only if its estimate comes within
 * 1/32 of the best so far), and verbatim. Where the winner is within n/2 + 256 bits of
 * verbatim, estimates are too rough: its bits are counted exactly (PASS_COUNT). */
static void plan(Flaco *e, const Src *s, int kind, uint32_t n, const Stat *st, Lpc *lpc,
                 Plan *subplan, int slot)
{
    int bsub = e->bits + (kind == K_SIDE), w, kf;
    uint64_t verb, ef;
    uint32_t M;
    Plan base;
    memset(&base, 0, sizeof base);
    base.kind = (int8_t)kind;
    base.bsub = (uint8_t)bsub;
    if (!st->ne) {
        base.type = T_CONST;
        base.value = st->first;
        base.bits = 8u + (uint32_t)bsub;
        *subplan = base;
        return;
    }
    w = ctz32(st->orv);
    bsub -= w;
    base.wasted = (uint8_t)w;
    base.bsub = (uint8_t)bsub;
    verb = 8u + (uint32_t)w + (uint64_t)n * (uint32_t)bsub;
    M = (st->mag >> w) + 1;
    *subplan = base;
    subplan->bits = INF;
    ef = fixed_est(e, st, n, w, bsub, &kf);
    if (ORD && e->max_order && n >= 128) {
        if (!lpc) {
            LpcMem *const lpc_workspace = e->lpc;
            uint64_t w2;
            const int maxo = lpc_maxo(e, n), mb = bitlen32(st->mag + 1);
            int sh;
            if (e->tapers && n >= 1024) {
                sh = halves(e, s, kind, n, mb, maxo, slot);
                for (int k = 0; k <= maxo; k++) {
                    lpc_workspace->r[0][k] =
                        lpc_workspace->ra[slot][k] + lpc_workspace->rb[slot][k];
                }
                w2 = lpc_workspace->w2a + lpc_workspace->w2b;
            } else {
                sh = autocorr(e, s, kind, n, 0, n, mb, maxo, lpc_workspace->r[0], &w2);
            }
            lpc_solve(e, lpc_workspace->r[0], maxo, sh, w2, n, w, bsub,
                      lpc = &lpc_workspace->lp[slot]);
        }
        plan_lpc(e, s, n, M, &base, lpc, subplan, e->search);
    }
    if (kf >= 0 && ef - (ef >> 5) <= subplan->bits) {
        Plan p = base;
        p.type = T_FIXED;
        p.order = (uint8_t)kf;
        p.wide = e->bits > 26 ? 2 : 0;
        p.pf = (uint8_t)finest(e, n, kf);
        if (!res_pass(e, s, n, &p,
                      !p.wide && subplan->serial && e->held == subplan->serial ? PASS_PEEK
                                                                               : PASS_SUM,
                      0)) {
            p.head = 8u + (uint32_t)w + (uint32_t)(kf * bsub);
            p.bits = p.head + choose_part(e, n, &p);
            if (p.bits < subplan->bits) {
                *subplan = p;
            }
        }
    }
    /* too close to call from an estimate: count */
    if (subplan->bits < verb && subplan->bits + (n >> 1) + 256 >= verb) {
        uint64_t exact;
        if (e->ready != subplan->serial) {
            res_pass(e, s, n, subplan, PASS_SUM, 0);
        }
        res_pass(e, s, n, subplan, PASS_COUNT, &exact);
        subplan->bits = subplan->head + 6 + exact;
    }
    if (subplan->bits >= verb) {
        *subplan = base;
        subplan->type = T_VERB;
        subplan->bits = verb;
    }
}

/* The levels with more tapers. The block's two halves are correlated separately, each under its
 * own taper; the sum of the two serves as the block's correlation for the first predictor. Then
 * the predictor fitted to each half alone is run over the whole block as well, and the smallest
 * result kept: where music changes inside the block, one half's predictor often beats the
 * compromise (0.13% of the file on a CD track, 1.4% on a busy one).
 * Running a predictor over the block is the costly part, and nine times in ten it gains nothing.
 * The blocks where it does are those where the halves disagree: where the two halves' own
 * predictors promise, between them, clearly fewer bits than the block's predictor does. Trying
 * only where that promise is 1/128 better keeps nine tenths of the gain for a fifth of the work;
 * each level says how much it asks. Level 8 asks for 1/2048: that drops the blocks where the
 * halves promise nothing at all, a tenth of the level's work for 0.002% of the file (72 tracks).
 * Levels 9 and 10 try everywhere.
 * (What did not work as a guide: costing each candidate over both halves from the correlations,
 * which is a quadratic form and cheap. Its ranking of the candidates was no better than chance.) */
static void refine(Flaco *e, const Src *s, int kind, uint32_t n, const Stat *st, Plan *subplan,
                   int slot)
{
    LpcMem *const lpc_workspace = e->lpc;
    if (!ORD || !e->tapers || !e->max_order || n < 1024 ||
        (subplan->type != T_LPC && subplan->type != T_FIXED)) {
        return;
    }
    Plan base, best = *subplan;
    const uint32_t M = (st->mag >> subplan->wasted) + 1;
    const uint64_t verb = 8u + subplan->wasted + (uint64_t)n * subplan->bsub;
    const int maxo = lpc_maxo(e, n);
    memset(&base, 0, sizeof base);
    base.kind = (int8_t)kind;
    base.wasted = subplan->wasted;
    base.bsub = subplan->bsub;
    const uint64_t whole = lpc_workspace->lp[slot].best;
    lpc_solve(e, lpc_workspace->ra[slot], maxo, lpc_workspace->sh[slot], lpc_workspace->w2a, n,
              subplan->wasted, subplan->bsub, &lpc_workspace->lpx);
    lpc_solve(e, lpc_workspace->rb[slot], maxo, lpc_workspace->sh[slot], lpc_workspace->w2b, n,
              subplan->wasted, subplan->bsub, &lpc_workspace->lpy);
    if (whole == INF || lpc_workspace->lpx.best == INF || lpc_workspace->lpy.best == INF) {
        return;
    }
    if (VBS(e)) { /* (what vb_search goes by) */
        e->gx += lpc_workspace->lpx.best + lpc_workspace->lpy.best;
        e->gw += 2 * whole;
    }
    if (e->gate &&
        lpc_workspace->lpx.best + lpc_workspace->lpy.best + (whole >> e->gate) >= 2 * whole) {
        return;
    }
    plan_lpc(e, s, n, M, &base, &lpc_workspace->lpx, &best, 0);
    plan_lpc(e, s, n, M, &base, &lpc_workspace->lpy, &best, 0);
    if (e->tapers > 1) { /* and each third; then each pair of thirds */
        uint64_t w2[3];
        int sh = 0;
        for (int h = 0; h < 3; h++) {
            const uint32_t from = (uint32_t)((uint64_t)n * (uint32_t)h / 3),
                           to = (uint32_t)((uint64_t)n * (uint32_t)(h + 1) / 3);
            sh = autocorr(e, s, kind, n, from, to - from, bitlen32(st->mag + 1), maxo,
                          lpc_workspace->r[1 + h], &w2[h]);
            lpc_solve(e, lpc_workspace->r[1 + h], maxo, sh, w2[h], n, subplan->wasted,
                      subplan->bsub, &lpc_workspace->lpx);
            plan_lpc(e, s, n, M, &base, &lpc_workspace->lpx, &best, 0);
        }
        for (int h = 0; h < 3 && e->tapers > 2; h++) {
            const int i = h == 2, j = 2 - (h == 0); /* thirds 0+2, 0+1, 1+2 */
            for (int k = 0; k <= maxo; k++) {
                lpc_workspace->r[0][k] = lpc_workspace->r[1 + i][k] + lpc_workspace->r[1 + j][k];
            }
            lpc_solve(e, lpc_workspace->r[0], maxo, sh, w2[i] + w2[j], n, subplan->wasted,
                      subplan->bsub, &lpc_workspace->lpx);
            plan_lpc(e, s, n, M, &base, &lpc_workspace->lpx, &best, 0);
        }
    }
    if (best.bits >= subplan->bits) {
        return;
    }
    /* as in plan: too close to verbatim to go by an estimate */
    if (best.bits + (n >> 1) + 256 >= verb) {
        uint64_t exact;
        if (e->ready != best.serial) {
            res_pass(e, s, n, &best, PASS_SUM, 0);
        }
        res_pass(e, s, n, &best, PASS_COUNT, &exact);
        best.bits = best.head + 6 + exact;
        if (best.bits >= subplan->bits) {
            return;
        }
    }
    *subplan = best;
}

/* ------------------------------------------------------------------ writing (9.1, 9.2) */

static void write_sub(Flaco *e, const Src *s, uint32_t n, Plan *subplan)
{
    static const uint8_t code[4] = { 0, 1, 8, 31 };
    const int w = subplan->wasted, bsub = subplan->bsub, order = subplan->order;
    int32_t *x = e->work + HIST;
    put(e, (uint32_t)(code[subplan->type] + (subplan->type >= T_FIXED ? order : 0)) << 1 | (w != 0),
        8);
    if (w) {
        put(e, 1, w);
    }
    if (subplan->type == T_CONST) {
        put_s(e, subplan->value, bsub);
        return;
    }
    if (subplan->type == T_VERB) {
        for (uint32_t pos = 0, m; pos < n; pos += m) {
            m = n - pos < CHUNK ? n - pos : CHUNK;
            fetch(s, subplan->kind, pos, m, w, x);
            for (uint32_t i = 0; i < m; i++) {
                put_s(e, x[i], bsub);
            }
        }
        return;
    }
    if (e->ready != subplan->serial) {
        res_pass(e, s, n, subplan, PASS_SUM, 0);
    }
    fetch(s, subplan->kind, 0, (uint32_t)order, w, x);
    for (int i = 0; i < order; i++) {
        put_s(e, x[i], bsub);
    }
    if (subplan->type == T_LPC) {
        put(e, (uint32_t)subplan->prec - 1, 4);
        put(e, subplan->shift, 5);
        for (int i = 0; i < order; i++) {
            put_s(e, subplan->q[i], subplan->prec);
        }
    }
    put(e, subplan->m5, 2);
    put(e, subplan->pord, 4);
    res_pass(e, s, n, subplan, PASS_WRITE, 0);
}

static void frame_header(Flaco *e, uint32_t n, int chan)
{
    uint8_t h[16];
    int k = 0, bc;
    /* the frame's number, or its first sample's (9.1.5) */
    uint64_t f = VBS(e) ? e->samples : e->frames;
    uint32_t crc = 0;
    if (n == 192) {
        bc = 1;
    } else if (n == 576 || n == 1152 || n == 2304 || n == 4608) {
        bc = 2 + ctz32(n / 576);
    } else if (n >= 256 && n <= 32768 && !(n & (n - 1))) {
        bc = ctz32(n);
    } else {
        bc = n <= 256 ? 6 : 7;
    }
    h[k++] = 0xFF;
    h[k++] = (uint8_t)(0xF8 | (VBS(e) ? 1 : 0)); /* sync code; blocks all of one size, or not */
    h[k++] = (uint8_t)(bc << 4 | e->rate_code);
    h[k++] = (uint8_t)(chan << 4 | e->bits_code << 1);
    if (f < 0x80) {
        h[k++] = (uint8_t)f; /* coded like UTF-8 */
    } else {
        int more = f < 0x800         ? 1
                   : f < 0x10000     ? 2
                   : f < 0x200000    ? 3
                   : f < 0x4000000   ? 4
                   : f < 0x80000000u ? 5
                                     : 6;
        h[k++] = (uint8_t)((0xFF00 >> (more + 1)) | (f >> (6 * more)));
        while (more--) {
            h[k++] = (uint8_t)(0x80 | ((f >> (6 * more)) & 0x3F));
        }
    }
    if (bc == 6) {
        h[k++] = (uint8_t)(n - 1);
    }
    if (bc == 7) {
        h[k++] = (uint8_t)((n - 1) >> 8);
        h[k++] = (uint8_t)(n - 1);
    }
    if (e->rate_code == 12) {
        h[k++] = (uint8_t)(e->rate / 1000);
    }
    if (e->rate_code == 13) {
        h[k++] = (uint8_t)(e->rate >> 8);
        h[k++] = (uint8_t)e->rate;
    }
    if (e->rate_code == 14) {
        h[k++] = (uint8_t)((e->rate / 10) >> 8);
        h[k++] = (uint8_t)(e->rate / 10);
    }
    for (int i = 0; i < k; i++) { /* CRC-8, polynomial x^8 + x^2 + x + 1 (9.1.8) */
        crc ^= h[i];
        for (int b = 0; b < 8; b++) {
            crc = crc & 0x80 ? (crc << 1) ^ 0x07 : crc << 1;
        }
        crc &= 0xFF;
    }
    h[k++] = (uint8_t)crc;
    for (int i = 0; i < k; i++) {
        put(e, h[i], 8);
    }
}

static void out_byte(Flaco *e, uint32_t b)
{
    if (e->n == FLACO_BUF) {
        out_flush(e);
    }
    e->buf[e->n++] = (uint8_t)b;
    e->bytes++;
}

/* A frame: each channel's plan, and for two channels which pair to code (4.2). With fp (two
 * channels only) the plans are handed back and nothing is written; without, the frame's header
 * and subframes are written. */
typedef struct {
    Plan subplan[2];
    uint64_t bits;
    uint32_t n;
    uint8_t chan;
} FramePlan;

static int frame(Flaco *e, const Src *s, uint32_t n, FramePlan *fp_)
{
    FramePlan *const fp = FLACO_VARBLOCK ? fp_ : 0;
    if (!(e->channels == 2 && e->stereo && e->bits < 32)) { /* each channel by itself */
        Stat st;
        Plan subplan;
        frame_header(e, n, e->channels - 1);
        for (int c = 0; c < e->channels; c++) {
            collect(e, s, c, n, &st);
            if (e->bits < 32 && (st.mag >> (e->bits - 1))) {
                return e->err = FLACO_ERR_RANGE;
            }
            plan(e, s, c, n, &st, 0, &subplan, 0);
            refine(e, s, c, n, &st, &subplan, 0);
            write_sub(e, s, n, &subplan);
        }
        return 0;
    }
    {
        static const int8_t pair[4][2] = {
            { 0, 1 }, { 0, K_SIDE }, { K_SIDE, 1 }, { K_MID, K_SIDE }
        };
        static const uint8_t chan[4] = { 1, 8, 9, 10 };
        Plan subplan;
        Stat sts[4];
        uint64_t b[4];
        int mode = 0;
        static const int8_t kinds[4] = { 0, 1, K_MID, K_SIDE };
        for (int i = 0; i < 4; i++) {
            collect(e, s, kinds[i], n, &sts[i]);
        }
        if (e->bits < 32 && ((sts[0].mag | sts[1].mag) >> (e->bits - 1))) {
            return e->err = FLACO_ERR_RANGE;
        }
        if (e->stereo < 3) {
            LpcMem *const lpc_workspace = e->lpc;
            Lpc *const lp = lpc_workspace ? lpc_workspace->lp : 0;
            const int lpc_on = ORD && e->stereo == 2 && e->max_order && n >= 128;
            if (lpc_on) {
                /* linear prediction's promise for all four, from three correlations: mid's follows
                 * from the others, since 4 mid^2 + side^2 = 2 (left^2 + right^2) at every lag.
                 * That is the exact half sum's; the mid channel as coded is rounded down, which
                 * adds noise of variance 1/16 that the predictor has to know about (without it,
                 * files came out 0.14% larger) */
                int64_t(*const r)[ORD + 1] = lpc_workspace->r;
                uint64_t w2 = 0;
                const int maxo = lpc_maxo(e, n),
                          mb = bitlen32((sts[0].mag | sts[1].mag | sts[3].mag) + 1);
                int sh = 0;
                if (e->tapers && n >= 1024) { /* the same, a half of the block at a time */
                    for (int i = 0; i < 4; i++) {
                        if (i != 2) {
                            sh = halves(e, s, kinds[i], n, mb, maxo, i);
                        }
                    }
                    lpc_workspace->sh[2] = sh;
                    for (int k = 0; k <= maxo; k++) {
                        lpc_workspace->ra[2][k] =
                            (2 * (lpc_workspace->ra[0][k] + lpc_workspace->ra[1][k]) -
                             lpc_workspace->ra[3][k]) >>
                            2;
                        lpc_workspace->rb[2][k] =
                            (2 * (lpc_workspace->rb[0][k] + lpc_workspace->rb[1][k]) -
                             lpc_workspace->rb[3][k]) >>
                            2;
                    }
                    if (2 * sh < 60) {
                        lpc_workspace->ra[2][0] += (int64_t)((lpc_workspace->w2a >> (2 * sh)) >> 4);
                        lpc_workspace->rb[2][0] += (int64_t)((lpc_workspace->w2b >> (2 * sh)) >> 4);
                    }
                    for (int i = 0; i < 4; i++) {
                        for (int k = 0; k <= maxo; k++) {
                            r[i][k] = lpc_workspace->ra[i][k] + lpc_workspace->rb[i][k];
                        }
                    }
                    w2 = lpc_workspace->w2a + lpc_workspace->w2b;
                } else {
                    for (int i = 0; i < 4; i++) {
                        if (i != 2) {
                            sh = autocorr(e, s, kinds[i], n, 0, n, mb, maxo, r[i], &w2);
                        }
                    }
                    for (int k = 0; k <= maxo; k++) {
                        r[2][k] = (2 * (r[0][k] + r[1][k]) - r[3][k]) >> 2;
                    }
                    if (2 * sh < 60) {
                        r[2][0] += (int64_t)((w2 >> (2 * sh)) >> 4);
                    }
                }
                for (int i = 0; i < 4; i++) {
                    if (sts[i].ne) {
                        int w = ctz32(sts[i].orv);
                        lpc_solve(e, r[i], maxo, sh, w2, n, w, e->bits + (i == 3) - w, &lp[i]);
                    }
                }
            }
            for (int i = 0; i < 4; i++) {
                b[i] = quick_est(e, kinds[i], n, &sts[i]);
                if (lpc_on && sts[i].ne && lp[i].best < b[i]) {
                    b[i] = lp[i].best;
                }
            }
            uint64_t t[4] = { b[0] + b[1], b[0] + b[3], b[3] + b[1], b[2] + b[3] };
            for (int i = 1; i < 4; i++) {
                if (t[i] < t[mode]) {
                    mode = i;
                }
            }
            if (fp) {
                fp->chan = chan[mode];
            } else {
                frame_header(e, n, chan[mode]);
            }
            for (int c = 0; c < 2; c++) {
                int kind = pair[mode][c], i = kind == K_MID ? 2 : kind == K_SIDE ? 3 : kind;
                plan(e, s, kind, n, &sts[i], lpc_on && sts[i].ne ? &lp[i] : 0, &subplan, i);
                refine(e, s, kind, n, &sts[i], &subplan, i);
                if (fp) {
                    fp->subplan[c] = subplan;
                } else {
                    write_sub(e, s, n, &subplan);
                }
            }
        } else {
            Plan pls[4];
            for (int i = 0; i < 4; i++) {
                plan(e, s, kinds[i], n, &sts[i], 0, &pls[i], i);
            }
            uint64_t t[4] = { pls[0].bits + pls[1].bits, pls[0].bits + pls[3].bits,
                              pls[3].bits + pls[1].bits, pls[2].bits + pls[3].bits };
            for (int i = 1; i < 4; i++) {
                if (t[i] < t[mode]) {
                    mode = i;
                }
            }
            if (fp) {
                fp->chan = chan[mode];
            } else {
                frame_header(e, n, chan[mode]);
            }
            for (int c = 0; c < 2; c++) {
                int kind = pair[mode][c], i = kind == K_MID ? 2 : kind == K_SIDE ? 3 : kind;
                refine(e, s, kind, n, &sts[i], &pls[i], i);
                if (fp) {
                    fp->subplan[c] = pls[i];
                } else {
                    write_sub(e, s, n, &pls[i]);
                }
            }
        }
    }
    if (fp) {
        fp->n = n;
        fp->bits = VB_FRAME + fp->subplan[0].bits + fp->subplan[1].bits;
    }
    return 0;
}

/* the stream's books: a frame of n samples and fb bytes, at byte `start` */
static void books(Flaco *e, uint32_t n, uint64_t start, uint32_t fb)
{
    if (!e->frames || fb < e->min_frame) {
        e->min_frame = fb;
    }
    if (fb > e->max_frame) {
        e->max_frame = fb;
    }
    if (VBS(e)) { /* (the smallest: but for the stream's last, 8.2) */
        if (e->last_block && e->last_block < e->min_block) {
            e->min_block = e->last_block;
        }
        if (n > e->max_block) {
            e->max_block = (uint16_t)n;
        }
        e->last_block = (uint16_t)n;
    }
    if (e->on_frame) {
        e->on_frame(e->user, e->samples, start, n, fb);
    }
    e->frames++;
    e->samples += n;
}

/* the frame's last bits, its CRC, and the stream's books */
static void frame_end(Flaco *e, uint32_t n, uint64_t start)
{
    if (e->fill & 7) {
        put(e, 0, 8 - (int)(e->fill & 7)); /* frame footer (9.3) */
    }
    while (e->fill) {
        e->fill -= 8;
        out_byte(e, (uint32_t)(e->acc >> e->fill) & 0xFF);
    }
    crc_pending(e);
    {
        uint32_t c = e->crc;
        out_byte(e, c >> 8);
        out_byte(e, c & 0xFF);
    }
    e->crc_from = e->n;
    e->crc = 0;
    books(e, n, start, (uint32_t)(e->bytes - start));
}

/* Blocks of varying size (levels 9 and 10). A block is planned whole and, if its halves promise
 * enough, as two blocks of half the size, each of which is treated the same way, down to VB_MIN
 * samples; whichever takes fewer bits is written. The promise is that of the halves' own predictors
 * against the whole block's, which refine has worked out anyway: where they agree the signal does
 * not change inside the block, and cutting it would only pay for more headers. (On a library of 72
 * tracks, blocks of 4096: asking for 1/128 made files 0.16% smaller than level 8 for 1.8 times its
 * time, 1/512 another 0.02%, trying every cut 0.19% in all for 3.5 times. Starting from 16384 the
 * same search found 0.18% more than from 4096, from 32768 less again.) e->vb holds a whole block's
 * plan for each depth, then the plans chosen so far in the order of the audio; cnt counts those. */
#if FLACO_VARBLOCK
static Src src_at(const Src *s, uint32_t off)
{
    Src t = *s;
    if (t.p16) {
        t.p16 += (size_t)off * t.ch;
    } else {
        t.p32 += (size_t)off * t.ch;
    }
    return t;
}

static int vb_search(Flaco *e, const Src *s, uint32_t n, int depth, int *cnt, uint64_t *bits)
{
    /* (a whole block's plan for each depth, then the leaves) */
    FramePlan *const whole = e->vb, *const leaf = whole + VB_DEPTH;
    const int at = *cnt;
    FramePlan *const w = depth < VB_DEPTH ? &whole[depth] : &leaf[at];
    int r;
    e->gx = e->gw = 0;
    if ((r = frame(e, s, n, w)) != 0) {
        return r;
    }
    if (depth < VB_DEPTH && n >= 2 * VB_MIN && !(n & 1) && e->gw &&
        e->gx + (e->gw >> e->vbs) < e->gw) {
        uint64_t b0, b1;
        const Src t = src_at(s, n / 2);
        if ((r = vb_search(e, s, n / 2, depth + 1, cnt, &b0)) != 0 ||
            (r = vb_search(e, &t, n / 2, depth + 1, cnt, &b1)) != 0) {
            return r;
        }
        if (b0 + b1 < w->bits) {
            *bits = b0 + b1;
            return 0;
        }
        *cnt = at;
    }
    if (w != &leaf[at]) {
        leaf[at] = *w;
    }
    *cnt = at + 1;
    *bits = w->bits;
    return 0;
}

/* the smallest block the cutting can make of a whole one */
static uint32_t vb_smallest(uint32_t n)
{
    for (int d = 0; d < VB_DEPTH && n >= 2 * VB_MIN && !(n & 1); d++) {
        n /= 2;
    }
    return n;
}
#endif

#if FLACO_VARBLOCK
/* a block as the frames vb_search found best */
static int vb_block(Flaco *e, const Src *s, uint32_t n)
{
    FramePlan *const leaf = (FramePlan *)e->vb + VB_DEPTH;
    int cnt = 0, r;
    uint64_t bits;
    uint32_t off = 0;
    if ((r = vb_search(e, s, n, 0, &cnt, &bits)) != 0) {
        return r;
    }
    for (int i = 0; i < cnt; i++) {
        FramePlan *const fp = &leaf[i];
        const Src t = src_at(s, off);
        const uint64_t from = e->bytes;
        frame_header(e, fp->n, fp->chan);
        write_sub(e, &t, fp->n, &fp->subplan[0]);
        write_sub(e, &t, fp->n, &fp->subplan[1]);
        frame_end(e, fp->n, from);
        off += fp->n;
    }
    return e->err;
}
#endif

static int encode_block(Flaco *e, const Src *s, uint32_t n)
{
    const uint64_t start = e->bytes;
    int r;
    if (e->err) {
        return e->err;
    }
    if (e->finished || e->ended || !n || n > e->block || e->frames >= 0x7FFFFFFF ||
        (VBS(e) && (e->samples + n) >> 36)) {
        return e->err = FLACO_ERR_STATE;
    }
    if (n < e->block) { /* a short block ends the stream; */
        e->ended = 1;
        if (!e->frames) {
            e->vbs = 0; /* (if it is all there is, that is a stream of one block size) */
        }
    }
    /* (flaco_encode_pcm hashes as it takes the bytes in) */
    if (!(e->flags & FLACO_NO_MD5) && e->hashed < n) {
        Src t = *s;
        if (t.p16) {
            t.p16 += (size_t)e->hashed * t.ch;
        } else {
            t.p32 += (size_t)e->hashed * t.ch;
        }
        md5_pcm(e, &t, n - e->hashed);
    }
    e->hashed = 0;
#if FLACO_VARBLOCK
    if (e->vbs && n == e->block) {
        return vb_block(e, s, n);
    }
#endif
    if ((r = frame(e, s, n, 0)) != 0) {
        return r;
    }
    frame_end(e, n, start);
    return e->err;
}

/* ------------------------------------------------------------------ the interface */

typedef struct {
    uint8_t max_order, max_partition_order, stereo, search, prec, tapers, gate, vbs;
    uint32_t block;
    size_t sums, lpc, vb, win, res, c16, pcm;
} Setup;

/* The level's settings and the sizes of the parts of the caller's memory. flaco_init lays the
 * parts out in this order, each a multiple of 8 bytes from an 8-byte aligned start:
 *   sums  2 << max_partition_order uint64_t: partition sums, every order (res_pass)
 *   lpc   LpcMem, without its halves' rows (ra, rb) where no level uses them; 0 without
 *         linear prediction
 *   vb    VB_DEPTH + (block / smallest cut) FramePlans: the search over block sizes
 *   win   block / 4 taper weights (autocorr)
 *   res   a whole block's residual, or CHUNK samples' (FLACO_NO_RESIDUAL, or short blocks)
 *   c16   the channel copy of the top levels (see res_pass), 2 or 4 bytes a sample
 *   pcm   the block buffer (flaco_encode*); none with FLACO_NO_BUFFER
 * flaco_mem is their sum; it is known from the configuration alone, before the first sample. */
static int setup(const FlacoConfig *c, Setup *u)
{
    if (!c || c->channels < 1 || c->channels > FLACO_MAX_CHANNELS || c->bits < 4 || c->bits > 32 ||
        c->rate < 1 || c->rate > 1048575 || c->level < 0 || c->level > 10 ||
        (c->block && (c->block < 16 || c->block > 65535)) || c->total >> 36) {
        return FLACO_ERR_ARG;
    }
    /* (level 9 is the most the streamable subset allows, and above 48 kHz that is all level 10
     * does) */
    const int lv = c->level == 9 && c->rate > 48000 ? 10 : c->level;
    u->max_order = levels[lv].order;
    if (u->max_order > ORD) {
        u->max_order = ORD;
    }
    u->max_partition_order = levels[lv].max_partition_order;
    u->stereo = levels[lv].stereo;
    u->search = levels[lv].search;
    u->prec = levels[lv].prec;
    u->tapers = levels[lv].tapers;
    u->gate = levels[lv].gate;
    /* Blocks are cut for two channels only so far. Where they are not cut, a level that counts
     * on cutting keeps to blocks of 4096: long blocks left whole are larger on most music, and a
     * frame of 16384 samples in 7 or 8 channels can pass 200 KB, which FFmpeg 6.1 does not read
     * (nor from flac's own encoder: it returns no audio and no error) */
    const int cut =
        FLACO_VARBLOCK && levels[lv].split && u->max_order && c->channels == 2 && c->bits < 32;
    u->block = c->block ? c->block : levels[lv].split && !cut ? 4096 : levels[lv].block;
    u->vbs = 0;
    u->vb = 0;
#if FLACO_VARBLOCK /* (and only if a block can be cut at all) */
    if (cut && vb_smallest(u->block) < u->block) {
        u->vbs = levels[lv].split;
        u->vb =
            ((VB_DEPTH + u->block / vb_smallest(u->block)) * sizeof(FramePlan) + 7) & ~(size_t)7;
    }
#endif
    u->sums = (2 * sizeof(uint64_t)) << u->max_partition_order;
    /* (the halves' rows only where used) */
    u->lpc =
        u->max_order ? ((u->tapers ? sizeof(LpcMem) : offsetof(LpcMem, ra)) + 7) & ~(size_t)7 : 0;
    u->win = u->max_order ? ((size_t)u->block / 4 * sizeof(uint16_t) + 7) & ~(size_t)7 : 0;
    u->res =
        sizeof(int32_t) * (c->flags & FLACO_NO_RESIDUAL || u->block < CHUNK ? CHUNK : u->block);
    /* a copy of one channel's block where many predictors are run over it (the top levels: the
     * channel is brought together once and each predictor reads it from there): in 16 bits if
     * the source has no more, else as two 16-bit halves or as it is, four bytes a sample either
     * way. (At the levels below it gained nothing.) */
    u->c16 = FLACO_NARROW && u->max_order && !(c->flags & FLACO_NO_RESIDUAL) &&
                     (u->search || u->tapers > 2)
                 ? ((size_t)u->block * (c->bits <= 16 ? 1 : 2) * sizeof(int16_t) + 7) & ~(size_t)7
                 : 0;
    u->pcm =
        c->flags & FLACO_NO_BUFFER ? 0 : (size_t)u->block * c->channels * (c->bits <= 16 ? 2 : 4);
    return 0;
}

size_t flaco_mem(const FlacoConfig *c)
{
    Setup u;
    return setup(c, &u) ? 0 : u.sums + u.lpc + u.vb + u.win + u.res + u.c16 + u.pcm;
}

uint32_t flaco_block_size(const FlacoConfig *c)
{
    Setup u;
    return setup(c, &u) ? 0 : u.block;
}

size_t flaco_max_frame(const FlacoConfig *c)
{
    Setup u;
    if (setup(c, &u)) {
        return 0;
    }
    /* header 16 at most; each subframe at most its samples as they are, 8 bits of header, and one
     * more bit per sample for a side channel; 2 of CRC */
    return 16 +
           ((size_t)c->channels * 8 + (size_t)u.block * ((size_t)c->channels * c->bits + 1) + 7) /
               8 +
           2;
}

int flaco_init(Flaco *e, const FlacoConfig *c, void *mem, size_t mem_bytes, flaco_write_fn write,
               void *user)
{
    static const uint32_t rates[11] = { 88200, 176400, 192000, 8000,  16000, 22050,
                                        24000, 32000,  44100,  48000, 96000 };
    Setup u;
    int r;
    uint8_t *m = mem;
    if (!e || !write) {
        return FLACO_ERR_ARG;
    }
    if ((r = setup(c, &u)) != 0) {
        return r;
    }
    if (!mem || mem_bytes < u.sums + u.lpc + u.vb + u.win + u.res + u.c16 + u.pcm ||
        (uintptr_t)mem % sizeof(uint64_t)) {
        return FLACO_ERR_MEM;
    }
    memset(e, 0, sizeof *e);
    e->channels = (uint8_t)c->channels;
    e->bits = (uint8_t)c->bits;
    e->rate = c->rate;
    e->total = c->total;
    e->flags = (uint8_t)c->flags;
    e->max_order = u.max_order;
    e->pmax = u.max_partition_order;
    e->stereo = u.stereo;
    e->search = u.search;
    e->prec = u.prec;
    e->kmax = c->bits <= 16 ? 14 : 30;
    e->tapers = u.tapers;
    e->gate = u.gate;
    e->block = u.block;
    e->vbs = u.vbs;
    e->min_block = 0xFFFF;
    e->buf16 = c->bits <= 16;
    e->write = write;
    e->user = user;
    e->sums = mem;
    m += u.sums;
    e->lpc = u.lpc ? m : 0;
    m += u.lpc;
    e->vb = u.vb ? m : 0;
    m += u.vb;
    e->win = (uint16_t *)m;
    m += u.win;
    e->res = (int32_t *)m;
    m += u.res;
    e->res_n = c->flags & FLACO_NO_RESIDUAL ? 0 : (uint32_t)(u.res / sizeof(int32_t));
#if FLACO_NARROW
    e->c16 = u.c16 ? (int16_t *)m : 0;
    e->c16_frame = 0xFFFFFFFF;
#endif
    m += u.c16;
    e->pcm = u.pcm ? m : 0;
    for (int i = 0; i < 11; i++) {
        if (c->rate == rates[i]) {
            e->rate_code = (uint8_t)(i + 1);
        }
    }
    if (!e->rate_code) {
        e->rate_code = c->rate % 1000 == 0 && c->rate <= 255000 ? 12
                       : c->rate <= 65535                       ? 13
                       : c->rate % 10 == 0 && c->rate <= 655350 ? 14
                                                                : 0;
    }
    e->bits_code = c->bits == 8    ? 1
                   : c->bits == 12 ? 2
                   : c->bits == 16 ? 4
                   : c->bits == 20 ? 5
                   : c->bits == 24 ? 6
                   : c->bits == 32 ? 7
                                   : 0;
    e->md5.a = 0x67452301;
    e->md5.b = 0xEFCDAB89;
    e->md5.c = 0x98BADCFE;
    e->md5.d = 0x10325476;
    return 0;
}

void flaco_streaminfo(const Flaco *e, uint8_t out[34])
{
    uint64_t total = e->finished ? e->samples : e->total;
    uint32_t lo = e->finished ? e->min_frame : 0, hi = e->finished ? e->max_frame : 0;
    if (total >> 36) {
        total = 0;
    }
    if (hi >> 24) {
        lo = hi = 0;
    }
    out[0] = out[2] = (uint8_t)(e->block >> 8);
    out[1] = out[3] = (uint8_t)e->block;
#if FLACO_VARBLOCK
    if (e->vbs) { /* before the end: the bounds; after: what was used */
        const uint32_t hi_b = e->finished && e->max_block ? e->max_block : e->block;
        const uint32_t lo_b = !e->finished          ? vb_smallest(e->block)
                              : e->min_block < hi_b ? e->min_block
                                                    : hi_b;
        out[0] = (uint8_t)(lo_b >> 8);
        out[1] = (uint8_t)lo_b;
        out[2] = (uint8_t)(hi_b >> 8);
        out[3] = (uint8_t)hi_b;
    }
#endif
    out[4] = (uint8_t)(lo >> 16);
    out[5] = (uint8_t)(lo >> 8);
    out[6] = (uint8_t)lo;
    out[7] = (uint8_t)(hi >> 16);
    out[8] = (uint8_t)(hi >> 8);
    out[9] = (uint8_t)hi;
    out[10] = (uint8_t)(e->rate >> 12);
    out[11] = (uint8_t)(e->rate >> 4);
    out[12] = (uint8_t)(e->rate << 4 | (e->channels - 1u) << 1 | (e->bits - 1u) >> 4);
    out[13] = (uint8_t)((e->bits - 1u) << 4 | (uint32_t)(total >> 32));
    out[14] = (uint8_t)(total >> 24);
    out[15] = (uint8_t)(total >> 16);
    out[16] = (uint8_t)(total >> 8);
    out[17] = (uint8_t)total;
    memcpy(out + 18, e->digest, 16);
}

int flaco_block(Flaco *e, const int32_t *pcm, uint32_t n)
{
    Src s = { 0, pcm, e->channels };
    if (e->have) {
        return e->err = FLACO_ERR_STATE;
    }
    return encode_block(e, &s, n);
}
int flaco_block_s16(Flaco *e, const int16_t *pcm, uint32_t n)
{
    Src s = { pcm, 0, e->channels };
    if (e->bits > 16 || e->have) {
        return e->err = FLACO_ERR_STATE;
    }
    return encode_block(e, &s, n);
}

static int held_block(Flaco *e)
{
    Src s = { e->buf16 ? e->pcm : 0, e->buf16 ? 0 : e->pcm, e->channels };
    uint32_t n = e->have;
    e->have = 0;
    return encode_block(e, &s, n);
}

long flaco_encode(Flaco *e, const int32_t *pcm, size_t frames)
{
    const unsigned C = e->channels;
    if (e->err) {
        return e->err;
    }
    if (!e->pcm || e->finished) {
        return e->err = FLACO_ERR_STATE;
    }
    for (size_t at = 0; at < frames;) {
        if (!e->have && frames - at >= e->block) { /* a whole block: straight from the caller */
            Src s = { 0, pcm + at * C, C };
            int r = encode_block(e, &s, e->block);
            if (r) {
                return r;
            }
            at += e->block;
            continue;
        }
        size_t k = e->block - e->have;
        if (k > frames - at) {
            k = frames - at;
        }
        if (e->buf16) {
            int16_t *d = (int16_t *)e->pcm + (size_t)e->have * C;
            for (size_t i = 0; i < k * C; i++) {
                d[i] = (int16_t)pcm[at * C + i];
            }
        } else {
            memcpy((int32_t *)e->pcm + (size_t)e->have * C, pcm + at * C, k * C * sizeof *pcm);
        }
        e->have += (uint32_t)k;
        at += k;
        if (e->have == e->block && held_block(e)) {
            return e->err;
        }
    }
    return (long)frames;
}

long flaco_encode_s16(Flaco *e, const int16_t *pcm, size_t frames)
{
    const unsigned C = e->channels;
    if (e->err) {
        return e->err;
    }
    if (!e->pcm || e->finished || e->bits > 16) {
        return e->err = FLACO_ERR_STATE;
    }
    for (size_t at = 0; at < frames;) {
        if (!e->have && frames - at >= e->block) {
            Src s = { pcm + at * C, 0, C };
            int r = encode_block(e, &s, e->block);
            if (r) {
                return r;
            }
            at += e->block;
            continue;
        }
        size_t k = e->block - e->have;
        if (k > frames - at) {
            k = frames - at;
        }
        memcpy((int16_t *)e->pcm + (size_t)e->have * C, pcm + at * C, k * C * sizeof *pcm);
        e->have += (uint32_t)k;
        at += k;
        if (e->have == e->block && held_block(e)) {
            return e->err;
        }
    }
    return (long)frames;
}

/* The bytes are what 8.2 wants hashed as they stand, so they go to the hash from here and the
 * samples to the block buffer in one step: a file's 24-bit audio is not unpacked by the caller
 * and packed again for the hash. (hashed: how many of the held block's frames are hashed already,
 * should other calls have put some in before) */
long flaco_encode_pcm(Flaco *e, const void *bytes, size_t frames)
{
    const unsigned C = e->channels, by = (e->bits + 7u) / 8;
    const uint8_t *b = bytes;
    if (e->err) {
        return e->err;
    }
    if (!e->pcm || e->finished) {
        return e->err = FLACO_ERR_STATE;
    }
    for (size_t at = 0; at < frames;) {
        size_t k = e->block - e->have;
        if (k > frames - at) {
            k = frames - at;
        }
        const size_t cnt = k * C;
        if (e->hashed == e->have && !(e->flags & FLACO_NO_MD5)) {
            md5_bytes(&e->md5, b, cnt * by);
            e->hashed += (uint32_t)k;
        }
        if (e->buf16) {
            int16_t *d = (int16_t *)e->pcm + (size_t)e->have * C;
            if (by == 1) {
                for (size_t i = 0; i < cnt; i++) {
                    d[i] = (int16_t)(b[i] ^ 0x80) - 0x80;
                }
            } else {
                for (size_t i = 0; i < cnt; i++) {
                    d[i] = (int16_t)((int32_t)(b[2 * i] | (uint32_t)(b[2 * i + 1] ^ 0x80) << 8) -
                                     0x8000);
                }
            }
        } else {
            int32_t *d = (int32_t *)e->pcm + (size_t)e->have * C;
            if (by == 3) { /* four bytes read where there are four: one load */
                const uint8_t *p = b;
                size_t i = 0;
                for (; i + 1 < cnt; i++, p += 3) {
                    const uint32_t v = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
                                       (uint32_t)p[3] << 24;
                    d[i] = (int32_t)(v << 8) >> 8;
                }
                for (; i < cnt; i++, p += 3) {
                    d[i] = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 |
                                     (uint32_t)p[2] << 24) >>
                           8;
                }
            } else {
                for (size_t i = 0; i < cnt; i++) {
                    d[i] = (int32_t)((uint32_t)b[4 * i] | (uint32_t)b[4 * i + 1] << 8 |
                                     (uint32_t)b[4 * i + 2] << 16 | (uint32_t)b[4 * i + 3] << 24);
                }
            }
        }
        b += cnt * by;
        e->have += (uint32_t)k;
        at += k;
        if (e->have == e->block && held_block(e)) {
            return e->err;
        }
    }
    return (long)frames;
}

int flaco_finish(Flaco *e)
{
    if (e->err) {
        return e->err;
    }
    if (e->finished) {
        return 0;
    }
    if (e->pcm && e->have && held_block(e)) {
        return e->err;
    }
    out_flush(e);
    if (!(e->flags & FLACO_NO_MD5)) {
        md5_finish(&e->md5, e->digest);
    }
    e->finished = 1;
    return e->err;
}

/* ---- blocks out of order: what an encoder on several threads is put together from ---- */

void flaco_at(Flaco *e, uint64_t index)
{
    /* (past the last frame number there is: an error, as in order) */
    e->frames = index > 0x7FFFFFFF ? 0x7FFFFFFF : (uint32_t)index;
    e->samples = index * e->block;
    e->ended = 0;
    e->have = 0;
    e->hashed = 0;
#if FLACO_NARROW
    /* The channel copy is known by the frame's number and where its samples are. In order no two
     * blocks share a number; out of order an earlier block's frames may have had this one's, with
     * other samples in the same place. */
    e->c16_frame = 0xFFFFFFFF;
#endif
}

int flaco_flush(Flaco *e)
{
    if (e->err) {
        return e->err;
    }
    if (e->pcm && e->have && held_block(e)) {
        return e->err;
    }
    out_flush(e);
    return e->err;
}

void flaco_hash_pcm(Flaco *e, const void *bytes, size_t frames)
{
    md5_bytes(&e->md5, bytes, frames * e->channels * ((e->bits + 7u) / 8));
}

void flaco_hash(Flaco *e, const int32_t *pcm, size_t frames)
{
    Src s = { 0, pcm, e->channels };
    for (size_t at = 0; at < frames;) {
        const size_t k = frames - at > 1u << 20 ? 1u << 20 : frames - at;
        s.p32 = pcm + at * e->channels;
        md5_pcm(e, &s, (uint32_t)k);
        at += k;
    }
}

void flaco_hash_s16(Flaco *e, const int16_t *pcm, size_t frames)
{
    Src s = { pcm, 0, e->channels };
    for (size_t at = 0; at < frames;) {
        const size_t k = frames - at > 1u << 20 ? 1u << 20 : frames - at;
        s.p16 = pcm + at * e->channels;
        md5_pcm(e, &s, (uint32_t)k);
        at += k;
    }
}

int flaco_account(Flaco *e, uint32_t block, const uint32_t *samples, const uint32_t *bytes,
                  unsigned frames)
{
    if (e->err) {
        return e->err;
    }
    if (e->finished || e->ended || !block || block > e->block) {
        return e->err = FLACO_ERR_STATE;
    }
    if (block < e->block) { /* as encode_block has it */
        e->ended = 1;
        if (!e->frames) {
            e->vbs = 0;
        }
    }
    for (unsigned i = 0; i < frames; i++) {
        books(e, samples[i], e->bytes, bytes[i]);
        e->bytes += bytes[i];
    }
    return 0;
}

const char *flaco_version(void)
{
    return FLACO_VERSION;
}
