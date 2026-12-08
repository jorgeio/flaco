/* flaco. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* flaco: the program. Encodes WAVE or FLAC to FLAC, decodes FLAC to WAVE, tests and lists FLAC
 * files, with src/flaco.c (encoder), src/flacod.c (decoder) and, built with -DFLACO_THREADS,
 * src/flaco_mt.c (-j). Run with no arguments for the options. */
#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flaco.h"
#include "flacod.h"
#ifdef FLACO_THREADS
#include "flaco_mt.h"
#endif

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#define fseek64 _fseeki64
#define ftell64 _ftelli64
#else
#include <sys/types.h>
#define fseek64 fseeko
#define ftell64 ftello
#endif

static const char USAGE[] =
    "flaco " FLACO_VERSION ": FLAC encoder and decoder\n"
    "\n"
    "  flaco [options] IN.wav|IN.flac [OUT.flac]      encode (FLAC in: re-encode, keeping its tags)\n"
    "  flaco [options] IN...                          encode each to IN.flac\n"
    "  flaco -d [options] IN.flac [OUT.wav]           decode (OUT '-': standard output)\n"
    "  flaco -t IN.flac...                            test: decode, check every CRC and the MD5\n"
    "  flaco --list IN.flac...                        format and metadata\n"
    "\n"
    "Encoding:\n"
    "  -0 .. -8            levels named after flac's presets (default -5)\n"
    "  -9                  the smallest files inside FLAC's streamable subset (slow)\n"
    "  -10                 smaller still, outside the subset up to 48 kHz (slower)\n"
    "  -b N                block size in samples\n"
    "  -j N                threads (0: one per processor)\n"
    "  -T NAME=VALUE       add a tag (Vorbis comment); repeatable\n"
    "  --picture FILE      add a picture (PNG, JPEG or GIF), front cover unless --picture-type\n"
    "  --picture-type N    the picture's type (0-20, RFC 9639 8.8); applies to the next --picture\n"
    "  -S SECONDS          a seek point every SECONDS (default 10); --no-seektable for none\n"
    "  --padding N         bytes of padding for later tag edits (default 8192); --no-padding\n"
    "  --no-keep           from a FLAC input keep nothing but the audio\n"
    "  -V, --verify        decode what was written and check it against the input\n"
    "Decoding:\n"
    "  --raw               samples only: signed, little-endian, interleaved, no WAVE header\n"
    "  --skip N, --until N first and end sample (per channel)\n"
    "  --no-md5, --no-crc  skip those checks\n"
    "All:\n"
    "  -o OUT              output file (one input)\n"
    "  -f                  overwrite existing files\n"
    "  -s                  silent: only errors\n"
    "  --version\n";

/* ------------------------------------------------------------------ small helpers */

static int quiet, force;
static void put16le(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32le(uint8_t *p, uint32_t v) { put16le(p, v); put16le(p + 2, v >> 16); }
static void put24be(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 16); p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)v; }
static void put32be(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); put24be(p + 1, v); }
static void put64be(uint8_t *p, uint64_t v) { put32be(p, (uint32_t)(v >> 32)); put32be(p + 4, (uint32_t)v); }
static uint32_t le(const uint8_t *p, int n) { uint32_t v = 0; for (int i = 0; i < n; i++) v |= (uint32_t)p[i] << (8 * i); return v; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static int ends_withi(const char *s, const char *e)
{
    size_t a = strlen(s), b = strlen(e);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) {
        char x = s[a - b + i], y = e[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (x != y) return 0;
    }
    return 1;
}
static char *swap_ext(const char *in, const char *ext)
{
    size_t l = strlen(in);
    char *s = malloc(l + strlen(ext) + 1);
    if (!s) return 0;
    memcpy(s, in, l + 1);
    char *dot = strrchr(s, '.'), *sep = strrchr(s, '/');
#if defined(_WIN32)
    char *bs = strrchr(s, '\\');
    if (bs > sep) sep = bs;
#endif
    if (dot && (!sep || dot > sep)) *dot = 0;
    strcat(s, ext);
    return s;
}
static int exists(const char *p) { FILE *f = fopen(p, "rb"); if (f) fclose(f); return f != 0; }
static FILE *open_out(const char *name)
{
    if (!strcmp(name, "-")) {
#if defined(_WIN32)
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        return stdout;
    }
    if (!force && exists(name)) { fprintf(stderr, "%s exists (-f to overwrite)\n", name); return 0; }
    FILE *f = fopen(name, "wb");
    if (!f) fprintf(stderr, "%s: %s\n", name, strerror(errno));
    return f;
}
static uint64_t file_size(FILE *f)
{
    long long here = (long long)ftell64(f), n = -1;
    if (here >= 0 && !fseek64(f, 0, SEEK_END)) n = (long long)ftell64(f);
    if (here >= 0) fseek64(f, here, SEEK_SET);
    return n > 0 ? (uint64_t)n : 0;
}

static const char *derr(long e)
{
    switch (e) {
    case FLACOD_ERR_IO: return "read error";
    case FLACOD_ERR_FORMAT: return "not a FLAC stream this decoder takes";
    case FLACOD_ERR_MEM: return "out of memory";
    case FLACOD_ERR_FRAME: return "damaged frame";
    case FLACOD_ERR_CRC: return "frame CRC-16 mismatch";
    case FLACOD_ERR_MD5: return "MD5 of the audio differs from STREAMINFO";
    default: return "error";
    }
}

/* ------------------------------------------------------------------ FLAC input (flacod) */


/* metadata blocks gathered whole, in order (for --list and to carry over when re-encoding) */
typedef struct { unsigned type; uint32_t len; uint8_t *data; } Block;
typedef struct { Block *b; unsigned n, cap; int keep; } Blocks;
typedef struct {
    FILE *f;
    Flacod d;
    void *mem;
    Blocks meta;
} FlacIn;
/* the input's user pointer is its FlacIn */
static size_t rd(void *u, uint8_t *b, size_t n) { return fread(b, 1, n, ((FlacIn *)u)->f); }
static int sk(void *u, uint64_t o) { return fseek64(((FlacIn *)u)->f, (long long)o, SEEK_SET) != 0; }
static void on_meta(void *user, unsigned type, uint32_t len, uint32_t at, const uint8_t *data, size_t n)
{
    Blocks *bs = &((FlacIn *)user)->meta;
    if (!bs->keep) return;
    if (at == 0) {
        if (bs->n == bs->cap) {
            Block *nb = realloc(bs->b, (bs->cap * 2 + 4) * sizeof *nb);
            if (!nb) return;
            bs->b = nb; bs->cap = bs->cap * 2 + 4;
        }
        bs->b[bs->n].type = type;
        bs->b[bs->n].len = len;
        bs->b[bs->n].data = malloc(len ? len : 1);
        bs->n++;
    }
    Block *b = &bs->b[bs->n - 1];
    if (b->data && b->type == type && b->len == len) memcpy(b->data + at, data, n);
}
static void blocks_free(Blocks *bs) { for (unsigned i = 0; i < bs->n; i++) free(bs->b[i].data); free(bs->b); memset(bs, 0, sizeof *bs); }

static int flac_open(FlacIn *in, const char *name, unsigned flags, int keep_meta)
{
    memset(&in->meta, 0, sizeof in->meta);
    in->meta.keep = keep_meta;
    in->mem = 0;
    in->f = strcmp(name, "-") ? fopen(name, "rb") : stdin;
#if defined(_WIN32)
    if (in->f == stdin) _setmode(_fileno(stdin), _O_BINARY);
#endif
    if (!in->f) { fprintf(stderr, "%s: %s\n", name, strerror(errno)); return 1; }
    FlacodIo io = { rd, in->f == stdin ? 0 : sk, in->f == stdin ? 0 : file_size(in->f), in };
    int r = flacod_open(&in->d, &io, flags, on_meta);
    if (!r) {
        size_t need = flacod_mem(&in->d.info);
        in->mem = malloc(need);
        r = in->mem ? flacod_start(&in->d, in->mem, need) : FLACOD_ERR_MEM;
    }
    if (r) { fprintf(stderr, "%s: %s\n", name, derr(r)); if (in->f != stdin) fclose(in->f); in->f = 0; free(in->mem); blocks_free(&in->meta); return 1; }
    return 0;
}
static void flac_close(FlacIn *in) { if (in->f && in->f != stdin) fclose(in->f); free(in->mem); blocks_free(&in->meta); in->f = 0; in->mem = 0; }

/* ------------------------------------------------------------------ WAVE in and out */

typedef struct {
    FILE *f;
    unsigned channels, bits, bytes;
    uint32_t rate;
    uint64_t frames;           /* 0 with an unknown length (read to the end) */
    int unknown;
} WavIn;

static int wav_open(WavIn *w, const char *name)
{
    memset(w, 0, sizeof *w);
    w->f = strcmp(name, "-") ? fopen(name, "rb") : stdin;
#if defined(_WIN32)
    if (w->f == stdin) _setmode(_fileno(stdin), _O_BINARY);
#endif
    if (!w->f) { fprintf(stderr, "%s: %s\n", name, strerror(errno)); return 1; }
    uint8_t h[12], ck[8], fmt[40];
    if (fread(h, 1, 12, w->f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { fprintf(stderr, "%s: not a WAVE or FLAC file\n", name); return 1; }
    while (fread(ck, 1, 8, w->f) == 8) {
        uint32_t sz = le(ck + 4, 4);
        if (!memcmp(ck, "fmt ", 4)) {
            if (sz < 16 || sz > 40 || fread(fmt, 1, sz, w->f) != sz) { fprintf(stderr, "%s: bad fmt chunk\n", name); return 1; }
            unsigned tag = le(fmt, 2), cont = le(fmt + 14, 2);
            w->channels = le(fmt + 2, 2); w->rate = le(fmt + 4, 4); w->bits = cont;
            if (tag == 0xFFFE && sz >= 26) { tag = le(fmt + 24, 2); if (le(fmt + 18, 2)) w->bits = le(fmt + 18, 2); }
            if (tag != 1) { fprintf(stderr, "%s: not integer PCM\n", name); return 1; }
            w->bytes = (cont + 7) / 8;
            if (w->bits > 8 * w->bytes || !w->bits) { fprintf(stderr, "%s: bad sample size\n", name); return 1; }
            if (sz & 1) fgetc(w->f);
        } else if (!memcmp(ck, "data", 4)) {
            if (!w->bytes) break;
            if (sz == 0 || sz == 0xFFFFFFFFu) w->unknown = 1;              /* written while streaming */
            else w->frames = sz / ((uint64_t)w->bytes * w->channels);
            return 0;
        } else {
            for (uint32_t k = sz + (sz & 1); k; ) {                      /* (works on a pipe too) */
                uint8_t skip[4096];
                size_t n = k < sizeof skip ? k : sizeof skip;
                if (fread(skip, 1, n, w->f) != n) break;
                k -= (uint32_t)n;
            }
        }
    }
    fprintf(stderr, "%s: no fmt chunk before the data\n", name);
    return 1;
}

/* channel masks for FLAC's channel orders (RFC 9639 9.1.3) */
static const uint32_t MASK[9] = { 0, 0x4, 0x3, 0x7, 0x33, 0x37, 0x3F, 0x70F, 0x63F };
static int wav_header(FILE *out, const FlacodInfo *f, uint64_t frames)
{
    unsigned by = (f->bits + 7u) / 8, ch = f->channels;
    int ext = ch > 2 || f->bits > 16 || f->bits % 8;
    uint64_t data = frames * by * ch;
    if (data > 0xFFFFFFFFu - 80) data = 0xFFFFFFFFu - 80;
    uint8_t h[80];
    uint32_t fmt = ext ? 40 : 16, n;
    memcpy(h, "RIFF", 4); put32le(h + 4, (uint32_t)(4 + 8 + fmt + 8 + data + (data & 1))); memcpy(h + 8, "WAVEfmt ", 8);
    put32le(h + 16, fmt); put16le(h + 20, ext ? 0xFFFE : 1); put16le(h + 22, ch); put32le(h + 24, f->rate);
    put32le(h + 28, f->rate * by * ch); put16le(h + 32, by * ch); put16le(h + 34, 8 * by);
    n = 36;
    if (ext) {
        static const uint8_t PCM_GUID[16] = { 1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 };
        put16le(h + 36, 22); put16le(h + 38, f->bits); put32le(h + 40, MASK[ch]); memcpy(h + 44, PCM_GUID, 16);
        n = 60;
    }
    memcpy(h + n, "data", 4); put32le(h + n + 4, (uint32_t)data);
    return fwrite(h, 1, n + 8, out) != n + 8;
}

/* ------------------------------------------------------------------ -d, -t, --list */

static void list_block(const Block *b)
{
    static const char *names[] = { "STREAMINFO", "PADDING", "APPLICATION", "SEEKTABLE", "VORBIS_COMMENT", "CUESHEET", "PICTURE" };
    const uint8_t *m = b->data;
    uint32_t len = b->len;
    printf("  %s (%u bytes)", b->type < 7 ? names[b->type] : "reserved type", len);
    if (b->type == 4 && len >= 8) {
        uint32_t vl = le(m, 4), i = 4 + vl;
        if (i <= len) printf(": vendor \"%.*s\"", (int)vl, (const char *)m + 4);
        uint32_t count = i + 4 <= len ? le(m + i, 4) : 0;
        i += 4;
        putchar('\n');
        for (uint32_t k = 0; k < count && i + 4 <= len; k++) {
            uint32_t l = le(m + i, 4);
            if (l > len - i - 4) break;
            printf("    %.*s\n", (int)l, (const char *)m + i + 4);
            i += 4 + l;
        }
        return;
    }
    if (b->type == 6 && len >= 32) {
        uint32_t ml = be32(m + 4);
        if (8 + ml + 4 <= len) {
            uint32_t dl = be32(m + 8 + ml), i = 12 + ml + dl;
            if (i + 20 <= len)
                printf(": type %u, %.*s, %ux%u, %u bytes of image", be32(m), (int)ml, (const char *)m + 8, be32(m + i), be32(m + i + 4), be32(m + i + 16));
        }
    }
    if (b->type == 3) printf(": %u seek points", len / 18);
    if (b->type == 2 && len >= 4) printf(": id \"%.4s\"", (const char *)m);
    putchar('\n');
}

static int do_list(const char *name)
{
    FlacIn in;
    if (flac_open(&in, name, 0, 1)) return 1;
    const FlacodInfo *f = &in.d.info;
    printf("%s:\n  %u Hz, %u channels, %u bits, %llu samples, blocks %u..%u, frames %u..%u bytes\n  MD5 ",
           name, f->rate, f->channels, f->bits, (unsigned long long)f->total, f->min_block, f->max_block, f->min_frame, f->max_frame);
    for (int i = 0; i < 16; i++) printf("%02x", f->md5[i]);
    putchar('\n');
    for (unsigned i = 0; i < in.meta.n; i++) list_block(&in.meta.b[i]);
    flac_close(&in);
    return 0;
}

/* decode (out != 0) or test (out == 0) one file */
static int do_decode(const char *name, const char *outname, int raw, unsigned flags, uint64_t skip, uint64_t until)
{
    FlacIn in;
    if (flac_open(&in, name, flags, 0)) return 1;
    const FlacodInfo *fi = &in.d.info;
    int r;
    if (skip && (r = flacod_seek(&in.d, skip))) { fprintf(stderr, "%s: cannot seek (%s)\n", name, r == FLACOD_ERR_IO ? "input cannot seek" : "past the end"); flac_close(&in); return 1; }
    uint64_t end = until ? until : fi->total;
    FILE *out = 0;
    if (outname) {
        out = open_out(outname);
        if (!out) { flac_close(&in); return 1; }
        setvbuf(out, 0, _IOFBF, 1 << 16);
        if (!raw && wav_header(out, fi, end > skip ? end - skip : 0)) { fprintf(stderr, "%s: write error\n", outname); flac_close(&in); return 1; }
    }
    unsigned by = (fi->bits + 7u) / 8, ch = fi->channels, shift = 8 * by - fi->bits;
    uint8_t *pcm = malloc((size_t)fi->max_block * ch * by);
    uint64_t done = 0, frames = 0, bad = 0;
    int fail = !pcm;
    for (long n; !fail && (n = flacod_frame(&in.d)) != 0; ) {
        if (n < 0) {
            bad++;
            fprintf(stderr, "%s: %s near sample %llu\n", name, derr(n), (unsigned long long)in.d.sample);
            if (n == FLACOD_ERR_MD5 || n == FLACOD_ERR_IO) break;
            continue;
        }
        frames++;
        if (until && in.d.sample + (uint64_t)n > until) n = in.d.sample >= until ? 0 : (long)(until - in.d.sample);
        if (out && n) {
            uint8_t *q = pcm;
            for (long i = 0; i < n; i++)
                for (unsigned c = 0; c < ch; c++) {
                    uint32_t v = (uint32_t)in.d.out[c][i] << shift;
                    if (by == 1) *q++ = (uint8_t)(raw ? v : v + 128);   /* WAVE's 8 bits are unsigned */
                    else for (unsigned j = 0; j < by; j++) *q++ = (uint8_t)(v >> (8 * j));
                }
            if (fwrite(pcm, (size_t)ch * by, (size_t)n, out) != (size_t)n) { fprintf(stderr, "%s: write error\n", outname); fail = 1; break; }
        }
        done += (uint64_t)n;
        if (until && in.d.sample + (uint64_t)n >= until) break;
    }
    if (out && !raw && !fail && (done * by * ch) & 1) fputc(0, out);
    if (out && !raw && !fail && out != stdout && end != skip + done && !fseek64(out, 0, SEEK_SET)) wav_header(out, fi, done);
    if (out && (out == stdout ? fflush(out) : fclose(out))) { fprintf(stderr, "%s: write error\n", outname); fail = 1; }
    free(pcm);
    flac_close(&in);
    if (bad) fail = 1;
    if (!fail && fi->total && !skip && !until && done != fi->total) {
        fprintf(stderr, "%s: %llu samples decoded, STREAMINFO says %llu\n", name, (unsigned long long)done, (unsigned long long)fi->total);
        fail = 1;
    }
    if (!quiet || fail)
        fprintf(stderr, "%s: %s (%llu samples, %llu frames%s)\n", name, fail ? "FAILED" : out ? "decoded" : "ok",
                (unsigned long long)done, (unsigned long long)frames, !(flags & FLACOD_MD5) || skip || until ? ", MD5 not checked" : "");
    return fail;
}

/* ------------------------------------------------------------------ encoding */

/* output: gathered 64 KB at a time (the encoder hands over a few hundred bytes at a time) */
typedef struct { FILE *f; uint8_t buf[1 << 16]; size_t n; uint64_t written; } Out;
static int out_flush(Out *o) { size_t n = o->n; o->n = 0; return n && fwrite(o->buf, 1, n, o->f) != n; }
static int out_put(void *u, const uint8_t *d, size_t n)
{
    Out *o = u;
    o->written += n;
    if (o->n + n > sizeof o->buf && out_flush(o)) return 1;
    if (n > sizeof o->buf) return fwrite(d, 1, n, o->f) != n;
    memcpy(o->buf + o->n, d, n);
    o->n += n;
    return 0;
}

/* seek table (RFC 9639 8.5): a point every `every` samples, each the frame that holds it */
typedef struct { uint64_t every, next; uint8_t *pts; unsigned n, used; } Seek;
static Seek seek;
static void on_frame(void *user, uint64_t sample, uint64_t offset, uint32_t samples, uint32_t bytes)
{
    (void)user; (void)bytes;
    while (seek.used < seek.n && seek.next < sample + samples) {
        uint8_t *p = seek.pts + 18 * seek.used;
        if (seek.used && be32(p - 18) == (uint32_t)(sample >> 32) && be32(p - 14) == (uint32_t)sample) {   /* that frame again */
            seek.next += seek.every;
            continue;
        }
        put64be(p, sample); put64be(p + 8, offset); p[16] = (uint8_t)(samples >> 8); p[17] = (uint8_t)samples;
        seek.used++;
        seek.next += seek.every;
    }
}

typedef struct { const char *file; unsigned type; } Pic;
typedef struct {
    int level; unsigned block, threads;
    const char **tags; unsigned ntags;
    Pic *pics; unsigned npics;
    double seek_s; long padding; int keep, verify;
} EncOpts;

/* a PICTURE block (RFC 9639 8.8) from an image file: type, MIME type, size and depth read from it */
static uint8_t *picture_block(const Pic *p, uint32_t *len)
{
    FILE *f = fopen(p->file, "rb");
    if (!f) { fprintf(stderr, "%s: %s\n", p->file, strerror(errno)); return 0; }
    uint64_t n = file_size(f);
    if (!n || n > (1u << 24) - 64) { fprintf(stderr, "%s: empty, or too big for a FLAC metadata block\n", p->file); fclose(f); return 0; }
    uint8_t *img = malloc((size_t)n);
    if (!img || fread(img, 1, (size_t)n, f) != n) { fclose(f); free(img); fprintf(stderr, "%s: read error\n", p->file); return 0; }
    fclose(f);
    const char *mime = "image/";
    uint32_t w = 0, h = 0, depth = 0, colours = 0;
    if (n > 24 && !memcmp(img, "\x89PNG\r\n\x1a\n", 8)) {
        static const uint8_t bpp[7] = { 1, 0, 3, 1, 2, 0, 4 };   /* samples per pixel by colour type */
        mime = "image/png"; w = be32(img + 16); h = be32(img + 20);
        if (n > 25 && img[25] < 7) depth = img[24] * (uint32_t)(bpp[img[25]] ? bpp[img[25]] : 1);
    } else if (n > 4 && img[0] == 0xFF && img[1] == 0xD8) {
        mime = "image/jpeg";
        for (size_t i = 2; i + 9 < n; ) {                          /* the frame header (SOFn) */
            if (img[i] != 0xFF) { i++; continue; }
            uint8_t m = img[i + 1];
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                h = (uint32_t)img[i + 5] << 8 | img[i + 6]; w = (uint32_t)img[i + 7] << 8 | img[i + 8]; depth = 8u * img[i + 9];
                break;
            }
            if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
            i += 2 + ((size_t)img[i + 2] << 8 | img[i + 3]);
        }
    } else if (n > 10 && !memcmp(img, "GIF8", 4)) {
        mime = "image/gif"; w = le(img + 6, 2); h = le(img + 8, 2);
        depth = (img[10] & 7u) + 1; colours = (img[10] & 0x80) ? 1u << depth : 0;
    } else {
        fprintf(stderr, "%s: not a PNG, JPEG or GIF file\n", p->file);
        free(img);
        return 0;
    }
    uint32_t ml = (uint32_t)strlen(mime);
    *len = 32 + ml + (uint32_t)n;
    uint8_t *b = malloc(*len), *q = b;
    if (!b) { free(img); return 0; }
    put32be(q, p->type); put32be(q + 4, ml); memcpy(q + 8, mime, ml); q += 8 + ml;
    put32be(q, 0);                                              /* no description */
    put32be(q + 4, w); put32be(q + 8, h); put32be(q + 12, depth); put32be(q + 16, colours); put32be(q + 20, (uint32_t)n);
    memcpy(q + 24, img, (size_t)n);
    free(img);
    return b;
}

/* the VORBIS_COMMENT block (RFC 9639 8.6, little-endian lengths): the input's comments (if
 * kept), then -T's */
static uint8_t *comment_block(const Blocks *in, const EncOpts *o, uint32_t *len)
{
    static const char vendor[] = "flaco " FLACO_VERSION;
    const uint8_t *old = 0;
    uint32_t oldlen = 0, oldn = 0, oldat = 0;
    for (unsigned i = 0; in && i < in->n; i++)
        if (in->b[i].type == 4 && in->b[i].len >= 8) {
            old = in->b[i].data; oldlen = in->b[i].len;
            uint32_t vl = le(old, 4);
            if (8 + (uint64_t)vl <= oldlen) { oldat = 8 + vl; oldn = le(old + 4 + vl, 4); }
            break;
        }
    size_t size = 8 + sizeof vendor - 1 + (oldat ? oldlen - oldat : 0);
    for (unsigned i = 0; i < o->ntags; i++) size += 4 + strlen(o->tags[i]);
    if (!oldn && !o->ntags) return 0;
    if (size >= 1u << 24) { fputs("tags too big for a FLAC metadata block\n", stderr); return 0; }
    uint8_t *b = malloc(size), *q = b;
    if (!b) return 0;
    put32le(q, sizeof vendor - 1); memcpy(q + 4, vendor, sizeof vendor - 1); q += 4 + sizeof vendor - 1;
    put32le(q, oldn + o->ntags); q += 4;
    if (oldat) { memcpy(q, old + oldat, oldlen - oldat); q += oldlen - oldat; }
    for (unsigned i = 0; i < o->ntags; i++) { uint32_t l = (uint32_t)strlen(o->tags[i]); put32le(q, l); memcpy(q + 4, o->tags[i], l); q += 4 + l; }
    *len = (uint32_t)size;
    return b;
}

static int encode(const char *name, const char *outname, const EncOpts *o)
{
    const int from_flac = ends_withi(name, ".flac") || ends_withi(name, ".fla");
    FlacIn fin;
    WavIn win;
    FlacoConfig c = { 0, 0, 0, 0, o->level, o->block, 0 };
    Blocks *kept = 0;
    if (from_flac) {
        if (flac_open(&fin, name, FLACOD_CRC | FLACOD_MD5, o->keep)) return 1;
        c.channels = fin.d.info.channels; c.bits = fin.d.info.bits; c.rate = fin.d.info.rate; c.total = fin.d.info.total;
        kept = &fin.meta;
    } else {
        if (wav_open(&win, name)) { if (win.f && win.f != stdin) fclose(win.f); return 1; }
        c.channels = win.channels; c.bits = win.bits; c.rate = win.rate; c.total = win.frames;
    }
    int fail = 0;
    char *tmp = 0;
    Out *out = calloc(1, sizeof *out);
    uint8_t **blk = calloc(64, sizeof *blk);
    uint32_t *blen = calloc(64, sizeof *blen);
    unsigned *btype = calloc(64, sizeof *btype), nb = 0;
    void *mem = 0;
    Flaco *e = calloc(1, sizeof *e);
#ifdef FLACO_THREADS
    FlacoMt *mt = 0;
#endif
    seek.pts = 0; seek.n = seek.used = 0;
    if (!out || !blk || !blen || !btype || !e) { fputs("out of memory\n", stderr); fail = 1; goto done; }
    if (!flaco_mem(&c)) { fprintf(stderr, "%s: %u channels, %u bits, %u Hz: not a format FLAC takes\n", name, c.channels, c.bits, c.rate); fail = 1; goto done; }

    /* the metadata after STREAMINFO: tags, pictures, blocks kept from a FLAC input, seek table, padding */
    {
        uint32_t l = 0;
        uint8_t *vc = comment_block(kept, o, &l);
        if (vc) { blk[nb] = vc; blen[nb] = l; btype[nb++] = 4; }
        for (unsigned i = 0; kept && i < kept->n && nb < 60; i++) {
            unsigned t = kept->b[i].type;
            if (t == 0 || t == 1 || t == 3 || t == 4) continue;                  /* made anew */
            blk[nb] = malloc(kept->b[i].len ? kept->b[i].len : 1);
            if (!blk[nb]) continue;
            memcpy(blk[nb], kept->b[i].data, kept->b[i].len); blen[nb] = kept->b[i].len; btype[nb++] = t;
        }
        for (unsigned i = 0; i < o->npics && nb < 60; i++) {
            uint8_t *p = picture_block(&o->pics[i], &l);
            if (!p) { fail = 1; goto done; }
            blk[nb] = p; blen[nb] = l; btype[nb++] = 6;
        }
        if (o->seek_s > 0 && c.total && strcmp(outname, "-")) {
            seek.every = (uint64_t)(o->seek_s * c.rate);
            if (!seek.every) seek.every = 1;
            uint64_t n = (c.total + seek.every - 1) / seek.every;
            if (n > 65535) { n = 65535; seek.every = (c.total + n - 1) / n; }
            seek.n = (unsigned)n; seek.next = 0;
            seek.pts = calloc(seek.n, 18);
            if (seek.pts) { blk[nb] = calloc(seek.n, 18); blen[nb] = 18 * seek.n; btype[nb++] = 3; }
        }
        if (o->padding > 0) { blk[nb] = calloc((size_t)o->padding, 1); blen[nb] = (uint32_t)o->padding; btype[nb++] = 1; }
    }

    /* the output: to a temporary name when it would replace the input */
    const char *target = outname;
    if (strcmp(outname, "-") && strcmp(name, "-") && !strcmp(name, outname)) {
        tmp = malloc(strlen(outname) + 12);
        if (!tmp) { fail = 1; goto done; }
        sprintf(tmp, "%s.flaco-tmp", outname);
        target = tmp;
        int f0 = force; force = 1;
        out->f = open_out(target);
        force = f0;
    } else out->f = open_out(target);
    if (!out->f) { fail = 1; goto done; }

    uint8_t head[42] = { 'f', 'L', 'a', 'C', 0, 0, 0, 34 };
    if (!nb) head[4] = 0x80;                                                       /* STREAMINFO is the last block */
#ifdef FLACO_THREADS
    if (o->threads > 1) {
        size_t need = flaco_mt_mem(&c, o->threads);
        mem = malloc(need);
        if (!mem || flaco_mt_init(&mt, &c, o->threads, mem, need, out_put, out)) { fprintf(stderr, "%s: cannot start the encoder\n", name); fail = 1; goto done; }
        if (seek.pts) flaco_mt_on_frame(mt, on_frame);
        flaco_mt_streaminfo(mt, head + 8);
    } else
#endif
    {
        size_t need = flaco_mem(&c);
        mem = malloc(need);
        if (!mem || flaco_init(e, &c, mem, need, out_put, out)) { fprintf(stderr, "%s: cannot start the encoder\n", name); fail = 1; goto done; }
        if (seek.pts) e->on_frame = on_frame;
        flaco_streaminfo(e, head + 8);
    }
#ifdef FLACO_THREADS
#define ENC(form, p, k) (mt ? flaco_mt_encode##form(mt, p, k) : flaco_encode##form(e, p, k))
#else
#define ENC(form, p, k) flaco_encode##form(e, p, k)
#endif
    fwrite(head, 1, 42, out->f);
    uint64_t meta_at = 42;
    for (unsigned i = 0; i < nb; i++) {
        uint8_t bh[4] = { (uint8_t)(btype[i] | (i + 1 == nb ? 0x80 : 0)) };
        put24be(bh + 1, blen[i]);
        fwrite(bh, 1, 4, out->f);
        fwrite(blk[i], 1, blen[i], out->f);
        meta_at += 4 + (uint64_t)blen[i];
    }
    long r = 0;
    uint64_t taken = 0;
    if (from_flac) {
        const unsigned ch = c.channels;
        int32_t *il = malloc((size_t)fin.d.info.max_block * ch * sizeof *il);
        if (!il) { fail = 1; goto done; }
        for (long n; r >= 0 && (n = flacod_frame(&fin.d)) != 0; ) {
            if (n < 0) { fprintf(stderr, "%s: %s near sample %llu\n", name, derr(n), (unsigned long long)fin.d.sample); r = -1; break; }
            for (long i = 0; i < n; i++)
                for (unsigned k = 0; k < ch; k++) il[(size_t)i * ch + k] = fin.d.out[k][i];
            r = ENC(, il, (size_t)n);
            taken += (uint64_t)n;
        }
        free(il);
    } else {
        enum { N = 16384 };
        const unsigned bytes = win.bytes, ch = win.channels;
        const size_t frame = (size_t)bytes * ch;
        uint8_t *raw = malloc(N * frame);
        int32_t *wide = malloc(N * ch * sizeof *wide);
        int16_t *s16 = malloc(N * ch * sizeof *s16);
        static const uint16_t one = 1;
        const int native16 = bytes == 2 && win.bits == 16 && *(const uint8_t *)&one;
        const int shift = (int)(8 * bytes - win.bits);
        if (!raw || !wide || !s16) { fail = 1; free(raw); free(wide); free(s16); goto done; }
        for (uint64_t left = win.frames; r >= 0 && (left || win.unknown); ) {
            size_t want = !win.unknown && left < N ? (size_t)left : N;
            size_t k = fread(native16 ? (void *)s16 : (void *)raw, frame, want, win.f);
            if (k < want && !win.unknown) { fprintf(stderr, "%s: the data ends early\n", name); r = -1; break; }
            if (!k) break;
            if (native16) r = ENC(_s16, s16, k);
            else if (!shift && bytes >= 2) r = ENC(_pcm, raw, k);
            else if (bytes == 2) { for (size_t i = 0; i < k * ch; i++) s16[i] = (int16_t)((int16_t)le(raw + 2 * i, 2) >> shift); r = ENC(_s16, s16, k); }
            else {
                for (size_t i = 0; i < k * ch; i++) {
                    uint32_t v = le(raw + i * bytes, (int)bytes);
                    wide[i] = bytes == 1 ? ((int32_t)v - 128) >> shift : (int32_t)(v << (32 - 8 * bytes)) >> (32 - 8 * bytes + (unsigned)shift);
                }
                r = ENC(, wide, k);
            }
            taken += k;
            if (!win.unknown) left -= k;
        }
        free(raw); free(wide); free(s16);
    }
    int end;
#ifdef FLACO_THREADS
    if (mt) { FlacoMt *m = mt; mt = 0; end = flaco_mt_finish(m); flaco_mt_streaminfo(m, head + 8); }
    else
#endif
    { end = flaco_finish(e); flaco_streaminfo(e, head + 8); }
    if (r < 0 || end || out_flush(out)) { fprintf(stderr, "%s: %s\n", name, r < 0 || end == FLACO_ERR_IO ? "write or read error" : "encoder error"); fail = 1; goto done; }
    /* STREAMINFO and the seek table, complete now (not on standard output) */
    if (out->f != stdout) {
        if (fseek64(out->f, 8, SEEK_SET) || fwrite(head + 8, 1, 34, out->f) != 34) { fprintf(stderr, "%s: write error\n", target); fail = 1; goto done; }
        if (seek.pts) {
            for (unsigned i = seek.used; i < seek.n; i++) { memset(seek.pts + 18 * i, 0xFF, 8); memset(seek.pts + 18 * i + 8, 0, 10); }   /* placeholders */
            uint64_t at = 42;
            for (unsigned i = 0; i < nb && btype[i] != 3; i++) at += 4 + (uint64_t)blen[i];
            if (fseek64(out->f, (long long)(at + 4), SEEK_SET) || fwrite(seek.pts, 18, seek.n, out->f) != seek.n) { fprintf(stderr, "%s: write error\n", target); fail = 1; goto done; }
        }
    }
    if (out->f == stdout ? fflush(stdout) : fclose(out->f)) { fprintf(stderr, "%s: write error\n", target); out->f = 0; fail = 1; goto done; }
    if (out->f != stdout) out->f = 0;
    if (tmp) {
        if (from_flac) flac_close(&fin);
        remove(outname);
        if (rename(tmp, outname)) { fprintf(stderr, "%s: cannot replace (%s); the new file is %s\n", outname, strerror(errno), tmp); fail = 1; goto done; }
    }
    if (!quiet) {
        double in_bytes = (double)taken * c.channels * ((c.bits + 7) / 8);
        fprintf(stderr, "%s: %s, %llu samples, %.2f%% of the PCM\n", name, outname, (unsigned long long)taken,
                in_bytes > 0 ? 100.0 * (double)(out->written + meta_at) / in_bytes : 0.0);
    }
    if (o->verify && strcmp(outname, "-")) {
        /* decode what was written: every frame's CRC-16 and the MD5 of the input, which
         * STREAMINFO now holds, must agree, and the length must be the input's */
        int q0 = quiet; quiet = 1;
        FlacIn v;
        int bad = flac_open(&v, outname, FLACOD_CRC | FLACOD_MD5, 0);
        uint64_t got = 0;
        if (!bad) {
            for (long n; (n = flacod_frame(&v.d)) != 0; ) { if (n < 0) { bad = 1; break; } got += (uint64_t)n; }
            flac_close(&v);
        }
        quiet = q0;
        if (bad || got != taken) { fprintf(stderr, "%s: VERIFY FAILED: the file written does not decode to the input\n", outname); fail = 1; }
        else if (!quiet) fprintf(stderr, "%s: verified\n", outname);
    }
done:
#ifdef FLACO_THREADS
    if (mt) flaco_mt_finish(mt);
#endif
    if (out && out->f && out->f != stdout) fclose(out->f);
    if (fail && tmp) remove(tmp);
    if (from_flac && !tmp) flac_close(&fin);
    else if (from_flac && fin.f) flac_close(&fin);
    if (!from_flac && win.f && win.f != stdin) fclose(win.f);
    for (unsigned i = 0; blk && i < nb; i++) free(blk[i]);
    free(blk); free(blen); free(btype); free(mem); free(e); free(out); free(tmp); free(seek.pts);
    seek.pts = 0;
    return fail;
}

/* ------------------------------------------------------------------ the command line */

int main(int argc, char **argv)
{
    enum { ENCODE, DECODE, TEST, LIST } mode = ENCODE;
    EncOpts o = { 5, 0, 1, 0, 0, 0, 0, 10.0, 8192, 1, 0 };
    const char *outname = 0;
    int raw = 0;
    unsigned dflags = FLACOD_CRC | FLACOD_MD5, pic_type = 3;
    uint64_t skip = 0, until = 0;
    const char **files = calloc((size_t)argc, sizeof *files);
    o.tags = calloc((size_t)argc, sizeof *o.tags);
    o.pics = calloc((size_t)argc, sizeof *o.pics);
    unsigned nf = 0;
    if (!files || !o.tags || !o.pics) return 1;
    for (int a = 1; a < argc; a++) {
        const char *s = argv[a];
        const int more = a + 1 < argc;
        if (s[0] != '-' || !s[1]) { files[nf++] = s; continue; }
        if (!strcmp(s, "--")) { while (++a < argc) files[nf++] = argv[a]; break; }
        if (s[1] >= '0' && s[1] <= '9' && (!s[2] || (!strcmp(s + 1, "10")))) o.level = atoi(s + 1);
        else if (!strcmp(s, "-d") || !strcmp(s, "--decode")) mode = DECODE;
        else if (!strcmp(s, "-t") || !strcmp(s, "--test")) mode = TEST;
        else if (!strcmp(s, "--list")) mode = LIST;
        else if (!strcmp(s, "-b") && more) o.block = (unsigned)atoi(argv[++a]);
        else if (!strcmp(s, "-j") && more) {
            const int j = atoi(argv[++a]);
#ifdef FLACO_THREADS
            o.threads = j > 0 ? (unsigned)j : flaco_mt_cpus();
            if (o.threads > FLACO_MT_MAX_THREADS) o.threads = FLACO_MT_MAX_THREADS;
#else
            if (j != 1) fputs("flaco: built without threads, -j has no effect\n", stderr);
#endif
        }
        else if (!strcmp(s, "-T") && more) {
            const char *t = argv[++a], *eq = strchr(t, '=');
            if (!eq || eq == t) { fprintf(stderr, "flaco: -T wants NAME=VALUE, not \"%s\"\n", t); return 2; }
            o.tags[o.ntags++] = t;
        }
        else if (!strcmp(s, "--picture") && more) { o.pics[o.npics].file = argv[++a]; o.pics[o.npics++].type = pic_type; pic_type = 3; }
        else if (!strcmp(s, "--picture-type") && more) { pic_type = (unsigned)atoi(argv[++a]); if (pic_type > 20) { fputs("flaco: picture types are 0 to 20\n", stderr); return 2; } }
        else if (!strcmp(s, "-S") && more) o.seek_s = atof(argv[++a]);
        else if (!strcmp(s, "--no-seektable")) o.seek_s = 0;
        else if (!strcmp(s, "--padding") && more) { o.padding = atol(argv[++a]); if (o.padding < 0 || o.padding >= 1L << 24) { fputs("flaco: padding is 0 to 16777215 bytes\n", stderr); return 2; } }
        else if (!strcmp(s, "--no-padding")) o.padding = 0;
        else if (!strcmp(s, "--no-keep")) o.keep = 0;
        else if (!strcmp(s, "-V") || !strcmp(s, "--verify")) o.verify = 1;
        else if (!strcmp(s, "--raw")) raw = 1;
        else if (!strcmp(s, "--skip") && more) skip = strtoull(argv[++a], 0, 10);
        else if (!strcmp(s, "--until") && more) until = strtoull(argv[++a], 0, 10);
        else if (!strcmp(s, "--no-md5")) dflags &= ~(unsigned)FLACOD_MD5;
        else if (!strcmp(s, "--no-crc")) dflags &= ~(unsigned)FLACOD_CRC;
        else if (!strcmp(s, "-o") && more) outname = argv[++a];
        else if (!strcmp(s, "-f") || !strcmp(s, "--force")) force = 1;
        else if (!strcmp(s, "-s") || !strcmp(s, "--silent")) quiet = 1;
        else if (!strcmp(s, "--version")) { printf("flaco %s (decoder %s)\n", FLACO_VERSION, flacod_version()); return 0; }
        else if (!strcmp(s, "-h") || !strcmp(s, "--help")) { fputs(USAGE, stdout); return 0; }
        else { fprintf(stderr, "flaco: unknown option %s (flaco --help)\n", s); return 2; }
    }
    if (!nf) { fputs(USAGE, stderr); return 2; }
    if (o.level < 0 || o.level > 10) { fputs("flaco: levels are -0 to -10\n", stderr); return 2; }
    /* two names, the second for output: "in.wav out.flac", "in.flac out.flac", "in.flac out.wav" */
    if (!outname && nf == 2 && (mode == ENCODE || mode == DECODE)) {
        const char *b = files[1];
        int is_out = mode == ENCODE ? ends_withi(b, ".flac") && !ends_withi(files[0], ".flac") && !ends_withi(files[0], ".fla")
                                    : ends_withi(b, ".wav") || ends_withi(b, ".raw") || !strcmp(b, "-");
        if (mode == ENCODE && !is_out && ends_withi(files[0], ".flac") && ends_withi(b, ".flac") && !exists(b)) is_out = 1;
        if (is_out) { outname = b; nf = 1; }
    }
    if (outname && nf > 1) { fputs("flaco: -o goes with one input\n", stderr); return 2; }
    int fail = 0;
    for (unsigned i = 0; i < nf; i++) {
        const char *in = files[i];
        if (mode == LIST) fail |= do_list(in);
        else if (mode == TEST) fail |= do_decode(in, 0, 0, dflags, 0, 0);
        else if (mode == DECODE) {
            char *made = outname ? 0 : swap_ext(in, raw ? ".raw" : ".wav");
            fail |= do_decode(in, outname ? outname : made, raw, dflags, skip, until);
            free(made);
        } else {
            char *made = 0;
            if (!outname) {
                if (!strcmp(in, "-")) { fputs("flaco: from standard input, name the output with -o\n", stderr); fail = 1; continue; }
                made = swap_ext(in, ".flac");
                if (made && !strcmp(made, in) && !force) { fprintf(stderr, "%s: would replace itself (-f to re-encode in place)\n", in); free(made); fail = 1; continue; }
            }
            fail |= encode(in, outname ? outname : made, &o);
            free(made);
        }
    }
    free(files); free(o.tags); free(o.pics);
    return fail;
}
