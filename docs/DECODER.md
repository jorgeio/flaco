# flaco decoder

A FLAC decoder in plain C, written from RFC 9639. It ships beside the flaco encoder and shares
nothing with it: `src/flacod.c` and `src/flacod.h` can be taken alone.

- Plain C99, integer arithmetic only. No assembly, no intrinsics, no per-processor code paths.
  With GCC, clang or MSVC it uses their count-leading-zeros and a few inlining hints;
  `FLACOD_PLAIN_C` builds without any of them.
- No malloc and no global state: the caller supplies the decoder and its sample memory, whose
  size is known from the stream's STREAMINFO before the first frame. Any number of streams at once.
- The whole format: 1 to 8 channels, 4 to 32 bits (32-bit stereo with its 33-bit side channel),
  fixed and variable block sizes, every sample-rate and block-size code, predictor orders to 32.
- Frame CRC-16 and the audio's MD5 checked on request; the frame header's CRC-8 always.
- Metadata blocks (Vorbis comments, pictures, seek table, cue sheet, application, padding)
  handed to a callback; an ID3v2 tag in front of the stream is skipped.
- Seeking to any sample; a damaged frame is skipped and decoding goes on at the next.

## Use

```c
Flacod d;                                        /* ~4.5 KB with the default input buffer */
FlacodIo io = { read, seek, size, user };        /* or flacod_open_mem(&d, bytes, n, flags, on_meta, user) */
flacod_open(&d, &io, FLACOD_CRC | FLACOD_MD5, on_meta);   /* reads the metadata into d.info */
size_t need = flacod_mem(&d.info);               /* 4 * channels * max_block bytes */
flacod_start(&d, mem, need);
for (long n; (n = flacod_frame(&d)) != 0; ) {
    if (n < 0) continue;                         /* FLACOD_ERR_FRAME / _CRC: that frame lost; _MD5 at the end */
    /* d.out[c][0..n): channel c's samples, right-aligned in d.frame_bits bits;
       d.sample: the number of the first */
}
flacod_seek(&d, sample);                         /* the next frame starts exactly there */
```

Channel order is FLAC's (RFC 9639 section 9.1.3): for 5.1, front left, front right, centre,
LFE, back left, back right.

`flacod_frame()` returns the samples of one frame per channel, 0 at the end of the stream, or a
negative error: `FLACOD_ERR_FRAME` or `FLACOD_ERR_CRC` for a lost frame (call again to go on;
`d.sample` then tells where the next one starts), `FLACOD_ERR_MD5` once at the end when the
decoded audio does not hash to the STREAMINFO's MD5, `FLACOD_ERR_IO`.

## Building

`cmake -S . -B build && cmake --build build` builds both libraries (static; shared too with
`-DFLACO_BUILD_SHARED=ON`), both programs and the examples; `ctest --test-dir build` runs the
round-trip tests; `cmake --install build` installs headers, libraries, programs, pkg-config
files and a CMake package (`find_package(flaco)`, target `flaco::flacod`). Or compile
`src/flacod.c` into your own program. Full reference: [API.md](API.md). Examples:
`examples/decode_simple.c`, `examples/decode_small.c` (a microcontroller-style player: static
memory, stereo, 16-bit out), `examples/encode_simple.c`.

## The program

The `flaco` program (see the README) decodes with this decoder:

```
flaco -d [--raw] [--skip N] [--until N] [--no-md5] [--no-crc] [-f] [-s] IN.flac [OUT.wav|-]
flaco -t IN.flac...        test: decode, check every frame's CRC-16 and the MD5, write nothing
flaco --list IN.flac...    the stream's format and its metadata
```

WAVE output uses WAVE_FORMAT_EXTENSIBLE (with the channel mask for FLAC's order) for more than
two channels, more than 16 bits, or sizes that are not whole bytes, as flac does.

## Build switches

All optional; the defaults are the fast build for the machine.

| Switch | Default | What it does |
|---|---|---|
| `FLACOD_CACHE_BITS` | size of a pointer (64 or 32) | the bit cache's size |
| `FLACOD_FUSED` | 1 with the 64-bit cache | residual decoding and prediction in one loop: fastest on 64-bit out-of-order processors. 0: two small passes, about half the code |
| `FLACOD_LPC_UNROLL` | 12 | the highest predictor order with a loop of its own (what the usual encoder presets write); 0 is the smallest code, a little slower |
| `FLACOD_PLAIN_C` | off | no compiler built-ins or attributes at all (a C count-leading-zeros; on a Cortex-M3 about 2x slower) |
| `FLACOD_MAX_CHANNELS` | 8 | 1 to 8: the size of a `Flacod` |
| `FLACOD_READ_BUF` | 4096 | bytes of input buffered for a read callback (64 or more) |
| `FLACOD_CHECKS` | 1 | 0 leaves out the CRC-16 and MD5 code (the flags are then ignored) |
| `FLACOD_CRC_SLICES` | 8 | CRC-16 eight bytes a step with 4 KB of tables; 1: one table of 512 bytes |
| `FLACOD_SEEK` | 1 | 0 leaves out seeking |

A small build for a microcontroller: `-Os -DFLACOD_CRC_SLICES=1` (or `-DFLACOD_CHECKS=0
-DFLACOD_SEEK=0` for decoding alone) and `-DFLACOD_MAX_CHANNELS=2` for stereo players.
`make sizes-dec` prints the code size of each choice.

## Tests

`make test-dec` makes WAVE files of 1 to 8 channels, 4 to 32 bits and 8 to 192 kHz, encodes them
with flac, FFmpeg and flaco (all levels that change the stream's shape, including variable
block sizes and order-32 predictors), and checks that every file decodes to exactly its source.
Each file then goes through the interface test under AddressSanitizer and UBSan, in the 64-bit
build and in the small 32-bit one: input in random pieces of 1 byte and up, 42 seeks to random
samples, and 300 damaged copies (changed bytes, cut short, bytes dropped), which must end
without a fault and with every change noticed.
