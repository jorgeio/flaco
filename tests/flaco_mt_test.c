/* flaco. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* flaco on several threads writes what flaco writes on one: the bytes, the STREAMINFO block and
 * the frames reported, for every signal, level, block size, number of threads and way of
 * handing the samples over. `make test` runs it built with the address checker, and a shorter
 * round of it (any argument) built with the thread checker. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flaco_mt.h"

typedef struct { uint8_t *d; size_t n, cap, fail_at; uint32_t frames; uint64_t fsum; } Out;
static int put(void *u, const uint8_t *p, size_t n)
{
    Out *o = u;
    if (o->fail_at && o->n + n > o->fail_at) return 1;
    if (o->n + n > o->cap) { o->cap = (o->n + n) * 2 + 4096; o->d = realloc(o->d, o->cap); }
    memcpy(o->d + o->n, p, n); o->n += n;
    return 0;
}
/* every frame's place and size, in order, folded into one number */
static void on_frame(void *u, uint64_t sample, uint64_t offset, uint32_t n, uint32_t bytes)
{
    Out *o = u;
    o->frames++;
    o->fsum = (o->fsum ^ sample) * 1099511628211u; o->fsum = (o->fsum ^ offset) * 1099511628211u;
    o->fsum = (o->fsum ^ n) * 1099511628211u; o->fsum = (o->fsum ^ bytes) * 1099511628211u;
}

static int fails, checks;
#define CHECK(x) do { checks++; if (!(x)) { fails++; printf("FAIL line %d: %s  [%s]\n", __LINE__, #x, what); } } while (0)
static char what[128];

static uint32_t rs = 1;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

/* on one thread, the encoder as it is */
static int one(const int32_t *pcm, size_t frames, FlacoConfig c, Out *o, uint8_t info[34])
{
    static Flaco e;
    const size_t need = flaco_mem(&c);
    void *mem = malloc(need);
    int r = flaco_init(&e, &c, mem, need, put, o);
    if (!r) {
        e.on_frame = on_frame;
        const long k = flaco_encode(&e, pcm, frames);
        r = k < 0 ? (int)k : flaco_finish(&e);
        flaco_streaminfo(&e, info);
    }
    free(mem);
    return r;
}

/* on `threads`, the samples handed over in pieces of many sizes, as int32_t (form 0), int16_t (1) or bytes (2) */
static int many(const int32_t *pcm, size_t frames, FlacoConfig c, unsigned threads, int form, Out *o, uint8_t info[34])
{
    const size_t need = flaco_mt_mem(&c, threads), C = c.channels, by = (c.bits + 7) / 8;
    void *mem = malloc(need + 1);
    FlacoMt *m;
    int r = flaco_mt_init(&m, &c, threads, (char *)mem + 1, need, put, o);   /* (memory on no boundary at all) */
    if (r) { free(mem); return r; }
    flaco_mt_on_frame(m, on_frame);
    int16_t *s16 = malloc(frames * C * 2 + 2);
    uint8_t *raw = malloc(frames * C * by + 1);
    for (size_t i = 0; i < frames * C; i++) {
        s16[i] = (int16_t)pcm[i];
        for (size_t j = 0; j < by; j++) raw[i * by + j] = (uint8_t)((uint32_t)pcm[i] >> (8 * j));
    }
    static const size_t piece[8] = { 1, 4096, 777, 10000, 3, 4095, 4097, 20000 };
    long k = 0;
    for (size_t at = 0, p = threads + (size_t)form; at < frames && k >= 0; p++) {
        size_t n = piece[p % 8]; if (n > frames - at) n = frames - at;
        k = form == 0 ? flaco_mt_encode(m, pcm + at * C, n) : form == 1 ? flaco_mt_encode_s16(m, s16 + at * C, n) : flaco_mt_encode_pcm(m, raw + at * C * by, n);
        at += n;
    }
    r = flaco_mt_finish(m);
    if (k < 0 && !r) r = -100;                                       /* (an error fed must be the error at the end) */
    flaco_mt_streaminfo(m, info);
    free(s16); free(raw); free(mem);
    return r;
}

static void both(const int32_t *pcm, size_t frames, FlacoConfig c, const char *name)
{
    Out a = {0};
    uint8_t ia[34];
    snprintf(what, sizeof what, "%s level %d block %u, one thread", name, c.level, c.block);
    CHECK(one(pcm, frames, c, &a, ia) == 0);
    static const unsigned threads[4] = { 1, 2, 3, 7 };
    for (int t = 0; t < 4; t++) for (int form = 0; form < 3; form++) {
        if (form == 1 && c.bits > 16) continue;
        Out b = {0};
        uint8_t ib[34];
        snprintf(what, sizeof what, "%s level %d block %u, %u threads, form %d", name, c.level, c.block, threads[t], form);
        CHECK(many(pcm, frames, c, threads[t], form, &b, ib) == 0);
        CHECK(a.n == b.n && (!a.n || !memcmp(a.d, b.d, a.n)));
        CHECK(!memcmp(ia, ib, 34));
        CHECK(a.frames == b.frames && a.fsum == b.fsum);
        free(b.d);
    }
    free(a.d);
}

/* voices of slow circles (steady tones, which take long predictors) and noise: `loud` bits of
 * it. With `lean`, the second channel is the first and a little of another voice: right and
 * side coded together, each through another path of the encoder at 24 bits */
static int32_t *make_signal(size_t frames, unsigned ch, int loud, int lean)
{
    int32_t *pcm = malloc(frames * ch * sizeof *pcm);
    int32_t s[8][6], c[8][6];
    static const int16_t k[2][6] = { { 190, 260, 385, 520, 775, 2060 }, { 205, 290, 410, 580, 830, 1640 } };
    for (unsigned v = 0; v < ch; v++) for (int j = 0; j < 6; j++) { s[v][j] = 0; c[v][j] = (int32_t)(300000 + rnd() % 700000); }
    const int down = 23 - loud;
    for (size_t i = 0; i < frames; i++) {
        int32_t a[8];
        for (unsigned v = 0; v < ch; v++) {
            a[v] = 0;
            for (int j = 0; j < 6; j++) {
                const int kk = k[v & 1][j] + (int)(v / 2) * 37;
                s[v][j] += (int32_t)((int64_t)kk * c[v][j] >> 15);
                c[v][j] -= (int32_t)((int64_t)kk * s[v][j] >> 15);
                a[v] += s[v][j];
            }
            a[v] = (int32_t)((int64_t)a[v] * 9 >> 4);
        }
        const int burst = (i / 3000) % 5 == 4;                       /* now and then a stretch that predicts badly */
        for (unsigned v = 0; v < ch; v++) {
            int32_t x = down >= 0 ? a[v] >> down : a[v] * (1 << -down);
            if (lean && v == 0 && ch == 2) x = (a[1] >> down) + ((a[0] / 16) >> down);
            x += (int32_t)(rnd() >> (burst ? 22 : 29)) - (burst ? 512 : 4);
            pcm[i * ch + v] = x;
        }
    }
    return pcm;
}

int main(int argc, char **argv)
{
    const int quick = argc > 1;
    (void)argv;
    static const struct { const char *name; unsigned ch, bits; int loud, lean; uint32_t rate; size_t frames; } sig[] = {
        { "16-bit stereo", 2, 16, 14, 0, 44100, 70001 },
        { "24-bit stereo, right and side", 2, 24, 19, 1, 44100, 66000 },
        { "24-bit stereo, quiet", 2, 24, 17, 1, 96000, 50000 },
        { "24-bit stereo, loud", 2, 24, 22, 0, 48000, 41000 },
        { "8-bit mono", 1, 8, 6, 0, 8000, 30000 },
        { "20-bit, three channels", 3, 20, 18, 0, 48000, 33000 },
        { "32-bit stereo", 2, 32, 22, 0, 192000, 20480 },
        { "12-bit, eight channels", 8, 12, 10, 0, 32000, 9000 },
    };
    static const int levels[] = { 0, 2, 5, 8, 9, 10 };
    for (unsigned i = 0; i < (quick ? 2 : sizeof sig / sizeof *sig); i++) {
        int32_t *pcm = make_signal(sig[i].frames, sig[i].ch, sig[i].loud, sig[i].lean);
        if (sig[i].bits < 24) for (size_t j = 0; j < sig[i].frames * sig[i].ch; j++) {   /* (inside its bits for certain) */
            const int32_t lim = (int32_t)1 << (sig[i].bits - 1);
            if (pcm[j] >= lim) pcm[j] = lim - 1; else if (pcm[j] < -lim) pcm[j] = -lim;
        }
        for (unsigned l = 0; l < sizeof levels / sizeof *levels; l++) {
            FlacoConfig c = { sig[i].ch, sig[i].bits, sig[i].rate, 0, levels[l], 0, 0 };
            if ((i > 3 || quick) && l % 2) continue;                 /* (the odd formats: every other level) */
            both(pcm, sig[i].frames, c, sig[i].name);
            if (i < 2) {                                             /* many small blocks; one block and a bit; without the residual buffer */
                c.block = 1024; c.total = sig[i].frames; both(pcm, sig[i].frames, c, sig[i].name);
                c.block = 0; c.total = 0; both(pcm, 4096 + 5, c, sig[i].name);
                c.flags = FLACO_NO_RESIDUAL; both(pcm, 9000, c, sig[i].name);
                c.flags = FLACO_NO_MD5; both(pcm, 9000, c, sig[i].name);
            }
        }
        /* a stream of one short block, of one whole block, of none */
        FlacoConfig c = { sig[i].ch, sig[i].bits, sig[i].rate, 0, 9, 0, 0 };
        both(pcm, 100, c, sig[i].name);
        both(pcm, flaco_block_size(&c), c, sig[i].name);
        both(pcm, 0, c, sig[i].name);
        free(pcm);
    }
    /* errors */
    {
        FlacoConfig c = { 2, 16, 44100, 0, 5, 0, 0 }, bad = c;
        int32_t *pcm = make_signal(40000, 2, 14, 0);
        int16_t s16[64] = { 0 };
        FlacoMt *m;
        Out o = {0};
        uint8_t info[34];
        snprintf(what, sizeof what, "errors");
        CHECK(flaco_mt_mem(&c, 0) == 0 && flaco_mt_mem(&c, FLACO_MT_MAX_THREADS + 1) == 0 && flaco_mt_mem(&c, FLACO_MT_MAX_THREADS) != 0);
        bad.channels = 9; CHECK(flaco_mt_mem(&bad, 2) == 0);
        const size_t need = flaco_mt_mem(&c, 3);
        void *mem = malloc(need);
        CHECK(flaco_mt_init(&m, &bad, 3, mem, need, put, &o) == FLACO_ERR_ARG && !m);
        CHECK(flaco_mt_init(&m, &c, 3, mem, need - 1, put, &o) == FLACO_ERR_MEM);
        CHECK(flaco_mt_init(&m, &c, 3, mem, need, 0, &o) == FLACO_ERR_ARG);
        /* one way in per stream; nothing after the end */
        CHECK(flaco_mt_init(&m, &c, 3, mem, need, put, &o) == 0);
        CHECK(flaco_mt_encode(m, pcm, 5000) == 5000);
        CHECK(flaco_mt_encode_s16(m, s16, 32) == FLACO_ERR_STATE);
        CHECK(flaco_mt_encode(m, pcm, 10) == FLACO_ERR_STATE);
        CHECK(flaco_mt_finish(m) == FLACO_ERR_STATE && flaco_mt_finish(m) == FLACO_ERR_STATE);
        CHECK(flaco_mt_init(&m, &c, 3, mem, need, put, &o) == 0);
        CHECK(flaco_mt_encode(m, pcm, 5000) == 5000 && flaco_mt_finish(m) == 0 && flaco_mt_finish(m) == 0);
        CHECK(flaco_mt_encode(m, pcm, 10) == FLACO_ERR_STATE);
        /* the write function failing at every place it can: the error comes back, the threads end */
        free(o.d);
        for (size_t at = 1; at < 60000; at += 1 + at / (quick ? 1 : 3)) {
            Out f = {0};
            f.fail_at = at;
            snprintf(what, sizeof what, "write failing at byte %u", (unsigned)at);
            CHECK(many(pcm, 40000, c, 4, 0, &f, info) == FLACO_ERR_IO && f.n <= at);
            free(f.d);
        }
        /* 16-bit samples handed over to a wider stream */
        c.bits = 24;
        const size_t need24 = flaco_mt_mem(&c, 2);
        void *mem24 = malloc(need24);
        Out g = {0};
        snprintf(what, sizeof what, "errors, 24 bits");
        CHECK(flaco_mt_init(&m, &c, 2, mem24, need24, put, &g) == 0);
        CHECK(flaco_mt_encode_s16(m, s16, 32) == FLACO_ERR_STATE && flaco_mt_finish(m) == FLACO_ERR_STATE);
        CHECK(flaco_mt_cpus() >= 1);
        free(g.d); free(mem); free(mem24); free(pcm);
    }
    printf("%d checks\n", checks);
    puts(fails ? "FAILED" : "all passed");
    return fails != 0;
}
