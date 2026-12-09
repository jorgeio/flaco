# Source map

Where things are in flaco, and what to read first. Function names are the stable references:
search for them (`grep -n "^static.*res_pass" src/flaco.c`). Each source file also opens with a
map and a glossary of its own.

| File | What |
|---|---|
| `src/flaco.h` | Encoder interface: build switches, `FlacoConfig`, `Flaco`, the functions |
| `src/flaco.c` | Encoder (one file, no dependencies but `<string.h>`) |
| `src/flaco_mt.h`, `src/flaco_mt.c` | Optional: the encoder on several threads |
| `src/flacod.h`, `src/flacod.c` | Decoder (takes no part in encoding; can be used alone) |
| `tools/flaco_cli.c` | The `flaco` program: WAVE/FLAC in and out, metadata, file names |
| `tests/` | Interface tests (`make test`, `make test-mt`), decoder checks (`make test-dec`) |
| `tools/gate/` | Checks for readability changes: same machine code, same tokens |
| `tools/release/` | Scripts of the release workflow (`.github/workflows/release.yml`) |
| `cmake/` | CMake package files and the ctest scripts (round trip, file names) |

## Encoder: `src/flaco.c`

The order of the file, and the functions to start from:

| Section | Functions | What it does |
|---|---|---|
| Level table | `levels[]` | What each level 0..10 turns on (one row per level, legend above it) |
| Small helpers | `bitlen32/64`, `isqrt32/64`, `div62`, `mulsh`, `mul128` | Exact integer helpers for the fixed-point maths |
| MD5 | `md5_pcm`, `md5_finish` | STREAMINFO's signature of the audio (RFC 9639 8.2) |
| Bits out, CRC-16 | `put`, `put_s`, `put_rice`, `crc_pending`, `out_flush` | The bit writer and the frame CRC; output gathered in `FLACO_BUF` bytes |
| Samples of a channel | `fetch`, `fetch16` | Left, right, mid or side, `FLACO_CHUNK` samples at a time |
| First look | `collect`, `stat_narrow`, `stat_wide` | One pass: the fixed predictors' sums, wasted bits, constant, peak (`Stat`) |
| Rice partitions | `rice_est`, `choose_part`, `part_sum` | Rice parameters and the partition order from partition sums, without rescanning |
| Residuals | `res_fixed`, `res_lpc16/32/64`, `res_split`, `res_wide`, **`res_pass`** | Residual kernels; `res_pass` is the fused pass: sum, write, count or peek |
| Linear prediction | `autocorr`, `acn`, `levinson`, `quantise`, `lpc_solve`, `try_lpc`, **`plan_lpc`** | Correlation under a taper, fixed-point Levinson-Durbin, estimates, candidates |
| One channel | **`plan`**, **`refine`** | Constant, fixed, linear prediction or verbatim; the extra tapers of levels 6+ |
| Writing | `write_sub`, `frame_header`, **`frame`**, `frame_end` | Subframes, the stereo choice (four kinds from three correlations), frames |
| Varying block size | `vb_search`, `vb_block` | Levels 9 and 10: blocks cut in halves where that is smaller |
| Interface | `setup`, `flaco_mem`, `flaco_init`, `flaco_encode*`, `flaco_block*`, `flaco_finish` | Configuration, the caller's memory, feeding |
| Out of order | `flaco_at`, `flaco_flush`, `flaco_hash*`, `flaco_account` | What `flaco_mt.c` builds on |

A block's way through: `encode_block` → `frame` → for each channel (or for the four kinds of a
stereo pair) `collect` → `plan` → `refine` → `write_sub` → `res_pass(PASS_WRITE)`.

The hot paths, and what each must keep (see docs/DEFERRED.md before changing any of them):

- **`res_pass`**: one fused pass per plan over the block, chunk by chunk. Its comment lists
  inputs, outputs, state (`serial`, `ready`, `held`), invariants and cost. `PASS_PEEK` must not
  store a residual: the one in memory belongs to the plan still held.
- **The channel copy** (`c16`, keys `C16_HALVES`, `C16_WHOLE`): the key is the frame number,
  the kind plus the form, the source address and the length. Kinds are below `0x100`, so the
  forms never share a key; a collision once corrupted quiet 24-bit audio.
- **`rice_est`, `choose_part`**: parameters and partition order from the hierarchical sums; no
  exhaustive search, no rescan.
- **`lpc_solve`, `plan_lpc`, `try_lpc`, `quantise`**: candidates ranked by estimated bits (ties to
  the lower order), adaptive coefficient precision, carried rounding error.
- **`levinson`**: 62-bit reflection coefficients, 128-bit intermediate sums, stops where the
  numbers stop making sense.
- **`refine`**: half and third tapers, gates and early exits per level.
- **Stereo in `frame`**: mid's correlation from left, right and side, with the rounding-noise
  term for the mid channel.
- **`FLACO_NARROW`, `FLACO_SPLIT` paths**: 16-bit, split and 64-bit kernels chosen per predictor
  by `lpc_arith`.

The caller's memory is laid out by `setup` (its comment lists the parts in order); `flaco_mem`
is their sum and is known from the configuration alone.

## Decoder: `src/flacod.c`

| Section | Functions | What it does |
|---|---|---|
| Compiler hints | `FLACOD_CC`, `COLD`, `SCALAR`, `clz32/64` | Optional built-ins; none with `FLACOD_PLAIN_C` |
| CRC-16 and MD5 | `crc16_run`, `crc_feed`, `md5_frame` | Frame and stream checks (`FLACOD_CHECKS`) |
| Bit reader | `refill`, `fill`, `get`, `get_long`, `unary`, `align`, `past_end` | A 32- or 64-bit cache over the input; zero bytes past the end, counted |
| Rice codes | `rice_run`, `residual` | One partition at a time (9.2.7) |
| Prediction | `fixed_restore`, `restore`, `LPC_LOOP` | Samples back from the residual |
| Fused | `residual_pred`, `fused_none`, `fused_fixed` | Residual and prediction in one loop (`FLACOD_FUSED`) |
| Subframes | `subframe` | Constant, verbatim, fixed, linear prediction |
| Frames | `header_at`, `frame`, `decorrelate` | Header and CRC-8, channels, stereo decorrelation |
| Stream | `flacod_frame`, `flacod_mem`, `flacod_start` | The interface; MD5 at the end |
| Metadata | `open_common`, `flacod_open`, `flacod_open_mem` | `fLaC`, ID3v2 skipped, the blocks |
| Seeking | `find_header`, `flacod_seek` | Bisection over frame headers (`FLACOD_SEEK`) |

Damaged input: a frame that does not add up is dropped (`FLACOD_ERR_FRAME`, `FLACOD_ERR_CRC`)
and the next call goes on from the next sync code. docs/DECODER.md has the decoder's own notes.

## Threads: `src/flaco_mt.c`

`feed` and `hand_over` put blocks into a ring of jobs; `take` and `run` choose and do a piece of
work under one lock; `code` encodes a job with a `Flaco` of the thread's own, told its block
number by `flaco_at`; `hash` runs the stream's MD5, in order, one thread at a time; `turn` is the
calling thread's part: write finished blocks in order, help, wait. The file's opening comment
states the invariants. The bytes are those of one thread (`make test-mt` checks it under ASan
and TSan).

## The program: `tools/flaco_cli.c`

| Section | What |
|---|---|
| File names and the console | UTF-8 inside; on Windows UTF-16 command line, `_wfopen`, `MoveFileExW`, `\\?\` long paths, `WriteConsoleW`; wildcards expanded on Windows |
| FLAC input | `flac_open`, `on_meta`: the decoder, metadata kept whole for `--list` and re-encoding |
| WAVE in and out | `wav_open`, `wav_header` |
| `-d`, `-t`, `--list` | `do_decode`, `do_list` |
| Encoding | `encode`: metadata (`comment_block` with the vendor string, `picture_block`, seek table, padding), then the samples |
| Command line | `run`, and `main` (on Windows: the UTF-16 command line) |

## See also

- docs/API.md: the interfaces in full.
- docs/PORTABILITY.md: what the code assumes of the C implementation.
- docs/DEFERRED.md: proposed changes that need evidence first.
- docs/VERIFICATION.md: how 0.1.1 was checked against 0.1.0.
