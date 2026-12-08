/* flaco decoder. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* The decoder as a small player on a microcontroller would use it: everything static, no malloc,
 * stereo only, 16-bit output, input read 512 bytes at a time. Built with
 *   -DFLACOD_MAX_CHANNELS=2 -DFLACOD_READ_BUF=512 -DFLACOD_CHECKS=0 -DFLACOD_SEEK=0
 * (and -Os), src/flacod.c compiled into the program. A file stands in for the SD card and
 * stdout for the DAC: decode_small IN.flac > out.raw (16-bit stereo, little-endian). */
#include <stdio.h>
#include "flacod.h"

/* Streams with up to 4608 samples a block (every stream in the FLAC subset up to 48 kHz) */
enum { MAX_BLOCK = 4608 };
static int32_t samples[2 * MAX_BLOCK];
static int16_t pcm[2 * MAX_BLOCK];
static Flacod dec;

static size_t card_read(void *user, uint8_t *buf, size_t n) { return fread(buf, 1, n, (FILE *)user); }
static void dac_write(const int16_t *lr, long frames) { fwrite(lr, 4, (size_t)frames, stdout); }

int main(int argc, char **argv)
{
    FILE *card = argc > 1 ? fopen(argv[1], "rb") : NULL;
    if (!card) { fputs("usage: decode_small IN.flac > out.raw\n", stderr); return 2; }
    FlacodIo io = { card_read, NULL, 0, card };
    if (flacod_open(&dec, &io, 0, NULL)) return 1;
    if (flacod_mem(&dec.info) > sizeof samples || flacod_start(&dec, samples, sizeof samples)) {
        fputs("stream too big for this player (channels or block size)\n", stderr);
        return 1;
    }
    const int shift = dec.info.bits > 16 ? dec.info.bits - 16 : 0, up = dec.info.bits < 16 ? 16 - dec.info.bits : 0;
    const int stereo = dec.info.channels == 2;
    for (long n; (n = flacod_frame(&dec)) != 0; ) {
        if (n < 0) continue;                                 /* a damaged frame: skip it */
        const int32_t *l = dec.out[0], *r = dec.out[stereo];
        for (long i = 0; i < n; i++) {
            pcm[2 * i] = (int16_t)((l[i] >> shift) * (1 << up));
            pcm[2 * i + 1] = (int16_t)((r[i] >> shift) * (1 << up));
        }
        dac_write(pcm, n);
    }
    fclose(card);
    return 0;
}
