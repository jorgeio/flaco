# Verification

How a change to flaco is shown not to change what it writes, how fast it runs or how much
room it takes, and what was found for 0.1.1.

## The rule

A readability change (formatting, renaming, comments, documents) must leave:

- the encoded bytes the same for every input, level and build switch, and the decoded samples
  the same;
- the speed, the code size, the memory `flaco_mem` asks for and the stack the same;
- the public interface, the public structures and every build switch as they were;
- no new dependency, allocation or pass over the data.

Anything else (data layout, control flow, arithmetic) is not a readability change: it goes in
[DEFERRED.md](DEFERRED.md) and is measured on its own.

## The gates

| Gate | How | What it proves |
|---|---|---|
| Machine code | `sh tools/gate/objcode.sh TREE OUT` on the old and the new tree, then `diff -r` | 141 builds: GCC and Clang on x86-64, `arm-none-eabi-gcc` for Cortex-M3, MinGW for Windows; `-O2`, `-O3`, `-Os`; the encoder, decoder, threads and program; every build switch. Each object's disassembly (with relocations) and the contents of its non-debug sections. Identical code means identical output, speed and size, on those compilers |
| Tokens | `python3 tools/gate/tokens.py [--partial=NAME] REV FILE...` | The C tokens differ from REV only by braces added and identifiers renamed consistently; with `--partial` a name may keep its old spelling in some places (`Flaco.pmax`) |
| Tests | `make test`, `make test-mt`, `make -f flacod.mk test-dec`, `ctest` | Every way of feeding the encoder writes the same bytes (known digest `4cf45fc7`) under ASan and UBSan in three builds; threads under ASan, UBSan and TSan; decoding against flac and FFmpeg; the program's options, Unicode and long file names |
| Output | Encode signals at every level with the old and new program; compare the SHA-256 of the frames and of STREAMINFO | The bytes, also across builds and systems |
| Speed | The same compiler and flags, old and new alternated, 10 runs each, medians and spread | Only needed when the machine-code gate does not pass |

## Results for 0.1.1

Baseline: commit `d940b58` (0.1.0 plus the vendor string and Windows file-name fixes), and the
0.1.0 program itself for the output.

- Machine code: identical in all 141 builds after every stage (format, renames, comments,
  documents) and at the end.
- Tokens: `d940b58` to the formatted tree, braces only (1,226 added); the formatted tree to the
  end, three renames (`lm` to `lpc_workspace`, `pl` to `subplan`, `pmax` to
  `max_partition_order`, the last kept as `pmax` where it is the public member).
- `make test`: all passed, bytes `4cf45fc7`, three builds the same. `make test-mt`: passed
  (ASan, UBSan, TSan 1,507 checks). `make test-dec`: 210 checks on 201 files passed. `ctest`:
  9 of 9 passed.
- Output against the 0.1.0 program: 6 generated signals (8 to 32 bits, 1 to 6 channels,
  22.05 to 192 kHz) at levels 0 to 10, one and three threads: 132 encodings, frames and
  STREAMINFO identical. Only the Vorbis comment block differs, as intended (vendor string).
- Windows (MinGW build under Wine): names in Spanish, Japanese and Greek, wildcards expanded by
  the program, tags in UTF-8, a 344-character relative path; the file is byte-identical to the
  one the Linux build writes.
- Sizes: the library's objects are unchanged (same code). The program grew, by the
  Windows file-name layer and the vendor string (the fixes, not the refactor).
- Speed: the same code, so not a question; a paired run of the old and new program built
  the same way gave a median ratio of 1.05 at level 5 and 0.97 at level 8, inside the run's
  spread (developer measurement, one cloud machine).
