/* flaco decoder. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* FLAC decoder, written from RFC 9639 (the FLAC format). Plain C99, integer arithmetic only,
 * no malloc: the caller supplies the decoder (a Flacod) and the sample memory, whose size is
 * known from the STREAMINFO block (flacod_mem). Any number of streams at once.
 *
 *   Flacod d;
 *   FlacodIo io = { read, seek, size, user };          (or flacod_open_mem on bytes in memory)
 *   flacod_open(&d, &io, FLACOD_CRC | FLACOD_MD5, on_meta);   reads the metadata
 *   flacod_start(&d, mem, flacod_mem(&d.info));
 *   for (long n; (n = flacod_frame(&d)) != 0; )   n > 0: d.out[0..channels-1][0..n) hold
 *       ...                                       the samples; n < 0: an error (see below)
 *
 * Build switches (all optional; the defaults are the fast build for the machine):
 *   FLACOD_CACHE_BITS   32 or 64: the bit cache's size. Default: the size of a pointer.
 *   FLACOD_FUSED        1: residual and prediction in one loop (64-bit cache only; the default
 *                       there). 0: two small passes, about half the code, ~1.6x the time.
 *   FLACOD_LPC_UNROLL   0..32: the highest predictor order with a loop of its own (default 12,
 *                       what the usual encoder presets write). 0 is the smallest code.
 *   FLACOD_PLAIN_C      no compiler built-ins or attributes at all (count-leading-zeros in C).
 *   FLACOD_MAX_CHANNELS 1..8 (default 8): sets the size of a Flacod.
 *   FLACOD_READ_BUF     bytes of input buffered for a read callback (default 4096, >= 64).
 *   FLACOD_CHECKS       0 leaves the CRC-16 and MD5 code out (the flags are then ignored).
 *   FLACOD_CRC_SLICES   8 (default): CRC-16 eight bytes a step, 4 KB of tables; 1: 512 bytes.
 *   FLACOD_SEEK         0 leaves seeking out. */
#ifndef FLACOD_H
#define FLACOD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FLACOD_VERSION_MAJOR 0
#define FLACOD_VERSION_MINOR 1
#define FLACOD_VERSION_PATCH 0
#define FLACOD_VERSION "0.1.0"
/* Until 1.0 a minor version may change the interface; from 1.0 on, only a major one does. */

#ifndef FLACOD_MAX_CHANNELS
#define FLACOD_MAX_CHANNELS 8
#endif
#ifndef FLACOD_READ_BUF
#define FLACOD_READ_BUF 4096
#endif
#ifndef FLACOD_CHECKS
#define FLACOD_CHECKS 1
#endif
#ifndef FLACOD_SEEK
#define FLACOD_SEEK 1
#endif
#ifndef FLACOD_CACHE_BITS
#if UINTPTR_MAX > 0xFFFFFFFFu
#define FLACOD_CACHE_BITS 64
#else
#define FLACOD_CACHE_BITS 32
#endif
#endif
#if FLACOD_CACHE_BITS == 64
typedef uint64_t flacod_cache_t;
#else
typedef uint32_t flacod_cache_t;
#endif

enum {
    FLACOD_OK = 0,
    FLACOD_ERR_ARG = -1,       /* a bad argument, or a call out of order */
    FLACOD_ERR_IO = -2,        /* the input could not be read or positioned */
    FLACOD_ERR_FORMAT = -3,    /* not a FLAC stream, or one this build cannot decode (channels) */
    FLACOD_ERR_MEM = -4,       /* less memory than flacod_mem() asked for */
    FLACOD_ERR_FRAME = -5,     /* a damaged frame: skipped; the next call goes on at the next one */
    FLACOD_ERR_CRC = -6,       /* (FLACOD_CRC) a frame whose CRC-16 is wrong: skipped likewise */
    FLACOD_ERR_MD5 = -7        /* (FLACOD_MD5) the end: the audio's MD5 differs from STREAMINFO's */
};

enum {
    FLACOD_CRC = 1,            /* check each frame's CRC-16 (the header's CRC-8 is always checked) */
    FLACOD_MD5 = 2             /* hash the decoded audio and compare with STREAMINFO at the end */
};

/* Input. read: up to n bytes into buf; returns the count, 0 at the end (or on an error). seek:
 * to an absolute byte offset, 0 on success (optional: null for a stream that cannot seek).
 * size: the input's length in bytes if known (seeking needs it), else 0. */
typedef struct {
    size_t (*read)(void *user, uint8_t *buf, size_t n);
    int (*seek)(void *user, uint64_t offset);
    uint64_t size;
    void *user;
} FlacodIo;

/* Metadata (RFC 9639 8): called for every block, STREAMINFO included, in pieces of `n` bytes
 * that start `at` bytes into the block's `length` bytes of data (the block header is not
 * included). type: 0 STREAMINFO, 1 PADDING, 2 APPLICATION, 3 SEEKTABLE, 4 VORBIS_COMMENT,
 * 5 CUESHEET, 6 PICTURE. Pieces are at most FLACOD_READ_BUF bytes (a whole block at once
 * with flacod_open_mem). */
typedef void (*flacod_meta_fn)(void *user, unsigned type, uint32_t length, uint32_t at, const uint8_t *data, size_t n);

typedef struct {
    uint32_t rate;             /* Hz */
    uint8_t channels;          /* 1..8 */
    uint8_t bits;              /* 4..32 bits per sample */
    uint16_t min_block, max_block;     /* samples per channel in a frame */
    uint32_t min_frame, max_frame;     /* bytes in a frame, 0: not known */
    uint64_t total;            /* samples per channel, 0: not known */
    uint8_t md5[16];           /* of the audio; all zero: not known */
    uint64_t first_frame;      /* byte offset of the first frame in the input */
} FlacodInfo;

typedef struct { uint32_t a, b, c, d, n; uint64_t bytes; uint8_t buf[64]; } FlacodMd5;

typedef struct Flacod {
    FlacodInfo info;
    /* after flacod_frame() returns n > 0: channel c's samples are out[c][0..n), right-aligned
     * in `frame_bits` bits (= info.bits unless the frame says otherwise); `sample` is the
     * number of the first of them in the stream */
    int32_t *out[FLACOD_MAX_CHANNELS];
    uint64_t sample;
    uint8_t frame_bits;

    /* the rest is the decoder's own */
    FlacodIo io;
    unsigned flags;
    const uint8_t *p, *end;            /* bytes not yet in the bit cache */
    flacod_cache_t cache;
    int bits;
    uint32_t pad;                      /* zero bytes fed in after the end of the input */
    bool eof, started, mem_input, md5_done;
    uint64_t buf_off;                  /* input offset of buf[0] (or of the memory input) */
    const uint8_t *buf;
    int32_t *block[FLACOD_MAX_CHANNELS];
    uint32_t room;                     /* samples each block[] holds */
    uint64_t next;                     /* sample number after the last frame returned */
    uint64_t seek_to;                  /* after a seek: frames end before this are dropped */
    bool seeking;
#if FLACOD_CHECKS
    uint16_t crc;                      /* CRC-16 of the frame so far */
    bool crc_on, in_frame;
    uint64_t crc_from;                 /* input offset the CRC has reached */
    uint8_t tail[24];                  /* bytes of an earlier buffer not yet in the CRC */
    uint32_t tail_n;
    uint64_t tail_off;
    FlacodMd5 md5;
#endif
    uint8_t rbuf[FLACOD_READ_BUF];
} Flacod;

/* Read the "fLaC" marker (after an ID3v2 tag, if any) and the metadata; fills d->info.
 * meta may be null. Returns FLACOD_OK or an error. */
int flacod_open(Flacod *d, const FlacodIo *io, unsigned flags, flacod_meta_fn meta);
/* The same over a whole stream in memory (kept by the caller while decoding; nothing copied). */
int flacod_open_mem(Flacod *d, const uint8_t *data, size_t n, unsigned flags, flacod_meta_fn meta, void *user);

/* Bytes of sample memory a stream needs: 4 * channels * max_block (twice that for 32-bit
 * stereo, whose side channel has 33 bits). 0 if the stream cannot be decoded by this build. */
size_t flacod_mem(const FlacodInfo *info);
/* Hand over that memory (aligned for int64_t); decoding starts at the first frame. */
int flacod_start(Flacod *d, void *mem, size_t bytes);

/* Decode the next frame. Returns its samples per channel (> 0), 0 at the end of the stream,
 * or a negative error: FLACOD_ERR_FRAME / FLACOD_ERR_CRC (that frame is lost; call again to
 * go on: d->sample then tells where), FLACOD_ERR_MD5 (once, at the end), FLACOD_ERR_IO. */
long flacod_frame(Flacod *d);

/* Go to a sample (counted per channel from 0): the next flacod_frame() starts exactly there.
 * Needs memory input, or io.seek and io.size. Turns the MD5 check off for the rest. */
int flacod_seek(Flacod *d, uint64_t sample);

/* FLACOD_VERSION of the compiled decoder (to tell it from the header's, in a shared library) */
const char *flacod_version(void);

#endif
