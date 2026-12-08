/* flaco decoder. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* libFuzzer target: any bytes as a stream, from memory and through a read callback in pieces,
 * with the checks on, plus a seek. Must return on every input without a fault.
 *   clang -g -O1 -fsanitize=fuzzer,address,undefined -Isrc fuzz/flacod_fuzz.c src/flacod.c
 *   ./a.out -max_len=65536 CORPUS_DIR */
#include <stdlib.h>
#include <string.h>
#include "flacod.h"

typedef struct { const uint8_t *d; size_t n, at; } Src;
static size_t src_read(void *u, uint8_t *b, size_t n)
{
    Src *s = u;
    size_t k = s->n - s->at;
    if (k > n) k = n;
    if (k > 1 && (s->at & 7) == 3) k = (k + 1) / 2;          /* short reads now and then */
    memcpy(b, s->d + s->at, k);
    s->at += k;
    return k;
}
static int src_seek(void *u, uint64_t o) { Src *s = u; if (o > s->n) return 1; s->at = (size_t)o; return 0; }

static Flacod dec;
static void run(const uint8_t *data, size_t size, int cb, int seek)
{
    Src s = { data, size, 0 };
    FlacodIo io = { src_read, src_seek, size, &s };
    int r = cb ? flacod_open(&dec, &io, FLACOD_CRC | FLACOD_MD5, 0) : flacod_open_mem(&dec, data, size, FLACOD_CRC | FLACOD_MD5, 0, 0);
    if (r) return;
    size_t need = flacod_mem(&dec.info);
    if (need > (64u << 20)) return;                          /* (huge declared blocks: not worth the fuzzer's time) */
    void *mem = malloc(need);
    if (!mem) return;
    if (!flacod_start(&dec, mem, need)) {
        if (seek) flacod_seek(&dec, size * 7);
        for (int i = 0; i < 100000 && flacod_frame(&dec) != 0; i++) {}
    }
    free(mem);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    run(data, size, 0, 0);
    run(data, size, 1, 0);
    run(data, size, size & 1, 1);
    return 0;
}
