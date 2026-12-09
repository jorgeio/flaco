# Changelog

## 0.1.1 (2026-12-09)

The encoded audio is the same as 0.1.0's, byte for byte, at every level and with every build
switch.

### The `flaco` program
- Every file it writes carries a Vorbis comment block whose vendor string is `flaco 0.1.1`
  (`FLACO_VENDOR_STRING` in `flaco.h`), also when there are no tags; re-encoding a FLAC file
  replaces the old vendor string and keeps the tags.
- Windows: arguments are read as UTF-16 and every file is opened with the wide-character
  calls, so file names in any language work, whatever the system code page. Paths longer than
  260 characters work (the `\\?\` prefix, local and network paths). Wildcards are expanded by
  the program (`flaco *.wav` in `cmd.exe` and PowerShell). Names print correctly in the console.
- Replacing a file in place (the same name for input and output) is one step on every system
  (`MoveFileExW` on Windows, `rename` elsewhere); the old file is no longer removed first.
- `-T` refuses a tag name that FLAC does not allow and a value that is not UTF-8; a damaged
  Vorbis comment block in a FLAC input is reported instead of copied.

### Library
- `FLACO_VENDOR_STRING` in `flaco.h`; `examples/encode_simple.c` writes it.
- No change to the interface, the structures, the memory needed or the output.

### Source
- Formatted with clang-format (`.clang-format`): four spaces, 100 columns, braces on every
  block. Internal names made clearer (`pl` to `subplan`, `lm` to `lpc_workspace`, `pmax` to
  `max_partition_order` where it is not the public `Flaco.pmax`). Each source file opens with a
  map, a glossary and its invariants.
- New: `docs/SOURCE-MAP.md`, `docs/PORTABILITY.md`, `docs/VERIFICATION.md`, `docs/DEFERRED.md`.
- The machine code of 141 builds (GCC, Clang, ARM Cortex-M3, MinGW; `-O2`, `-O3`, `-Os`; every
  build switch) is identical before and after these changes: `tools/gate/`.

### Releases
- Ready-made programs for Windows (x64, x64 with AVX2, x86, ARM64), macOS (one universal
  program for Apple silicon and Intel) and Linux (static: x64, x64 with AVX2, ARM64, ARMv7,
  RISC-V), built and tested by `.github/workflows/release.yml`, with SHA-256 checksums.
- A test of non-ASCII and long file names in `ctest` (`unicode_names`).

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
