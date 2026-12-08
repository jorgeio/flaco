/* decoder-harness adapter for the FLAC encoder (include/eh.h). The file around the frames is
 * written here: the "fLaC" marker and one metadata block, STREAMINFO (RFC 9639 sections 6, 8.1,
 * 8.2), written first with what is known and patched when the stream is complete. */
#include <stdlib.h>
#include "eh.h"
#include "flaco.h"

const char eh_name[] = "flac";

/* our own FLAC decoder (the round trip's other half) takes mono and stereo only: bit 2 tells the
 * harness to leave streams with more channels to the black-box decoder */
int eh_supports(int channels, int bits, int rate)
{
    if (channels < 1 || channels > FLACO_MAX_CHANNELS || bits < 4 || bits > 32 || rate < 1 || rate > 1048575) return 0;
    return channels > 2 ? 3 : 1;
}

#ifndef FLAC_ADAPTER_FLAGS
#define FLAC_ADAPTER_FLAGS 0
#endif

static int put(void *u, const uint8_t *d, size_t n) { const EhSink *s = u; return s->write(s->user, d, n); }

int eh_encode(const int32_t *pcm, size_t frames, int channels, int bits, int rate, int level, const EhSink *sink)
{
    static Flaco e;
    FlacoConfig c = { (unsigned)channels, (unsigned)bits, (uint32_t)rate, frames, level > 10 ? 10 : level, 0, FLAC_ADAPTER_FLAGS & ~FLACO_NO_BUFFER };
    uint8_t head[42] = { 'f', 'L', 'a', 'C', 0x80, 0, 0, 34 };
    size_t need = flaco_mem(&c);
    void *mem = need ? malloc(need) : 0;                  /* (the harness's memory; the encoder itself never allocates) */
    int r = -1;
    if (!mem || flaco_init(&e, &c, mem, need, put, (void *)sink)) goto done;
    flaco_streaminfo(&e, head + 8);
    if (sink->write(sink->user, head, 42)) goto done;
    for (size_t at = 0; at < frames; ) {
        /* small chunks exercise the encoder's block buffer; from 1024 up everything goes in at
         * once, and whole blocks are then coded straight from this buffer */
        size_t k = eh_chunk >= 1024 || frames - at < eh_chunk ? frames - at : eh_chunk;
        if (flaco_encode(&e, pcm + at * (size_t)channels, k) < 0) goto done;
        at += k;
    }
    if (flaco_finish(&e)) goto done;
    flaco_streaminfo(&e, head + 8);
    r = sink->patch(sink->user, 8, head + 8, 34) ? -1 : 0;
done:
    free(mem);
    return r;
}
