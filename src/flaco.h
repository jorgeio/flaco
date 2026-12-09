/* flaco. Copyright (c) 2026 Jorge Jimenez Ibarra. MIT licence: see LICENSE. */
/* FLAC encoder, written from RFC 9639 (the FLAC format). Plain C, integer arithmetic only, so the
 * same input gives the same bytes on every machine and compiler. No malloc: the caller supplies
 * the memory, and how much is needed is known before the first sample (flaco_mem).
 *
 * The encoder writes frames. The "fLaC" marker and the metadata blocks are the caller's (they
 * are a few lines; harness/adapter.c has them): flaco_streaminfo() fills the 34 bytes of the
 * STREAMINFO block, once before the first frame and again, complete, after flaco_finish(). */
#ifndef FLACO_H
#define FLACO_H
#include <stddef.h>
#include <stdint.h>

#define FLACO_VERSION_MAJOR 0
#define FLACO_VERSION_MINOR 1
#define FLACO_VERSION_PATCH 1
#define FLACO_VERSION "0.1.1"
/* The vendor string for a file's VORBIS_COMMENT block (RFC 9639 8.6), naming the encoder and its
 * version as other encoders do ("reference libFLAC 1.5.0 20250211"). The library writes no
 * metadata itself; the flaco program and examples/encode_simple.c write it with this. */
#define FLACO_VENDOR_STRING "flaco " FLACO_VERSION
/* Until 1.0 a minor version may change the interface; from 1.0 on, only a major one does. */

#define FLACO_MAX_CHANNELS 8
/* the most frames one block is written as (levels 9 and 10 cut blocks) */
#define FLACO_MAX_CUTS 32

/* ---- Build switches. Those that change the size of a Flaco (FLACO_LPC_ORDER, FLACO_CHUNK,
 * FLACO_BUF, FLACO_NARROW) must be the same in the library and in the program that uses it. */

/* Highest linear-prediction order compiled in, 0..32. 0 leaves linear prediction out: levels
 * 3..8 then code like level 2. */
#ifndef FLACO_LPC_ORDER
#define FLACO_LPC_ORDER 32
#endif
/* Samples worked on at a time (64..4096); sets the work area in Flaco. */
#ifndef FLACO_CHUNK
#define FLACO_CHUNK 256
#endif
/* Output bytes gathered before the write callback is called. */
#ifndef FLACO_BUF
#define FLACO_BUF 256
#endif
/* 1: levels 9 and 10 can cut blocks in two (frames of varying size). 0: that is left out of
 * the build. */
#ifndef FLACO_VARBLOCK
#define FLACO_VARBLOCK (FLACO_LPC_ORDER > 0)
#endif
/* 1: linear prediction multiplies 16-bit numbers where it can (the samples copied to 16 bits if
 * they fit, split in two halves if not: FLACO_SPLIT). Same bytes out; quicker where 16-bit
 * multiplies are done many at a time. On by default on 64-bit machines. */
#ifndef FLACO_NARROW
#define FLACO_NARROW (UINTPTR_MAX > 0xFFFFFFFFu && FLACO_LPC_ORDER > 0)
#endif
/* 1: samples too wide for 16 bits go through linear prediction as two 16-bit halves. 0: 64-bit
 * sums instead, which is the quicker build where the compiler has 64-bit products several at a
 * time (AVX2). Same bytes out. */
#ifndef FLACO_SPLIT
#define FLACO_SPLIT FLACO_NARROW
#endif
/* (FLACO_CRC_SLICES, in flaco.c: 1 or 8 tables for the frame CRCs; 1 for small flash.) */

enum {
    FLACO_OK = 0,
    FLACO_ERR_ARG = -1,
    FLACO_ERR_IO = -2,
    FLACO_ERR_MEM = -3,
    FLACO_ERR_STATE = -4,
    FLACO_ERR_RANGE = -5
};

enum {
    FLACO_NO_MD5 = 1,    /* leave the MD5 of the audio out of STREAMINFO (all zero: "not known") */
    FLACO_NO_BUFFER = 2, /* no block buffer: the caller hands over whole blocks (flaco_block) */
    /* no block-long residual buffer: slower at the levels with linear prediction, the bytes
     * written are the same */
    FLACO_NO_RESIDUAL = 4
};

/* the output: returns 0, or nonzero on failure */
typedef int (*flaco_write_fn)(void *user, const uint8_t *data, size_t n);

typedef struct {
    unsigned channels; /* 1..8 */
    unsigned bits;     /* 4..32 bits per sample */
    uint32_t rate;     /* 1..1048575 Hz */
    uint64_t total;    /* samples per channel if known beforehand, else 0 */
    /* 0 (fastest) .. 8 as flac's; 9: the smallest inside the streamable subset; 10: smaller
     * still, outside it (not every player takes such files) */
    int level;
    unsigned block; /* samples per block, 16..65535; 0: the level's own */
    unsigned flags;
} FlacoConfig;

typedef struct {
    uint32_t a, b, c, d, n;
    uint64_t bytes;
    uint8_t buf[64];
} FlacoMd5;

/* The encoder's state. Its members are the encoder's own: set them only as this header says
 * (on_frame), read them only through the functions below. The layout may change between minor
 * versions before 1.0. For readers of flaco.c, what the less obvious ones hold:
 *   max_order, pmax ... highest linear-prediction order and finest Rice partition order the
 *                       level allows; stereo, search, prec, tapers, gate: the level's settings
 *                       (the table `levels` in flaco.c)
 *   kmax .............. the largest Rice parameter used (14 or 30)
 *   buf16 ............. the block buffer (pcm) holds 16-bit samples
 *   finished, ended ... flaco_finish was called; a short block (the stream's last) was coded
 *   err ............... the first error, returned by every call after it
 *   sums, lpc, win, res, vb, pcm, c16: the parts of the caller's memory (see setup in flaco.c);
 *                       res_n: residual samples res holds (0: room for a chunk only)
 *   have, hashed ...... samples in the block buffer; how many of them the MD5 has seen
 *   win_n, win_w2 ..... the length the taper weights in win are for, and their squares' sum
 *   vbs, gx, gw, min_block, max_block, last_block: varying block sizes (levels 9 and 10)
 *   acc, fill ......... the bit writer: bits not yet in buf, and how many; n: bytes in buf;
 *                       bytes: bytes written in all; crc, crc_from: the frame's CRC-16 so far,
 *                       and the byte of buf it has reached
 *   samples, frames ... per channel so far; frames so far (the next frame's number)
 *   serial, ready, held which plan the partition sums and the stored residual belong to
 *                       (see res_pass in flaco.c)
 *   work, work16 ...... a chunk of one channel behind its history (HIST samples)
 *   c16_* ............. the key of the channel copy in c16 (see res_pass in flaco.c) */
typedef struct Flaco {
    /* set by flaco_init */
    uint8_t channels, bits, max_order, pmax, stereo, search, flags, buf16, prec, kmax, tapers, gate;
    uint8_t rate_code, bits_code, finished, ended;
    int8_t err;
    uint32_t rate, block;
    uint64_t total;
    flaco_write_fn write;
    void *user;
    /* optional, set by the caller after flaco_init: called after each frame with the number of
     * its first sample, its byte offset from the first frame, its samples and its bytes */
    void (*on_frame)(void *user, uint64_t sample, uint64_t offset, uint32_t samples,
                     uint32_t bytes);
    /* the caller's memory */
    uint64_t *sums;
    void *lpc;
    uint16_t *win;
    int32_t *res;
    void *pcm;
    uint32_t res_n, have, hashed, win_n;
    uint16_t min_block, max_block, last_block; /* (level 9) */
    uint8_t vbs;
    uint64_t gx, gw;
    void *vb;
    uint64_t win_w2;
    /* output */
    uint64_t acc, bytes;
    uint32_t fill, n, crc_from, crc;
    /* stream */
    uint64_t samples;
    uint32_t frames, min_frame, max_frame, serial, ready, held;
    FlacoMd5 md5;
    uint8_t digest[16];
    uint8_t buf[FLACO_BUF];
    int32_t work[(FLACO_LPC_ORDER < 8 ? 8 : FLACO_LPC_ORDER) + FLACO_CHUNK];
#if FLACO_NARROW
    int16_t *c16;
    uint32_t c16_frame;
    int c16_kind;
    const void *c16_src;
    uint32_t c16_n;
    int16_t work16[2][(FLACO_LPC_ORDER < 8 ? 8 : FLACO_LPC_ORDER) + FLACO_CHUNK];
#endif
} Flaco;

/* Bytes of memory the encoder needs for this configuration, besides the Flaco itself.
 * 0 if the configuration is not valid. */
size_t flaco_mem(const FlacoConfig *c);
/* Samples per block with this configuration (the level's own if it names none). 0 if not valid. */
uint32_t flaco_block_size(const FlacoConfig *c);
/* The largest frame this configuration can produce, in bytes. */
size_t flaco_max_frame(const FlacoConfig *c);

/* mem: flaco_mem(c) bytes, aligned for uint64_t. */
int flaco_init(Flaco *e, const FlacoConfig *c, void *mem, size_t mem_bytes, flaco_write_fn write,
               void *user);

/* The 34 bytes of the STREAMINFO metadata block. Before flaco_finish: frame sizes and MD5 are
 * "not known" (zero) and the length is the one given in the configuration. After: all known. */
void flaco_streaminfo(const Flaco *e, uint8_t out[34]);

/* Interleaved samples, each right-aligned in `bits` bits. Any number of frames per call.
 * Returns frames taken (all of them) or a negative error. */
long flaco_encode(Flaco *e, const int32_t *pcm, size_t frames);
long flaco_encode_s16(Flaco *e, const int16_t *pcm, size_t frames); /* bits <= 16 only */
/* The same from bytes: each sample little-endian in (bits + 7) / 8 bytes, sign-extended to fill
 * them, as a WAVE file holds 16-, 24- and 32-bit audio. The quickest way in for anything wider
 * than 16 bits (and for 16 bits on a big-endian machine). */
long flaco_encode_pcm(Flaco *e, const void *bytes, size_t frames);

/* One whole block straight from the caller's buffer (nothing is copied): n must be the block
 * size, except for the last block of the stream, which may be shorter. Not to be mixed with
 * flaco_encode in one stream. */
int flaco_block(Flaco *e, const int32_t *pcm, uint32_t n);
int flaco_block_s16(Flaco *e, const int16_t *pcm, uint32_t n);

/* End of the stream: writes what is still held. Returns 0 or a negative error. */
int flaco_finish(Flaco *e);

/* ---- For encoding on several threads (src/flaco_mt.c does it with these; nothing here starts
 * a thread). FLAC's blocks do not depend on one another, so several encoders can each code some
 * of a stream's blocks, in any order, and the frames written one after the other in the
 * stream's order are byte for byte what one encoder writes. Each such encoder is started with
 * FLACO_NO_MD5 and is told before every block which block it is:
 *     flaco_at(w, index); flaco_block(w, pcm, n); flaco_flush(w);
 * One more Flaco, started with the same level and block size, keeps the stream's books: it is
 * given every sample to hash, in order (flaco_hash), and every block's frames, in order
 * (flaco_account), and after flaco_finish() its flaco_streaminfo() is the stream's. ---- */
/* The next block handed over is the stream's block `index` (it begins at sample index * block
 * size). */
void flaco_at(Flaco *e, uint64_t index);
/* Codes the samples still held, if any, as a short block (which is the stream's last), and
 * hands the bytes still held to the write function: after it the block is out whole. */
int flaco_flush(Flaco *e);
/* Samples for the MD5 only. All of a stream's samples, in order, in any of the three forms
 * (which are those of flaco_encode, flaco_encode_s16 and flaco_encode_pcm). */
void flaco_hash(Flaco *e, const int32_t *pcm, size_t frames);
void flaco_hash_s16(Flaco *e, const int16_t *pcm, size_t frames);
void flaco_hash_pcm(Flaco *e, const void *bytes, size_t frames);
/* A block of `block` samples was coded elsewhere as `frames` frames (one, or several at levels
 * 9 and 10) of these samples and bytes each. In stream order. */
int flaco_account(Flaco *e, uint32_t block, const uint32_t *samples, const uint32_t *bytes,
                  unsigned frames);

/* FLACO_VERSION of the compiled encoder (to tell it from the header's, in a shared library). */
const char *flaco_version(void);

#endif
