# Results

How flaco compares with other encoders, and how each number was measured. The JSON files in
`results/` hold the runs themselves. Commit numbers name the development builds that were
measured, before the first public release; for each kind of measurement only the latest run is
kept.

## Real hardware: a Windows PC (2026-12-08, commit 54337a4)

`tools/winbench` on a Windows PC: Intel Core 5 320 (6 logical processors), the FLAC project's
own flac.exe 1.5.0 (64-bit). 8 tracks of 24-bit 44.1 kHz stereo (30 minutes), none of them
used for tuning. One run per encoder and track. flaco built with mingw-w64 gcc 13: the plain
build with `-O3`, the AVX2 build with `-O3 -march=x86-64-v3 -DFLACO_SPLIT=0` (the same source,
the same bytes). Size is bytes of audio frames (flac.exe run with `--no-padding
--no-seektable`); time is processor time of the process, summed over the tracks
(results/flac-enc-54337a4-x86_64-windows-core5-320-winbench-20261208T070059Z.json). Every file
was decoded by flac.exe and compared with its source: all equal.

### One thread

| Level | Size vs flac.exe | Tracks smaller | Time vs flac.exe, plain build | AVX2 build |
|:-:|:-:|:-:|:-:|:-:|
| 0 | −0.006% | 8 of 8 | 0.78 | 0.79 |
| 1 | −0.155% | 8 of 8 | 0.92 | 0.86 |
| 2 | −0.139% | 8 of 8 | 0.82 | 0.79 |
| 3 | −1.744% | 8 of 8 | 1.06 | 0.89 |
| 4 | −0.161% | 8 of 8 | 1.06 | 0.93 |
| 5 | −0.034% | 8 of 8 | 0.94 | 0.78 |
| 6 | −0.040% | 8 of 8 | 0.97 | 0.82 |
| 7 | −0.039% | 8 of 8 | 0.77 | 0.69 |
| 8 | −0.046% | 8 of 8 | 0.97 | 0.75 |

| Against `flac -8` | Size | Time, plain build | Time, AVX2 build |
|:--|:-:|:-:|:-:|
| level 9 | −0.098% | 2.16 | 1.72 |
| level 10 | −0.317% | 14.12 | 10.82 |
| `flac --lax -8 -l 32` | −0.118% | 3.61 | |

Level 10 is 0.199% smaller than `flac --lax -8 -l 32`. flac.exe decodes flaco's files in 1.01
of the time it takes for its own at levels 5 and 8.

### Several threads

`flaco -j N` against `flac.exe -j N`, time on the clock of the whole program summed over the
tracks. "x" is how many times faster than the same program on one thread; "vs flac" is flaco's
time over flac.exe's at the same number of threads. Every file made on several threads is, byte
for byte, the file made on one.

| Level | Threads | Plain build: x | vs flac | AVX2 build: x | vs flac | flac.exe: x |
|:-:|:-:|:-:|:-:|:-:|:-:|:-:|
| 0 | 6 | 1.55 | 0.83 | 1.32 | 0.88 | 1.50 |
| 2 | 2 | 1.75 | 0.77 | 1.83 | 0.69 | 1.62 |
| 2 | 4 | 1.89 | 0.72 | 1.61 | 0.79 | 1.63 |
| 2 | 6 | 1.45 | 0.96 | 1.45 | 0.89 | 1.66 |
| 5 | 2 | 1.87 | 0.90 | 1.80 | 0.80 | 1.75 |
| 5 | 4 | 2.51 | 0.80 | 1.83 | 0.95 | 2.09 |
| 5 | 6 | 1.84 | 1.07 | 1.70 | 1.00 | 2.05 |
| 8 | 2 | 1.98 | 0.93 | 1.89 | 0.77 | 1.88 |
| 8 | 4 | 2.82 | 0.91 | 2.63 | 0.77 | 2.63 |
| 8 | 6 | 3.52 | 0.89 | 2.46 | 1.01 | 3.21 |
| 9 | 6 | 3.82 | | 3.10 | | |
| 10 | 6 | 4.08 | | 4.06 | | |

The slow levels keep gaining with each thread (3.5 to 4.1 times on 6 threads at levels 8 to
10). The fast levels reach about 2 times: the MD5 of the audio is a chain that one thread at a
time works on, and reading and writing the file takes a larger share there.

## Sizes on a music library (commit 8d45a07, levels 0 to 8 unchanged since; level 8 retuned later)

72 tracks (4.4 hours; 69 of 16 bits at 44.1 and 48 kHz, 3 of 24 bits up to 192 kHz) against
flac 1.5.0 run with `--no-padding --no-seektable`. These are the tracks the levels were tuned
on (results/flac-enc-8d45a079190a-aarch64-linux-macvm-library-vs-flac150-20261208.json; sizes
do not depend on the machine).

| Level | Size vs flac 1.5.0 | Tracks smaller |
|:-:|:-:|:-:|
| 0 | −0.02% | 72 of 72 |
| 1 | −0.22% | 72 |
| 2 | −0.20% | 70 |
| 3 | −1.75% | 71 |
| 4 | −0.20% | 70 |
| 5 | −0.05% | 67 |
| 6 | −0.05% | 72 |
| 7 | −0.03% | 67 |
| 8 | −0.03% | 72 |

| Against `flac -8` | Size | Inside the streamable subset |
|:--|:-:|:-:|
| `flac -8 -e -p` | −0.09% | yes |
| **level 9** | **−0.31%** (smaller on all 72) | yes |
| FFmpeg 4.4 `-compression_level 12` | −0.05% | no |
| `flac --lax -8 -l 32` | −0.36% | no |
| **level 10** | **−0.74%** (smaller on all 72) | no (up to 48 kHz) |

On 9 CD tracks never used for tuning (61 minutes;
results/flac-enc-8d45a079190a-aarch64-linux-macvm-heldout9-20261208.json), against flac 1.5.0
at the same level: −0.02%, −0.18%, −0.18%, −1.24%, −0.20%, −0.07%, −0.06%, −0.05%, −0.06% at
levels 0 to 8; level 9 −0.26% and level 10 −0.51% against `flac -8`. Smaller on all 9 tracks
in each of those.

What was checked on every one of the 792 files (72 tracks, levels 0 to 10):
- decoded by flac 1.5.0 and compared with the source sample for sample, and `flac -t`: all
  equal;
- every frame and subframe, read with `flac -a`, against the subset's limits: none outside at
  levels 0 to 9;
- in the 16-bit files, the rule decoders use to choose 32-bit arithmetic and 4-bit Rice
  parameters: kept by every predictor and subframe at every level, as in flac's own files.

## Generated streams (commit 8d45a07)

2,200 generated streams (1 to 8 channels, 4 to 32 bits, odd rates, noise, silence, full-scale
squares, wasted bits, tiny lengths) at levels 0 to 10, each decoded by `flac -t` and by FFmpeg
and compared with the input: all equal; 200 more round trips through flaco's own decoder under
AddressSanitizer and UBSan: no fault
(results/flac-enc-8d45a079190a-x86_64-linux-20261208T025434Z.json).

## Cortex-M3, emulated (commit 8d45a07)

QEMU 8.2 (`mps2-an385`, one instruction per cycle), arm-none-eabi-gcc 13.2 `-O2`, CD stereo:
level 0 15.9 million instructions per second of audio, level 2 21.7, level 3 29.2, level 5 33.5,
level 8 149;
stack 2.2 to 2.4 KB; the bytes equal the host's
(results/flac-enc-8d45a079190a-cortex-m3-qemu-20261208T025748Z.json). The small build (no
linear prediction, 512-byte CRC table, no MD5, no residual buffer): level 0 13.7, level 2 19.7,
stack 1.7 KB (results/flac-enc-embedded-8d45a079190a-cortex-m3-qemu-20261208T0300Z.json).
These come from an emulator, not a chip.

## The decoder

Every stream the test suite makes (`make test-dec`: 1 to 8 channels, 4 to 32 bits, 8 to 192 kHz,
from flac, FFmpeg and flaco) decodes to exactly its source. Code size on a Cortex-M3 at `-Os`:
16.3 KB with every feature, 12.6 KB with the small CRC table, 9.0 KB decoding only.
