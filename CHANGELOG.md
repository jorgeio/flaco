# Changelog

## 0.1.0 (2026-12-08)

First public release.

### Encoder (`src/flaco.c`, `src/flaco.h`)
- FLAC encoder (RFC 9639) in C99: 1 to 8 channels, 4 to 32 bits, 1 Hz to 1,048,575 Hz.
- Levels 0 to 8 that match flac's presets, level 9 (the smallest files inside the streamable
  subset) and level 10 (smaller still, outside the subset up to 48 kHz).
- Integer arithmetic only: the same bytes on every processor, compiler and build switch.
- No allocation: the caller's memory, its size known before the first sample.
- Input as 32-bit samples, 16-bit samples or WAVE bytes; whole blocks for recorders
  (`FLACO_NO_BUFFER`); a per-frame callback for seek tables.
- Build switches for small devices (`FLACO_LPC_ORDER`, `FLACO_VARBLOCK`, `FLACO_CRC_SLICES`,
  `FLACO_CHUNK`).

### Threads (`src/flaco_mt.c`, `src/flaco_mt.h`, optional)
- The encoder on several threads (POSIX or Windows threads), in the caller's memory, writing the
  bytes of one thread.

### Decoder (`src/flacod.c`, `src/flacod.h`)
- Any FLAC stream: 1 to 8 channels, 4 to 32 bits (the 33-bit side channel included), fixed and
  variable block sizes; from memory or through a read callback.
- Seeking, frame CRC-16 and MD5 checks, a metadata callback, ID3v2 tags skipped.
- No allocation and no globals; build switches for small devices.

### The `flaco` program
- Encode WAVE or FLAC to FLAC, `-d` decode to WAVE or raw, `-t` test, `--list`.
- Tags (`-T`), pictures (`--picture`), seek table (`-S`), padding (`--padding`), `--verify`,
  threads (`-j`); FLAC to FLAC keeps tags, pictures, cue sheet and application blocks.

### Packaging
- Makefile and CMake (static and shared libraries, install, pkg-config, `find_package(flaco)`),
  examples, tests, a libFuzzer target, CI on Linux, macOS and Windows.
