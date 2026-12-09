<h1 align="center">flaco</h1>

<p align="center">
  <b>A lean FLAC encoder in plain C, and a decoder to go with it.</b><br>
  <sub><i>flaco</i>: Spanish for skinny.</sub>
</p>

<p align="center">
  <code>C99</code> · <code>integer only</code> · <code>no malloc</code> · <code>no dependencies</code> · <code>MIT</code>
</p>

---

flaco turns PCM audio into FLAC ([RFC 9639](https://www.rfc-editor.org/rfc/rfc9639)) and back.
The encoder is one C file of 2,000 lines that builds unchanged for a desktop and for a
microcontroller, written from the specification alone. Its [decoder](#decoder), flacod, is a
second file that can be taken on its own. One program, `flaco`, does both.

Project page: [jorge.io/flaco](https://jorge.io/flaco)

- **Smaller files than `flac`, written faster.** At each of flac's nine presets, flaco's files
  are smaller. On a real PC the AVX2 build takes 7 to 31% less processor
  time than flac.exe at every level, and the plain build up to 23% less
  ([numbers](#numbers) below).
- **Two levels past `-8`.** Level 9 writes the smallest files that stay inside FLAC's streamable
  subset. Level 10 leaves the subset where that is smaller still.
- **The same bytes everywhere.** Integer arithmetic only: one input gives one file on every
  processor, compiler and build flag. Checked between x86-64, ARM64, big-endian PowerPC,
  Windows builds and a Cortex-M3.
- **No allocation.** The caller hands over the memory, and how much is known before the first
  sample: from 1.2 KB for a recorder on a microcontroller to 52 KB at level 8 on CD audio.
- **Nothing but C.** No assembly, no intrinsics, no per-processor code paths, no libraries.
- **Threads if you want them.** The encoder itself starts none. An optional second file puts
  its blocks on several threads and writes, byte for byte, the file one thread writes
  ([Threads](#threads) below).

## Quick start

```sh
make                                   # build/flaco; or: cmake -S . -B build && cmake --build build
build/flaco -8 song.wav                # song.flac, levels -0 to -10, default -5
build/flaco -8 -j 4 song.wav           # the same file, on 4 threads
build/flaco -d song.flac               # song.wav
build/flaco -t *.flac                  # check every frame's CRC and the MD5 of the audio
```

## Ready-made programs

Each release on GitHub carries the `flaco` program built for:

| File | For |
|---|---|
| `flaco-VERSION-windows-x64.zip` | Windows 10 and 11 on any 64-bit Intel or AMD processor |
| `flaco-VERSION-windows-x64-avx2.zip` | the same, faster, for processors with AVX2 (Intel since 2013, AMD since 2015) |
| `flaco-VERSION-windows-x86.zip` | 32-bit Windows |
| `flaco-VERSION-windows-arm64.zip` | Windows on ARM |
| `flaco-VERSION-macos-universal.tar.gz` | macOS 10.13 or later, Apple silicon and Intel in one program |
| `flaco-VERSION-linux-x64.tar.gz`, `-linux-x64-avx2` | Linux on 64-bit Intel or AMD; static, so any distribution |
| `flaco-VERSION-linux-arm64.tar.gz`, `-linux-armv7` | Linux on 64-bit and 32-bit ARM (Raspberry Pi and the like); static |
| `flaco-VERSION-linux-riscv64.tar.gz` | Linux on RISC-V; static |
| `flaco-VERSION.tar.gz` | the source |

Every build writes the same bytes for the same input and level; the release workflow checks it
by encoding one signal at four levels in each build and comparing them. `SHA256SUMS.txt` lists
the checksum of every file. The programs are not signed: on macOS, clear the quarantine flag
(`xattr -d com.apple.quarantine flaco`) or allow it in System Settings; on Windows, SmartScreen
may ask once.

File names in any language work on every system. On Windows the program reads its arguments
as UTF-16 and opens files through the wide-character calls, so names outside the system's code
page, paths longer than 260 characters and wildcards (`flaco -8 *.wav` in `cmd.exe`) work, and
names print correctly in the console. Tags are UTF-8 as FLAC requires.

## The program

```
flaco [options] IN.wav|IN.flac [OUT.flac]    encode (a FLAC input is re-encoded, keeping its tags)
flaco [options] IN...                        encode each to IN.flac
flaco -d [options] IN.flac [OUT.wav]         decode (OUT '-': standard output)
flaco -t IN.flac...                          test: decode, check every CRC and the MD5
flaco --list IN.flac...                      format and metadata
```

| Option | |
|---|---|
| `-0` .. `-8`, `-9`, `-10` | level (default 5): flac's presets, then the two smaller ones |
| `-b N`, `-j N` | block size; threads (`-j 0`: one per processor) |
| `-T NAME=VALUE` | a tag (Vorbis comment), as many as wanted |
| `--picture FILE`, `--picture-type N` | cover art (PNG, JPEG or GIF; type and size read from the file) |
| `-S SECONDS`, `--no-seektable` | a seek point every SECONDS (default 10) |
| `--padding N`, `--no-padding` | room for later tag edits (default 8192 bytes) |
| `--no-keep` | from a FLAC input, keep nothing but the audio |
| `-V`, `--verify` | decode what was written and check it against the input |
| `--raw`, `--skip N`, `--until N` | decoding: samples only; a range of samples |
| `--no-md5`, `--no-crc` | decoding: skip those checks |
| `-o OUT`, `-f`, `-s` | output name; overwrite; silent |

Input is WAVE (integer PCM, 1 to 8 channels, 4 to 32 bits, WAVE_FORMAT_EXTENSIBLE included) or
FLAC. Re-encoding a FLAC file keeps its tags, pictures, cue sheet and application blocks, and
writes a new seek table and padding; giving the same name for input and output replaces the
file only once the new one is complete. Written to standard output, a file has no seek table
and no MD5 (there is no going back to fill them in). Every file carries a Vorbis comment block whose
vendor string names the encoder and its version (`flaco 0.1.1`), as other encoders do.

## Numbers

Real hardware: a Windows PC (Intel Core 5 320) against the FLAC project's own flac.exe 1.5.0,
one thread, on 8 tracks of 24-bit 44.1 kHz stereo that were never used for tuning. Size is the
total against flac's at the same level; time is processor time, flac.exe = 1.00. Every file
was decoded again by flac.exe and compared with its source, sample for sample.

| Level | Size vs `flac` | Time, plain build | Time, AVX2 build |
|:-:|:-:|:-:|:-:|
| 0 | −0.01% | 0.78 | 0.79 |
| 1 | −0.16% | 0.92 | 0.86 |
| 2 | −0.14% | 0.82 | 0.79 |
| 3 | −1.74% | 1.06 | 0.89 |
| 4 | −0.16% | 1.06 | 0.93 |
| 5 | −0.03% | 0.94 | 0.78 |
| 6 | −0.04% | 0.97 | 0.82 |
| 7 | −0.04% | 0.77 | 0.69 |
| 8 | −0.05% | 0.97 | 0.75 |

flaco's files are smaller on all 8 tracks at every level. Level 9 is 0.10% smaller than
`flac -8` at 1.7 times its time (AVX2 build). Level 10 is 0.32% smaller than `flac -8` and 0.20%
smaller than `flac --lax -8 -l 32`. The AVX2 build is the same source compiled with
`-march=x86-64-v3 -DFLACO_SPLIT=0`, with no code of its own, and writes the same bytes.

On a music library of 72 tracks (4.4 hours, mostly CD audio, the tracks the levels were tuned
on), against flac 1.5.0:

| | Size vs `flac -8` | Inside the streamable subset |
|:--|:-:|:-:|
| `flac -8 -e -p` | −0.09% | yes |
| **`flaco -9`** | **−0.31%** | **yes** |
| `flac --lax -8 -l 32` | −0.36% | no |
| **`flaco -10`** | **−0.74%** | no (up to 48 kHz) |

At flac's own presets flaco is 0.02 to 1.75% smaller there, and on nine further CD tracks never
used for tuning it is smaller on every track at every level.

How each number was measured, and more of them: [docs/RESULTS.md](docs/RESULTS.md).

## As a library

Copy `src/flaco.c` and `src/flaco.h` into your project.

```c
#include "flaco.h"

FlacoConfig c = { .channels = 2, .bits = 16, .rate = 44100, .level = 5 };
size_t need = flaco_mem(&c);                  /* the caller's memory, known up front       */
flaco_init(&enc, &c, mem, need, write, user); /* write(user, bytes, n) receives the frames */
flaco_streaminfo(&enc, info);                 /* 34 bytes of STREAMINFO: write, patch later */
flaco_encode_s16(&enc, pcm, frames);          /* any number of frames per call             */
flaco_finish(&enc);
flaco_streaminfo(&enc, info);                 /* now with length, frame sizes and MD5      */
```

The encoder writes frames. The four-byte `fLaC` marker and the metadata block header are the
caller's dozen lines: see `tools/flaco_cli.c` or `examples/encode_simple.c`. `flaco_encode()`
takes 32-bit samples, and `flaco_encode_pcm()` takes the bytes of a WAVE file as they are, which
is the quickest way in for 24-bit audio. If
`enc.on_frame` is set it is called after each frame with its first sample number, byte offset
and size, which is what a seek table needs. A recorder that already holds whole blocks can skip
the encoder's own block buffer with `FLACO_NO_BUFFER` and `flaco_block()`.

Input: 1 to 8 channels, 4 to 32 bits, 1 Hz to 1,048,575 Hz. Every function is described in
[docs/API.md](docs/API.md).

## Threads

`src/flaco_mt.c` and `src/flaco_mt.h` are optional. They put the encoder's blocks on several
threads (POSIX threads or the Windows ones) and write the frames in order.

```c
#include "flaco_mt.h"

size_t need = flaco_mt_mem(&c, threads);          /* still no malloc: the caller's memory     */
flaco_mt_init(&mt, &c, threads, mem, need, write, user);
flaco_mt_encode_s16(mt, pcm, frames);             /* as flaco_encode_s16                      */
flaco_mt_finish(mt);                              /* ends the threads                         */
flaco_mt_streaminfo(mt, info);
```

- **The same bytes.** FLAC's blocks do not depend on one another, and every thread runs the
  same `flaco.c`. A file made with 16 threads is the file made with one, at every level. The
  tests compare them, under a thread checker as well.
- **`flaco.c` stays as it is.** It starts no thread and takes no lock. It has five small
  functions that let a block be coded out of order (`flaco_at`, `flaco_flush`, `flaco_hash*`,
  `flaco_account`), and `flaco_mt.c` is built from those. A program with its own thread pool can
  use them directly.
- **Every thread works.** `threads` counts the calling thread, which codes blocks too. The MD5
  of the audio has to see the samples in order, so it is a job of its own that one thread at a
  time holds. At the fast levels it is what limits the gain: the MD5 alone is over a third
  of level 0's time.

On the PC of the tables above (6 logical processors, 24-bit tracks, time on the clock):

| Level | 2 threads | 4 threads | 6 threads | Time vs `flac -j` at 2, 4, 6 threads |
|:-:|:-:|:-:|:-:|:-:|
| 2 | 1.75× | 1.89× | 1.45× | 0.77, 0.72, 0.96 |
| 5 | 1.87× | 2.51× | 1.84× | 0.90, 0.80, 1.07 |
| 8 | 1.98× | 2.82× | 3.52× | 0.93, 0.91, 0.89 |

That is the plain build against itself on one thread. Levels 9 and 10 gain 3.8 and 4.1 times
on 6 threads. Every file was the same as on one thread. The AVX2 build and the rest are in
[docs/RESULTS.md](docs/RESULTS.md).

## Decoder

`src/flacod.c` and `src/flacod.h` are flaco's decoder, flacod: plain C written from RFC 9639,
no allocation, any FLAC stream from memory or through a read callback, with seeking, CRC and
MD5 checks, and switches for small devices. It shares no code with the encoder, so either file
pair can be taken alone; `flaco -d` and `flaco -t` use it. How to use it:
[docs/DECODER.md](docs/DECODER.md).

## Levels

| Level | Prediction | Stereo decision | Block | Compare with |
|:-:|---|---|---|---|
| 0 | fixed predictors | none (left, right) | 1152 | `flac -0` |
| 1 | fixed | from the fixed predictors' sums | 1152 | `flac -1` |
| 2 | fixed | same | 4096 | `flac -2` |
| 3 | linear, order 6 | same | 4096 | `flac -3` |
| 4 | linear, order 8 | same | 4096 | `flac -4` |
| 5 | linear, order 8 | from what linear prediction promises per channel | 4096 | `flac -5` |
| 6 | linear, order 8; halves and thirds of the block tried where the halves disagree | all four channels planned in full | 4096 | `flac -6` |
| 7 | linear, order 12; halves and thirds as level 6 | as level 5 | 4096 | `flac -7` |
| 8 | linear, order 12; halves, thirds and pairs of thirds on nearly every block | all four in full | 4096 | `flac -8` |
| 9 | linear, order 12, two orders tried; halves, thirds and pairs of thirds on every block | all four in full | 4096, cut in halves down to 512 where that is smaller | `flac -8 -e -p` |
| 10 | linear, order 32, four orders tried | all four in full | 16384, cut down to 512 | `flac --lax -8 -l 32` |

Levels 0 to 9 write the streamable subset (RFC 9639 section 7). Up to 48 kHz the subset stops
at predictor order 12 and blocks of 4608 samples, so level 10's files are outside it there and
some players will not take them. flac, FFmpeg and our own decoder do. Above 48 kHz the subset
allows what level 10 does, and level 9 does the same.

For sources of 16 bits or fewer, every level also keeps to what flac's own files keep to, so
decoders stay on their fast 32-bit paths: coefficient precision within the rule decoders use to
choose 32-bit arithmetic, Rice parameters of 4 bits, and prediction sums that are exact in 32
bits whatever the samples.

## Memory

`flaco_mem()` returns the bytes a configuration needs. For stereo CD audio:

| Setup | Level 0 | Level 2 | Level 5 | Level 8 | Level 9 | Level 10 |
|---|:-:|:-:|:-:|:-:|:-:|:-:|
| Encoder's own buffers | 9 KB | | 41 KB | 52 KB | 55 KB | 193 KB |
| Recorder's buffers (`FLACO_NO_BUFFER \| FLACO_NO_RESIDUAL`) | 1.2 KB | 2 KB | 9.7 KB | | | |

The `Flaco` struct itself is about 1.7 KB on a 32-bit machine and 2.9 KB on a 64-bit one. Stack
on a Cortex-M3: 2.2 to 2.4 KB. Sources wider than 16 bits take more with the encoder's own
buffers: 76 KB at level 8 and 291 KB at level 10 for 24-bit stereo.

## Small devices

Code size on a Cortex-M3 at `-Os`: 25.5 KB for everything, 13.5 KB for the small build. (0.4 KB
of each is the functions for coding blocks out of order, which the linker drops from a program
that does not call them.)

| Switch | What it does |
|---|---|
| `-DFLACO_LPC_ORDER=0` | leaves linear prediction out (levels 3 to 10 then code like level 2) |
| `-DFLACO_VARBLOCK=0` | leaves the block search of levels 9 and 10 out (1 KB of code) |
| `-DFLACO_CRC_SLICES=1` | a 512-byte CRC table instead of 4 KB |
| `-DFLACO_CHUNK=64` | a smaller work area |
| `FLACO_NO_MD5` (run time) | no MD5 of the samples |
| `FLACO_NO_RESIDUAL` (run time) | no residual buffer: less memory, same bytes written |

Every switch writes the same bytes as the full build at the levels it keeps.

## Tests

- `make test`: every way of feeding the encoder (all at once, ragged pieces, 16-bit, bytes,
  whole blocks) and every memory mode must write the same bytes. MD5 against RFC 1321's
  digests, the frame-size bound, the errors. Under ASan and UBSan, in three builds that must
  agree.
- `make test-mt`: on 1, 2, 3 and 7 threads, with the samples handed over in pieces of every
  size and in each of the three forms, the bytes, the STREAMINFO block and the frames reported
  must be those of the plain encoder: eight signal shapes, six levels. Write failures at many
  points. Under ASan and UBSan, and a shorter round under the thread checker (TSan).
- `make test-dec`: generated files of 1 to 8 channels and 4 to 32 bits, encoded by flac, FFmpeg
  and flaco, each decoded by `flaco -d` and compared with the source; the decoder's interface
  under ASan and UBSan; the program's tags, pictures, seek table, padding, `--verify`, FLAC
  re-encoding and threads. Needs `flac` and `ffmpeg` installed.
- `ctest` (CMake): the encoder's tests and round trips at six levels on six formats.
- `make check`: 200 generated streams of every shape (1 to 8 channels, 4 to 32 bits, odd rates,
  noise, silence, rails, wasted bits, tiny lengths) at each level, each decoded by `flac -t` and
  by FFmpeg and compared with the input. The same streams go round through our own decoder
  under the sanitizers.
- `make fuzz`, `make bench`, `make m3`: more round trips, size and speed against `flac`, and
  the same files on an emulated Cortex-M3.

`make test` and `make test-mt` need only a C compiler. `make check`, `fuzz`, `bench` and `m3` use
an external test harness (`DH=path/to/harness`; `harness/` holds flaco's adapters for it).
`tools/winbench` is a self-contained runner for Windows that times every level against
flac.exe, FLACCL and FFmpeg on a folder of music.

## Reading the source

[docs/SOURCE-MAP.md](docs/SOURCE-MAP.md) is a map of the source: which function does what,
where the hot paths are and what must not change. [docs/PORTABILITY.md](docs/PORTABILITY.md)
lists what the code relies on from C99 and the compiler. [docs/VERIFICATION.md](docs/VERIFICATION.md)
says how a change is proved not to change the output, speed or size, and
[docs/DEFERRED.md](docs/DEFERRED.md) lists the larger changes held back for that reason.

## Licence

MIT. Copyright (c) 2026 Jorge Jimenez Ibarra. See [LICENSE](LICENSE).
