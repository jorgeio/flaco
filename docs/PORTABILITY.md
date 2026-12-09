# Portability: what the code assumes

flaco and flacod are written in C99 (C11 and later compile them unchanged) with integer arithmetic
only. This page states what they assume of the C implementation, so that a port can check it
and a reviewer can tell a deliberate idiom from a slip. None of it is changed silently: a
change to any of these assumptions is a change of its own, with a reproducer and tests (see
docs/DEFERRED.md).

## The language and the library

- C99: `<stdint.h>` exact-width types (`int16_t`, `int32_t`, `int64_t`, `uint64_t`, `uintptr_t`),
  `<stddef.h>`, `<string.h>` (`memcpy`, `memset`, `memcmp`), `restrict`, `inline`, declarations
  in `for`. `flacod.h` also uses `<stdbool.h>`.
- No floating point anywhere in the libraries, no `malloc`, no global state that changes (the
  only statics are constant tables). The `flaco` program uses `stdio`, `malloc` and, on Windows,
  the Win32 API.
- 64-bit integer arithmetic is needed on every machine; on 32-bit ones the compiler provides it
  (Cortex-M3: GCC's library routines; checked in CI with `arm-none-eabi-gcc`).
- Checked compilers: GCC, Clang, MSVC, MinGW-w64, tcc, `arm-none-eabi-gcc`; big-endian PowerPC
  under qemu writes the same bytes (CI job `portability`).

## Implementation-defined behaviour the code relies on

Every compiler flaco has been built with behaves as below; C99 leaves these to the
implementation (C23 fixes the first two).

1. **Two's complement** signed integers, with no padding bits.
2. **Conversion of an out-of-range value to a signed type wraps** modulo 2^N. The code computes
   in unsigned types where a sum could leave the signed range and converts back, for example
   `(int32_t)((uint32_t)a - (uint32_t)b)` and `(int32_t)((uint32_t)a[i] << (15 - sh))`.
3. **`>>` of a negative signed value is arithmetic** (shifts copies of the sign bit in), so
   `x >> 31` is 0 or -1 and `x >> sh` rounds toward minus infinity. Used throughout: folding
   residuals (`(r << 1) ^ (r >> 31)`), splitting samples into halves (`x >> 12`), scaling
   (`>> sh`), the mid channel (`(l + r) >> 1`), and in the predictor sums.
4. `uintptr_t` exists; `UINTPTR_MAX > 0xFFFFFFFF` is taken to mean a 64-bit machine (it picks
   defaults such as `FLACO_NARROW`, `FLACOD_CACHE_BITS`; the output does not depend on it).

## Undefined behaviour the code avoids

- No signed overflow: wherever a sum or product could pass the type's range, the code works in
  unsigned arithmetic, in a wider type, or proves the bound first (below). The interface tests
  and the decoder checks run under UBSan with `-fno-sanitize-recover`.
- No shift by the type's width or more, and left shifts of values that can be negative are
  written on the unsigned type.
- No access outside an array: the decoder reads past the end of its input only as counted zero
  bytes (`past_end`), and checks the lengths and counts it reads against the frame's limits
  and its memory before using them. (UBSan and ASan check the paths the tests reach, including
  29,376 damaged files in the 0.1.0 torture run; they cannot prove the paths they do not reach.)

## Accumulator widths and why they hold

| Where | Width | Why it cannot overflow |
|---|---|---|
| First look, `stat_narrow` | 32-bit sums | at most `lim` samples per partial sum, `lim` chosen from the bit depth (frames of 26 bits or fewer) |
| First look, `stat_wide` | 64-bit | sources of 27 to 32 bits |
| Partition sums `e->sums` | 64-bit | at most 65535 folded residuals below 2^32 each |
| Residual, `res_lpc32`, `res_lpc16` | 32-bit sums | `lpc_arith`: taps' magnitudes times the peak below 2^30 |
| Residual, `res_split` | two 32-bit sums of 16-bit halves | `lpc_arith` (`n16 == 2`) bounds both |
| Residual, `res_lpc64`, `res_wide` | 64-bit | `res_wide` also checks each residual fits 32 bits (`wide == 2`) |
| Autocorrelation, `acn` | 64-bit, modulo 2^64 | samples scaled so no lag's sum passes 2^61; the bias of the 64-bit path cancels exactly modulo 2^64 |
| `levinson` | 64-bit, 128-bit inner sums | 62 fraction bits for reflection coefficients; stops before a value leaves its range |
| Coefficients | `CF` = 52 fraction bits, then `prec` <= 15 bits | `quantise` clamps and carries the rounding error |
| Decoder predictor | 32-bit where the coefficients allow it (`lpc_wide`), else 64-bit | the encoder-side rule: subframe bits + precision + log2(order) <= 32 |
| Decoder side channel | 33 bits in `int64_t` | 32-bit stereo only |

## Byte order, alignment, sizes

- Output bytes never depend on the machine's byte order: samples are read as integers
  (`flaco_encode`, `flaco_encode_s16`) or byte by byte (`flaco_encode_pcm`), and the bit writer
  emits bytes.
- The caller's memory must be aligned for `uint64_t` (encoder) or `int64_t` (decoder). Inside it
  every part starts on a multiple of 8 bytes.
- `int` is at least 32 bits (it holds sample counts up to 65535 and bit counts).

## Build switches that must match

Switches that change the size or layout of a `Flaco` or a `Flacod` (`FLACO_LPC_ORDER`,
`FLACO_CHUNK`, `FLACO_BUF`, `FLACO_NARROW`; `FLACOD_MAX_CHANNELS`, `FLACOD_READ_BUF`,
`FLACOD_CHECKS`, `FLACOD_CACHE_BITS`, `FLACOD_SEEK`) must be the same in the library and in the
code that uses it. The CMake libraries are built with every switch at its default; to change
one, compile the sources into the program.

## The program on each system

- Windows: file names and the command line are UTF-16; `tools/flaco_cli.c` converts them to
  UTF-8 at the edge (WTF-8 for unpaired surrogates) and opens files with the wide functions.
- Elsewhere: file names are passed through as bytes. Tags given with `-T` must be UTF-8 (RFC 9639
  8.6), so the terminal's encoding should be UTF-8.
