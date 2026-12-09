#!/bin/sh
# Part of the release workflow (.github/workflows/release.yml): encodes one test signal at levels
# 0, 5, 8 and 10 with the given program and writes out/NAME.sig, one line per level:
# "SHA-256 NAME LEVEL". Every build of a release must give the same lines but for the name.
#   sh tools/release/sig.sh PROGRAM NAME run|avx2
# avx2: the program needs AVX2; skipped (no .sig) on a processor without it.
set -eu
prog=$1 name=$2 mode=$3
cd "$(dirname "$0")/../.."
if [ "$mode" = avx2 ] && ! grep -qw avx2 /proc/cpuinfo 2>/dev/null && ! sysctl -n machdep.cpu.leaf7_features 2>/dev/null | grep -qw AVX2; then
  echo "$name: this processor has no AVX2; not run"; exit 0
fi
py=python3; command -v python3 >/dev/null 2>&1 || py=python
mkdir -p out sigtmp
$py tests/genwav.py sigtmp/s.wav ${SIG:-44100 2 16 3 11}
: > "out/$name.sig"
for l in 0 5 8 10; do
  "$prog" -s -f -$l --no-padding --no-seektable sigtmp/s.wav -o sigtmp/s$l.flac
  "$prog" -t -s sigtmp/s$l.flac
  h=$( (sha256sum sigtmp/s$l.flac 2>/dev/null || shasum -a 256 sigtmp/s$l.flac) | cut -d' ' -f1)
  echo "$h $name $l" >> "out/$name.sig"
done
"$prog" -d -s -f sigtmp/s8.flac sigtmp/back.wav && cmp sigtmp/s.wav sigtmp/back.wav
rm -r sigtmp
cat "out/$name.sig"
