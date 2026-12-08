/* flaco decoder. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* The smallest whole use of the decoder: read a FLAC file through callbacks, decode every
 * frame with the CRC and MD5 checks on, and print what came out.
 *   decode_simple IN.flac */
#include <stdio.h>
#include <stdlib.h>
#include "flacod.h"

static size_t on_read(void *user, uint8_t *buf, size_t n) { return fread(buf, 1, n, (FILE *)user); }
static int on_seek(void *user, uint64_t offset) { return fseek((FILE *)user, (long)offset, SEEK_SET) != 0; }

int main(int argc, char **argv)
{
    if (argc != 2) { fputs("usage: decode_simple IN.flac\n", stderr); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    static Flacod d;                                          /* about 4.6 KB: static, not on the stack */
    FlacodIo io = { on_read, on_seek, 0, f };
    if (flacod_open(&d, &io, FLACOD_CRC | FLACOD_MD5, NULL)) { fputs("not a FLAC file\n", stderr); return 1; }
    size_t need = flacod_mem(&d.info);                       /* known from STREAMINFO, before any audio */
    void *mem = malloc(need);
    if (!mem || flacod_start(&d, mem, need)) { fputs("cannot start\n", stderr); return 1; }
    printf("%u Hz, %u channels, %u bits\n", d.info.rate, d.info.channels, d.info.bits);
    uint64_t samples = 0;
    int32_t peak = 0;
    long n;
    while ((n = flacod_frame(&d)) != 0) {
        if (n < 0) { printf("error %ld near sample %llu\n", n, (unsigned long long)d.sample); continue; }
        for (unsigned c = 0; c < d.info.channels; c++)
            for (long i = 0; i < n; i++) {
                int32_t v = d.out[c][i] < 0 ? -d.out[c][i] : d.out[c][i];
                if (v > peak) peak = v;
            }
        samples += (uint64_t)n;
    }
    printf("%llu samples per channel, peak %ld of %ld\n", (unsigned long long)samples, (long)peak, (long)((1L << (d.info.bits - 1)) - 1));
    free(mem);
    fclose(f);
    return 0;
}
