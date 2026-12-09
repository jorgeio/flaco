# flaco API reference

Two independent libraries: the encoder (`src/flaco.h`, functions `flaco_*`) and the decoder
(`src/flacod.h`, functions `flacod_*`). Neither allocates memory, keeps global state or does
any I/O of its own: the caller supplies memory and moves the bytes. Both are plain C99.

Version 0.1.1. Until 1.0 a minor version may change the interface; from 1.0 on, only a major one
does. `FLACO_VERSION` and `FLACOD_VERSION` (headers), `flaco_version()` and `flacod_version()`
(compiled libraries) give it.

Errors are negative `int`/`long` values; 0 is success.

---

## Decoder: `flacod.h`

### Types

**`Flacod`**: the whole decoder state (about 4.6 KB, of which `FLACOD_READ_BUF` is the input
buffer). Declare it static or allocate it; it is not small enough for every stack. Public fields
(read only):

| Field | Meaning |
|---|---|
| `FlacodInfo info` | the stream's format, filled by `flacod_open*` |
| `int32_t *out[c]` | after `flacod_frame()` returns n > 0: channel c's samples, `out[c][0..n)` |
| `uint64_t sample` | the stream position (per channel) of `out[c][0]`; after an error, where the bad frame said it was |
| `uint8_t frame_bits` | bits per sample of this frame (= `info.bits` for any valid stream) |

Samples are right-aligned signed integers: a 16-bit stream gives values -32768..32767 in each
`int32_t`. Channels are in FLAC's order (RFC 9639 9.1.3).

**`FlacodInfo`**: `rate` (Hz), `channels` (1..8), `bits` (4..32), `min_block`, `max_block`
(samples per channel in a frame), `min_frame`, `max_frame` (bytes; 0 if not known), `total`
(samples per channel; 0 if not known), `md5[16]` (all zero if not known), `first_frame` (byte
offset of the first frame).

**`FlacodIo`**: `read(user, buf, n)` returns up to n bytes read into buf, 0 at the end;
`seek(user, offset)` returns 0 on success (may be null: no seeking); `size` is the input's
length in bytes (0 if not known: no seeking); `user` is passed to both and to the metadata
callback.

**`flacod_meta_fn(user, type, length, at, data, n)`**: called for every metadata block,
STREAMINFO included, in pieces: `data[0..n)` are bytes `at..at+n` of the block's `length`
bytes (the 4-byte block header excluded). `type`: 0 STREAMINFO, 1 PADDING, 2 APPLICATION,
3 SEEKTABLE, 4 VORBIS_COMMENT, 5 CUESHEET, 6 PICTURE. Pieces are at most `FLACOD_READ_BUF`
bytes with callback input, whole blocks with memory input. `tools/flaco_cli.c` shows how to
read Vorbis comments and picture headers from them.

### Functions

**`int flacod_open(Flacod *d, const FlacodIo *io, unsigned flags, flacod_meta_fn meta)`**
Reads the "fLaC" marker (after an ID3v2 tag, if there is one) and all the metadata blocks.
`flags`: `FLACOD_CRC` checks every frame's CRC-16, `FLACOD_MD5` hashes the decoded audio and
compares it with STREAMINFO's at the end. The CRC-8 of each frame header is always checked.
Returns `FLACOD_OK`, `FLACOD_ERR_FORMAT` (not FLAC, damaged metadata, or more channels than
`FLACOD_MAX_CHANNELS`) or `FLACOD_ERR_ARG`.

**`int flacod_open_mem(Flacod *d, const uint8_t *data, size_t n, unsigned flags, flacod_meta_fn meta, void *user)`**
The same over a stream in memory. Nothing is copied: `data` must stay valid while decoding.

**`size_t flacod_mem(const FlacodInfo *info)`**
The bytes of sample memory the stream needs: 4 x channels x max_block (twice that for 32-bit
stereo). 0 if this build cannot decode it.

**`int flacod_start(Flacod *d, void *mem, size_t bytes)`**
Hands over the sample memory (aligned for `int64_t`; `malloc` memory is). Decoding begins at the
first frame. `FLACOD_ERR_MEM` if `bytes` is short.

**`long flacod_frame(Flacod *d)`**
Decodes the next frame. Returns its samples per channel (> 0), 0 at the end of the stream, or:

| Error | Meaning | What to do |
|---|---|---|
| `FLACOD_ERR_FRAME` | a damaged frame (or a false sync code) | call again: decoding goes on at the next frame; `d->sample` of that frame tells how much was lost |
| `FLACOD_ERR_CRC` | (`FLACOD_CRC`) the frame's CRC-16 is wrong | the same |
| `FLACOD_ERR_MD5` | (`FLACOD_MD5`) at the end: the audio does not hash to STREAMINFO's MD5 | once; the next call returns 0 |
| `FLACOD_ERR_ARG` | `flacod_start` was not called | |

**`int flacod_seek(Flacod *d, uint64_t sample)`**
Moves to a sample (per channel, from 0): the next `flacod_frame()` returns samples from exactly
there. Needs memory input, or `io.seek` and `io.size`. It halves the input on frame headers, then
decodes forward from the frame found (at most about 8 KB of input). Turns the MD5 check off
for the rest of the stream. `FLACOD_ERR_IO` without seekable input, `FLACOD_ERR_ARG` past the
end.

**`const char *flacod_version(void)`**: "0.1.1".

### Build switches

See the table in [DECODER.md](DECODER.md#build-switches). Switches that change the size of a
`Flacod` (`FLACOD_MAX_CHANNELS`, `FLACOD_READ_BUF`, `FLACOD_CHECKS`, `FLACOD_CACHE_BITS`) must be
the same where the library is compiled and where `flacod.h` is included.

### Threads

A `Flacod` is used by one thread at a time; different `Flacod`s are independent. The library
has no global state (its only statics are constant tables).

---

## Encoder: `flaco.h`

### Types

**`FlacoConfig`**: `channels` (1..8), `bits` (4..32), `rate` (1..1048575 Hz), `total` (samples
per channel if known beforehand, else 0), `level` (0..8 as flac's presets; 9 the smallest
inside the streamable subset; 10 smaller still, outside it), `block` (samples per block,
16..65535; 0 for the level's own), `flags`:

| Flag | Effect |
|---|---|
| `FLACO_NO_MD5` | no MD5 of the audio in STREAMINFO (all zero, "not known") |
| `FLACO_NO_BUFFER` | no block buffer: the caller hands over whole blocks with `flaco_block*` |
| `FLACO_NO_RESIDUAL` | no block-long residual buffer: less memory, slower at levels with linear prediction, same bytes |

**`Flaco`**: the encoder's state. `on_frame` (optional, set after `flaco_init`) is called after
each frame with its first sample, its byte offset from the first frame, its samples and bytes:
what a seek table needs.

**`flaco_write_fn(user, data, n)`**: receives the encoded bytes; returns 0, or nonzero to stop
with `FLACO_ERR_IO`.

### Functions

**`size_t flaco_mem(const FlacoConfig *c)`**: bytes of working memory for this configuration (0
if it is not valid). **`size_t flaco_max_frame(const FlacoConfig *c)`**: the largest frame it can
write.

**`int flaco_init(Flaco *e, const FlacoConfig *c, void *mem, size_t mem_bytes, flaco_write_fn write, void *user)`**

**`void flaco_streaminfo(const Flaco *e, uint8_t out[34])`**: the STREAMINFO block's 34 bytes.
Before `flaco_finish` the frame sizes and MD5 are "not known" and the length is the configured
one; after it, all are known. The caller writes "fLaC", the block header and these bytes before
the first frame, and patches them at the end if the output can be rewritten (see
`examples/encode_simple.c`).

**`long flaco_encode(Flaco *e, const int32_t *pcm, size_t frames)`**,
**`long flaco_encode_s16(Flaco *e, const int16_t *pcm, size_t frames)`**: interleaved samples,
right-aligned in `bits` bits (the 16-bit form for `bits` <= 16). Any number of frames per call.
Returns the frames taken or a negative error.

**`long flaco_encode_pcm(Flaco *e, const void *bytes, size_t frames)`**: the same from bytes as
a WAVE file holds them: each sample little-endian in (`bits` + 7) / 8 bytes, sign-extended to
fill them. The quickest way in for 24-bit audio, and for 16-bit audio on a big-endian machine:
the MD5 is taken straight from the caller's bytes. All three can be mixed within one stream.

**`int flaco_block(Flaco *e, const int32_t *pcm, uint32_t n)`**,
**`int flaco_block_s16(Flaco *e, const int16_t *pcm, uint32_t n)`**: one whole block straight
from the caller's buffer (with `FLACO_NO_BUFFER`); `n` is the block size except for the last.

**`int flaco_finish(Flaco *e)`**: writes what is held; 0 or a negative error.

**`const char *flaco_version(void)`**: "0.1.1", the `FLACO_VERSION` the library was compiled
from.

**`FLACO_VENDOR_STRING`**: "flaco 0.1.1", the vendor string for the VORBIS_COMMENT block
(RFC 9639 8.6). The library writes no metadata blocks; a caller that writes the metadata itself
should put a VORBIS_COMMENT block with this vendor string in every file, as the `flaco` program
and `examples/encode_simple.c` do, so that a file tells which encoder (and version) wrote it.

Errors: `FLACO_ERR_ARG`, `FLACO_ERR_IO`, `FLACO_ERR_MEM`, `FLACO_ERR_STATE`, `FLACO_ERR_RANGE`.

**`uint32_t flaco_block_size(const FlacoConfig *c)`**: samples per block with this configuration
(the level's own if `block` is 0); 0 if it is not valid.

### Blocks out of order

FLAC's blocks do not depend on one another, so several encoders can each code some of a
stream's blocks, in any order, and the frames put one after the other in the stream's order
are byte for byte what one encoder writes. These functions are what that takes. They start no
thread and take no lock; `flaco_mt.c` is built from them, and a program with its own thread
pool can use them directly.

Each coding encoder is started with `FLACO_NO_MD5` and does, per block:
`flaco_at(w, index); flaco_block(w, pcm, n); flaco_flush(w);`. One more `Flaco`, started with
the same level and block size, keeps the stream's books: it is given every sample to hash, in
order, and every block's frames, in order, and after `flaco_finish()` its `flaco_streaminfo()`
is the stream's.

**`void flaco_at(Flaco *e, uint64_t index)`**: the next block handed over is the stream's block
`index` (it begins at sample `index` times the block size).

**`int flaco_flush(Flaco *e)`**: codes the samples still held, if any, as a short block (the
stream's last), and hands the bytes still held to the write function: after it the block is
out whole.

**`void flaco_hash(Flaco *e, const int32_t *pcm, size_t frames)`**, **`flaco_hash_s16`**,
**`flaco_hash_pcm`**: samples for the MD5 only, in the three forms `flaco_encode*` take. All of
a stream's samples, in order.

**`int flaco_account(Flaco *e, uint32_t block, const uint32_t *samples, const uint32_t *bytes, unsigned frames)`**:
a block of `block` samples was coded elsewhere as `frames` frames of these samples and bytes
each (one frame, or up to `FLACO_MAX_CUTS` at levels 9 and 10; an encoder's `on_frame` reports
them). In stream order. Calls `on_frame` of `e` for each.

## Encoder on several threads: `flaco_mt.h`

Optional: `src/flaco_mt.c` with `src/flaco.c`, and the system's threads (POSIX or Windows).
The bytes written are those `flaco.c` writes on one thread, for every level, block size and
number of threads. The write function and `on_frame` are only ever called on the thread that
calls `flaco_mt_encode*` and `flaco_mt_finish`, in the stream's order. One `FlacoMt` is used
from one thread at a time.

**`unsigned flaco_mt_cpus(void)`**: processors the program can run on at once (1 if that
cannot be told).

**`size_t flaco_mt_mem(const FlacoConfig *c, unsigned threads)`**: bytes of memory for this
configuration on this many threads, 1 to `FLACO_MT_MAX_THREADS` (256); 0 if either is not
valid. `threads` counts the calling thread, which codes blocks too: with 4, three threads are
started. For stereo CD audio at level 8 on 4 threads: about 500 KB (0.9 MB for 24-bit).

**`int flaco_mt_init(FlacoMt **m, const FlacoConfig *c, unsigned threads, void *mem, size_t mem_bytes, flaco_write_fn write, void *user)`**:
starts the threads. `mem` holds everything, `*m` too, and needs no alignment. Returns 0 or a
negative error (`FLACO_ERR_STATE` if a thread could not be started). After a 0,
`flaco_mt_finish()` has to be called whatever happens in between: it ends the threads.

**`void flaco_mt_on_frame(FlacoMt *m, on_frame)`**: as `Flaco`'s `on_frame`, called with the
write function's `user`.

**`void flaco_mt_streaminfo(const FlacoMt *m, uint8_t out[34])`**: as `flaco_streaminfo`.

**`long flaco_mt_encode(FlacoMt *m, const int32_t *pcm, size_t frames)`**,
**`flaco_mt_encode_s16`**, **`flaco_mt_encode_pcm`**: as the three of `flaco.h`. The samples are
copied before the call returns. A stream is fed through one of the three throughout
(`FLACO_ERR_STATE` otherwise).

**`int flaco_mt_finish(FlacoMt *m)`**: codes and writes what is left and ends the threads. 0 or
a negative error; after an error earlier on, that error.

---

## Building and linking

```
cmake -S . -B build && cmake --build build && ctest --test-dir build
cmake --install build --prefix /usr/local         # libflaco, libflacod, headers, programs,
                                                  # pkg-config files, CMake package
```

Then `pkg-config --cflags --libs flacod`, or in CMake `find_package(flaco)` and
`target_link_libraries(app PRIVATE flaco::flacod)` (or `flaco::flaco` for the encoder;
`flaco::flacod_shared` with `-DFLACO_BUILD_SHARED=ON`). Or skip all of it: add `src/flacod.c`
(and/or `src/flaco.c`) to your own build with the switches you want.
