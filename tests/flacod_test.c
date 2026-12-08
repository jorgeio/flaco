/* flaco decoder. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* The decoder's own interface on one file:
 *   flacod_test IN.flac [SEED]
 * 1. decoded from memory, with every check on (CRC-16 of each frame, MD5 of the audio): no error;
 * 2. the same through a read callback that hands over pieces of 1 byte to all that is asked,
 *    at random: the same samples, still no error;
 * 3. 40 seeks to random samples (and to 0, and to the last sample), through memory and through
 *    the callback: each must give exactly the samples from there on;
 * 4. 300 damaged copies (bytes changed, cut short, bytes dropped), decoded through the callback
 *    with checks on: must end without a crash (run under AddressSanitizer), and every change
 *    inside the audio must be noticed (a CRC, frame or MD5 error, or a short decode).
 * Prints one line; the exit status is 0 on success. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flacod.h"

static uint32_t rng = 1;
static uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8; }

typedef struct { const uint8_t *d; size_t n, at; int pieces; } Src;
static size_t src_read(void *u, uint8_t *b, size_t n)
{
    Src *s = u;
    size_t k = s->n - s->at;
    if (k > n) k = n;
    if (s->pieces && k > 1) {                        /* a short read now and then, sometimes very short */
        if (!(rnd() & 3)) k = 1 + rnd() % k;
        if (!(rnd() & 15)) k = 1 + rnd() % (k < 9 ? k : 9);
    }
    memcpy(b, s->d + s->at, k);
    s->at += k;
    return k;
}
static int src_seek(void *u, uint64_t o) { Src *s = u; if (o > s->n) return 1; s->at = (size_t)o; return 0; }

typedef struct { int32_t *pcm; uint64_t len, cap; long errors; uint64_t first; } Out;
static void put(Out *o, const Flacod *d, long n)
{
    unsigned ch = d->info.channels;
    if (o->len + (uint64_t)n > o->cap) { o->cap = (o->len + (uint64_t)n) * 2; o->pcm = realloc(o->pcm, o->cap * ch * sizeof *o->pcm); }
    for (long i = 0; i < n; i++)
        for (unsigned c = 0; c < ch; c++) o->pcm[(o->len + (uint64_t)i) * ch + c] = d->out[c][i];
    o->len += (uint64_t)n;
}

static Flacod dec;
static uint8_t *mem;
static size_t mem_n;

/* decode to the end (or `limit` samples); memory input or callback */
static int decode(const uint8_t *data, size_t n, int via_cb, unsigned flags, Out *o, int64_t seek_to, uint64_t limit)
{
    static Src s;
    s.d = data; s.n = n; s.at = 0; s.pieces = 1;
    FlacodIo io = { src_read, src_seek, n, &s };
    int r = via_cb ? flacod_open(&dec, &io, flags, 0) : flacod_open_mem(&dec, data, n, flags, 0, 0);
    if (r) return r;
    size_t need = flacod_mem(&dec.info);
    if (need > mem_n) { free(mem); mem = malloc(need); mem_n = need; }
    if ((r = flacod_start(&dec, mem, need))) return r;
    if (seek_to >= 0 && (r = flacod_seek(&dec, (uint64_t)seek_to))) return r;
    memset(o, 0, sizeof *o);
    bool first = true;
    for (long m; (m = flacod_frame(&dec)) != 0; ) {
        if (m < 0) { o->errors++; if (m == FLACOD_ERR_MD5 || o->errors > 100000) break; continue; }
        if (first) { o->first = dec.sample; first = false; }
        put(o, &dec, m);
        if (limit && o->len >= limit) break;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fputs("usage: flacod_test IN.flac [SEED]\n", stderr); return 2; }
    if (argc > 2) rng = (uint32_t)strtoul(argv[2], 0, 10);
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    size_t n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(n), *bad = malloc(n);
    if (fread(d, 1, n, f) != n) return 2;
    fclose(f);
    const unsigned all = FLACOD_CRC | FLACOD_MD5;
    Out a, b;
    int r = decode(d, n, 0, all, &a, -1, 0);
    if (r) { printf("FAIL: open %d\n", r); return 1; }
    unsigned ch = dec.info.channels;
    uint64_t total = dec.info.total, first_frame = dec.info.first_frame;
    if (a.errors || (total && a.len != total)) { printf("FAIL: %ld errors, %llu of %llu samples\n", a.errors, (unsigned long long)a.len, (unsigned long long)total); return 1; }
    if ((r = decode(d, n, 1, all, &b, -1, 0)) || b.errors || b.len != a.len || memcmp(a.pcm, b.pcm, a.len * ch * 4)) {
        printf("FAIL: callback input differs (%d, %ld errors)\n", r, b.errors); return 1;
    }
    free(b.pcm);
    /* seeks */
    int seeks = 0;
    for (int i = 0; i < 42 && a.len; i++) {
        uint64_t to = i == 0 ? 0 : i == 1 ? a.len - 1 : rnd() % a.len;
        uint64_t want = a.len - to < 5000 ? a.len - to : 5000;
        if ((r = decode(d, n, i & 1, all, &b, (int64_t)to, want))) { printf("FAIL: seek to %llu: %d\n", (unsigned long long)to, r); return 1; }
        if (b.errors || b.first != to || b.len < want || memcmp(b.pcm, a.pcm + to * ch, want * ch * 4)) {
            printf("FAIL: seek to %llu (%s): landed at %llu, %llu samples, %ld errors\n", (unsigned long long)to, i & 1 ? "callback" : "memory",
                   (unsigned long long)b.first, (unsigned long long)b.len, b.errors);
            return 1;
        }
        free(b.pcm);
        seeks++;
    }
    /* damage */
    int damaged = 0, unnoticed = 0;
    for (int i = 0; i < 300; i++) {
        memcpy(bad, d, n);
        size_t m = n;
        int kind = (int)(rnd() % 4);
        size_t span = n - first_frame;
        if (kind < 2) for (int k = 0; k < 1 + (int)(rnd() % 4); k++) bad[first_frame + rnd() % span] ^= (uint8_t)(1 + rnd() % 255);
        else if (kind == 2) m = first_frame + rnd() % span;                          /* cut short */
        else { size_t at = first_frame + rnd() % span, k = 1 + rnd() % 64; if (at + k > n) k = n - at; memmove(bad + at, bad + at + k, n - at - k); m = n - k; }
        if (decode(bad, m, 1, all, &b, -1, 0)) { damaged++; continue; }
        bool same = b.len == a.len && !memcmp(b.pcm, a.pcm, a.len * ch * 4);
        if (!same && !b.errors && b.len == a.len) unnoticed++;                     /* wrong samples, no error */
        free(b.pcm);
        damaged++;
    }
    if (unnoticed) { printf("FAIL: %d of %d damaged copies gave other samples with no error\n", unnoticed, damaged); return 1; }
    printf("ok: %u Hz %u ch %u bit, %llu samples, %d seeks, %d damaged copies\n", dec.info.rate, ch, dec.info.bits,
           (unsigned long long)a.len, seeks, damaged);
    return 0;
}
