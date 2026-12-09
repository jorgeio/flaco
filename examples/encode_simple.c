/* flaco. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* The encoder in a few lines: two seconds of a 16-bit stereo tone to a FLAC file at level 5.
 *   encode_simple OUT.flac */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "flaco.h"

static int on_write(void *user, const uint8_t *data, size_t n) { return fwrite(data, 1, n, (FILE *)user) != n; }

int main(int argc, char **argv)
{
    if (argc != 2) { fputs("usage: encode_simple OUT.flac\n", stderr); return 2; }
    FILE *out = fopen(argv[1], "wb");
    if (!out) { perror(argv[1]); return 1; }
    enum { RATE = 44100, FRAMES = 2 * RATE };
    FlacoConfig c = { 2, 16, RATE, FRAMES, 5, 0, 0 };      /* channels, bits, rate, length, level */
    static Flaco e;
    size_t need = flaco_mem(&c);
    void *mem = malloc(need);
    if (!mem || flaco_init(&e, &c, mem, need, on_write, out)) { fputs("cannot start the encoder\n", stderr); return 1; }
    uint8_t head[42] = { 'f', 'L', 'a', 'C', 0, 0, 0, 34 };      /* marker, then the STREAMINFO block */
    flaco_streaminfo(&e, head + 8);
    fwrite(head, 1, sizeof head, out);
    /* the last metadata block: VORBIS_COMMENT with the vendor string (which encoder wrote the
     * file) and no comments; its lengths are little-endian (RFC 9639 8.6) */
    static const char vendor[] = FLACO_VENDOR_STRING;
    const uint32_t vl = sizeof vendor - 1, bl = 4 + vl + 4;
    const uint8_t vc[8] = { 0x80 | 4, (uint8_t)(bl >> 16), (uint8_t)(bl >> 8), (uint8_t)bl,
                            (uint8_t)vl, (uint8_t)(vl >> 8), (uint8_t)(vl >> 16), (uint8_t)(vl >> 24) };
    const uint8_t none[4] = { 0, 0, 0, 0 };                        /* number of comments */
    fwrite(vc, 1, sizeof vc, out);
    fwrite(vendor, 1, vl, out);
    fwrite(none, 1, sizeof none, out);
    static int16_t pcm[2 * FRAMES];
    for (int i = 0; i < FRAMES; i++) {
        double t = (double)i / RATE;
        pcm[2 * i] = (int16_t)(12000 * sin(2 * 3.14159265358979 * 440 * t));
        pcm[2 * i + 1] = (int16_t)(12000 * sin(2 * 3.14159265358979 * 660 * t));
    }
    if (flaco_encode_s16(&e, pcm, FRAMES) < 0 || flaco_finish(&e)) { fputs("encoder error\n", stderr); return 1; }
    flaco_streaminfo(&e, head + 8);                          /* now complete: frame sizes and MD5 */
    if (fseek(out, 8, SEEK_SET) || fwrite(head + 8, 1, 34, out) != 34 || fclose(out)) { perror(argv[1]); return 1; }
    free(mem);
    return 0;
}
