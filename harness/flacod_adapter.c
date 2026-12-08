/* flaco decoder. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* decoder-harness adapter for the flaco decoder (src/flacod.c): the whole file from memory,
 * interleaved for the harness's sink. Checks off, as the decoder's default (FLACOD_CHECKS_HARNESS
 * set to 3 turns on CRC-16 and MD5, to time them). */
#include <stdlib.h>
#include "dh.h"
#include "flacod.h"

#ifndef FLACOD_CHECKS_HARNESS
#define FLACOD_CHECKS_HARNESS 0
#endif

const char dh_name[] = "flac";

static Flacod dec;

long dh_decode(const uint8_t *d, size_t n, const DhSink *sink)
{
    if (flacod_open_mem(&dec, d, n, FLACOD_CHECKS_HARNESS, 0, 0)) return -1;
    size_t need = flacod_mem(&dec.info);
    unsigned ch = dec.info.channels;
    int32_t *mem = malloc(need + (size_t)dec.info.max_block * ch * sizeof(int32_t));
    if (!mem) return -1;
    int32_t *il = mem + need / sizeof(int32_t);
    if (flacod_start(&dec, mem, need)) { free(mem); return -1; }
    long total = 0;
    for (long m; (m = flacod_frame(&dec)) != 0; ) {
        if (m < 0) {
            if (m == FLACOD_ERR_FRAME || m == FLACOD_ERR_CRC) continue;   /* a damaged frame: on at the next */
            break;
        }
        if (ch == 2) {
            const int32_t *a = dec.out[0], *b = dec.out[1];
            for (long k = 0; k < m; k++) { il[2 * k] = a[k]; il[2 * k + 1] = b[k]; }
        } else {
            for (unsigned c = 0; c < ch; c++) {
                const int32_t *a = dec.out[c];
                for (long k = 0; k < m; k++) il[(size_t)k * ch + c] = a[k];
            }
        }
        sink->pcm(sink->user, il, (size_t)m, (int)ch, dec.frame_bits, (int)dec.info.rate);
        total += m;
    }
    free(mem);
    return total;
}
