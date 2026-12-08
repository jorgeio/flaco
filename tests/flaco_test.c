/* The encoder's own interface: every way of feeding it, every memory mode and every build option
 * must write the same bytes (the last by the digest printed at the end: make test compares builds); the frame-size bound, the per-frame callback, STREAMINFO before and after, the errors.
 * (What the bytes decode to is the harness's business: make check.) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flaco.h"

typedef struct { uint8_t *d; size_t n, cap; } Out;
static int put(void *u, const uint8_t *p, size_t n)
{
    Out *o = u;
    if (o->n + n > o->cap) { o->cap = (o->n + n) * 2; o->d = realloc(o->d, o->cap); }
    memcpy(o->d + o->n, p, n); o->n += n;
    return 0;
}
static int fails;
static uint32_t digest = 2166136261u;      /* of every stream written first for a signal: builds with different options must agree on it */
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static uint32_t rs = 1;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

static struct { uint64_t sample, offset; uint32_t n, bytes, calls, maxb; } seen;
static void on_frame(void *u, uint64_t sample, uint64_t offset, uint32_t n, uint32_t bytes)
{
    (void)u;
    if (seen.calls) { if (sample != seen.sample + seen.n || offset != seen.offset + seen.bytes) { printf("FAIL: frame callback out of step\n"); fails++; } }
    else if (sample || offset) { printf("FAIL: first frame not at 0\n"); fails++; }
    seen.sample = sample; seen.offset = offset; seen.n = n; seen.bytes = bytes; seen.calls++;
    if (bytes > seen.maxb) seen.maxb = bytes;
}

/* how: 0 flaco_encode all at once, 1 in ragged pieces, 2 flaco_encode_s16 in ragged pieces,
 * 3 flaco_block, 4 flaco_block_s16, 5 flaco_encode_pcm in ragged pieces, 6 that and flaco_encode
 * by turns */
static int run(const int32_t *pcm, size_t frames, FlacoConfig c, int how, Out *o, uint8_t info[34])
{
    static Flaco e;
    size_t need = flaco_mem(&c);
    void *mem = malloc(need);
    int16_t *s16 = malloc((frames + 1) * c.channels * sizeof *s16);
    long r = 0;
    const unsigned by = (c.bits + 7u) / 8;
    uint8_t *raw = malloc((frames + 1) * c.channels * by);
    for (size_t i = 0; i < frames * c.channels; i++) {
        s16[i] = (int16_t)pcm[i];
        for (unsigned j = 0; j < by; j++) raw[i * by + j] = (uint8_t)((uint32_t)pcm[i] >> (8 * j));
    }
    o->n = 0; memset(&seen, 0, sizeof seen);
    if (!need || flaco_init(&e, &c, mem, need, put, o)) { free(mem); free(s16); free(raw); return -100; }
    e.on_frame = on_frame;
    uint32_t block = e.block;
    if (how == 0) r = flaco_encode(&e, pcm, frames);
    for (size_t at = 0; how && at < frames && r >= 0; ) {
        size_t k = how == 3 || how == 4 ? block : 1 + rnd() % 3000;
        if (k > frames - at) k = frames - at;
        if (how == 1) r = flaco_encode(&e, pcm + at * c.channels, k);
        if (how == 2) r = flaco_encode_s16(&e, s16 + at * c.channels, k);
        if (how == 3) r = flaco_block(&e, pcm + at * c.channels, (uint32_t)k);
        if (how == 4) r = flaco_block_s16(&e, s16 + at * c.channels, (uint32_t)k);
        if (how == 5 || (how == 6 && (rnd() & 1))) r = flaco_encode_pcm(&e, raw + at * c.channels * by, k);
        else if (how == 6) r = flaco_encode(&e, pcm + at * c.channels, k);
        at += k;
    }
    if (r >= 0) r = flaco_finish(&e);
    flaco_streaminfo(&e, info);
    CHECK(r < 0 || seen.maxb <= flaco_max_frame(&c));
    CHECK(r < 0 || e.samples == frames);
    free(mem); free(s16); free(raw);
    return (int)(r < 0 ? r : 0);
}

int main(void)
{
    /* md5 of the audio against known digests (RFC 1321's test suite), through an 8-bit mono stream */
    {
        static const char *msg[2] = { "abc", "12345678901234567890123456789012345678901234567890123456789012345678901234567890" };
        static const uint8_t want[2][16] = {
            { 0x90, 0x01, 0x50, 0x98, 0x3c, 0xd2, 0x4f, 0xb0, 0xd6, 0x96, 0x3f, 0x7d, 0x28, 0xe1, 0x7f, 0x72 },
            { 0x57, 0xed, 0xf4, 0xa2, 0x2b, 0xe3, 0xc9, 0x55, 0xac, 0x49, 0xda, 0x2e, 0x21, 0x07, 0xb6, 0x7a } };
        for (int t = 0; t < 2; t++) {
            int32_t pcm[80]; size_t n = strlen(msg[t]); Out o = {0}; uint8_t info[34];
            for (size_t i = 0; i < n; i++) pcm[i] = (int8_t)msg[t][i];
            FlacoConfig c = { 1, 8, 8000, 0, 0, 0, 0 };
            CHECK(run(pcm, n, c, 0, &o, info) == 0);
            CHECK(!memcmp(info + 18, want[t], 16));
            free(o.d);
        }
    }
    for (int t = 0; t < 60; t++) {
        unsigned ch = 1 + rnd() % (t % 3 ? 2 : 8), bits = t % 4 == 3 ? 24 : t % 4 == 2 ? 8 + rnd() % 9 : 16;
        size_t frames = 1 + rnd() % 30000;
        int level = (int)(rnd() % 11);
        int32_t *pcm = malloc(frames * ch * sizeof *pcm);
        int32_t hi = (int32_t)((1u << (bits - 1)) - 1), v[8] = {0};
        int amp = 1 + (int)(rnd() % bits), kind = (int)(rnd() % 4);
        for (size_t i = 0; i < frames; i++) for (unsigned c = 0; c < ch; c++) {
            int32_t step = (int32_t)(rnd() >> (32 - amp)) - (1 << (amp - 1));
            int64_t x = kind == 0 ? step : kind == 1 ? (int64_t)v[c] + step / 8 : kind == 2 ? (int64_t)v[0] + (c ? step / 64 : step / 4) : 0;
            if (x > hi) x = hi;
            if (x < -hi - 1) x = -hi - 1;
            pcm[i * ch + c] = v[c] = (int32_t)x;
        }
        FlacoConfig c = { ch, bits, t % 5 ? 44100 : 96000, t % 2 ? frames : 0, level, t % 7 == 0 ? 16 + rnd() % 5000 : 0, 0 };
        Out a = {0}, b = {0};
        uint8_t ia[34], ib[34];
        CHECK(run(pcm, frames, c, 0, &a, ia) == 0);
        for (size_t i = 0; i < a.n; i++) digest = (digest ^ a.d[i]) * 16777619u;
        CHECK((unsigned)((ia[10] << 12) | (ia[11] << 4) | (ia[12] >> 4)) == c.rate && ((ia[12] >> 1) & 7) + 1u == ch);
        CHECK((((uint64_t)(ia[13] & 15) << 32) | ((uint64_t)ia[14] << 24) | (ia[15] << 16) | (ia[16] << 8) | ia[17]) == frames);
        for (int how = 1; how <= 6; how++) {
            if ((how == 2 || how == 4) && bits > 16) continue;
            FlacoConfig d = c;
            if (how == 3 || how == 4) d.flags |= FLACO_NO_BUFFER;
            if (how & 1) d.flags |= FLACO_NO_RESIDUAL;
            CHECK(run(pcm, frames, d, how, &b, ib) == 0);
            CHECK(a.n == b.n && !memcmp(a.d, b.d, a.n) && !memcmp(ia, ib, 34));
        }
        FlacoConfig d = c; d.flags = FLACO_NO_MD5;
        CHECK(run(pcm, frames, d, 1, &b, ib) == 0);
        CHECK(a.n == b.n && !memcmp(a.d, b.d, a.n) && !memcmp(ia, ib, 18));
        for (int i = 18; i < 34; i++) CHECK(ib[i] == 0);
        free(a.d); free(b.d); free(pcm);
    }
    /* Tonal 24-bit stereo at several loudnesses, the top levels. Steady tones take long
     * predictors with large coefficients, and whether a channel then goes through 16-bit
     * samples, their halves or 64-bit sums depends on how loud it is: here the right channel is
     * the cleaner one and the difference of the two is small, so right and side are coded
     * together, each by another path. The channel copies those paths keep must never be taken
     * for one another: with a residual buffer and without one (which keeps no copies) the bytes
     * must be the same. (Quiet 24-bit music came out wrong at levels 8 to 10 once: a right
     * channel's halves passed for a 16-bit side channel.) */
    for (int t = 0; t < 18; t++) {
        const size_t frames = 14000;
        const int down = 4 + t / 6, mix = 1 + t / 3 % 2, level = 8 + t % 3;
        int32_t *pcm = malloc(frames * 2 * sizeof *pcm);
        int32_t s[2][6], c[2][6], es = 0, ec = 1 << 20;
        static const int16_t k[2][6] = { { 190, 260, 385, 520, 775, 2060 }, { 205, 290, 410, 580, 830, 1640 } };
        for (int v = 0; v < 2; v++) for (int j = 0; j < 6; j++) { s[v][j] = 0; c[v][j] = (int32_t)(300000 + rnd() % 700000); }
        for (size_t i = 0; i < frames; i++) {
            int32_t a[2] = { 0, 0 };
            es += (int32_t)((int64_t)2 * ec >> 15); ec -= (int32_t)((int64_t)2 * es >> 15);   /* a slow swell */
            const int64_t env = 18000 + ((int64_t)14700 * es >> 20);
            for (int v = 0; v < 2; v++) {                            /* two voices of six slow circles each */
                for (int j = 0; j < 6; j++) {
                    s[v][j] += (int32_t)((int64_t)k[v][j] * c[v][j] >> 15);
                    c[v][j] -= (int32_t)((int64_t)k[v][j] * s[v][j] >> 15);
                    a[v] += s[v][j];
                }
                a[v] = (int32_t)(a[v] * env >> 15);
            }
            const int32_t r = (a[0] >> down) + (int32_t)(rnd() >> 29) - 4;
            pcm[2 * i + 1] = r;
            pcm[2 * i] = r + ((a[1] * mix / 16) >> down) + (int32_t)(rnd() >> 29) - 4;
        }
        FlacoConfig cf = { 2, 24, 44100, 0, level, 0, 0 }, d = cf;
        Out a = {0}, b = {0};
        uint8_t ia[34], ib[34];
        CHECK(run(pcm, frames, cf, 0, &a, ia) == 0);
        for (size_t i = 0; i < a.n; i++) digest = (digest ^ a.d[i]) * 16777619u;
        d.flags |= FLACO_NO_RESIDUAL;
        CHECK(run(pcm, frames, d, 1, &b, ib) == 0);
        CHECK(a.n == b.n && !memcmp(a.d, b.d, a.n) && !memcmp(ia, ib, 34));
        free(a.d); free(b.d); free(pcm);
    }
    /* errors */
    {
        static Flaco e; Out o = {0}; uint64_t mem[4096]; int32_t pcm[64] = {0};
        FlacoConfig c = { 2, 16, 44100, 0, 0, 16, FLACO_NO_BUFFER };
        FlacoConfig bad = c;
        bad.channels = 9; CHECK(flaco_mem(&bad) == 0);
        bad = c; bad.bits = 3; CHECK(flaco_mem(&bad) == 0);
        bad = c; bad.rate = 0; CHECK(flaco_mem(&bad) == 0);
        bad = c; bad.level = 11; CHECK(flaco_mem(&bad) == 0);
        bad = c; bad.block = 15; CHECK(flaco_mem(&bad) == 0);
        CHECK(flaco_init(&e, &c, mem, 8, put, &o) == FLACO_ERR_MEM);
        CHECK(flaco_init(&e, &c, mem, sizeof mem, put, &o) == 0);
        CHECK(flaco_encode(&e, pcm, 16) == FLACO_ERR_STATE);            /* no buffer was asked for */
        CHECK(flaco_init(&e, &c, mem, sizeof mem, put, &o) == 0);
        CHECK(flaco_block(&e, pcm, 16) == 0);
        CHECK(flaco_block(&e, pcm, 7) == 0);                              /* a short block: the last */
        CHECK(flaco_block(&e, pcm, 16) == FLACO_ERR_STATE);
        CHECK(flaco_init(&e, &c, mem, sizeof mem, put, &o) == 0);
        pcm[5] = 40000;                                                     /* does not fit 16 bits */
        CHECK(flaco_block(&e, pcm, 16) == FLACO_ERR_RANGE);
        free(o.d);
    }
    if (fails) printf("flaco_test: %d FAILED\n", fails);
    else printf("flaco_test: all passed, bytes written %08x\n", (unsigned)digest);
    return fails != 0;
}
