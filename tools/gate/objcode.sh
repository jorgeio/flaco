#!/bin/sh
# Machine code of the libraries in many builds, for comparing two source trees: a change that
# only formats, renames local names or edits comments must leave every byte of code and data
# the same, which proves at once that the output bytes, the speed and the sizes are unchanged.
#   sh tools/gate/objcode.sh TREE OUT_DIR         (TREE: a copy of the repository: src/, tools/)
#   diff -r OUT_A OUT_B                            (nothing: the same code)
# Each build: one compiler, one optimisation level, one set of build switches. Compilers that
# are not installed are left out (both trees must be compared on the same machine).
# For each object: the disassembly with relocations (objdump -d -r) and the contents of every
# section but debug information and comments (objdump -s), names of local variables being gone.
set -eu
src=$(cd "$1" && pwd); out=$2
mkdir -p "$out"; out=$(cd "$out" && pwd)
enc_cfgs="base|
narrow0|-DFLACO_NARROW=0
split0|-DFLACO_SPLIT=0
order0|-DFLACO_LPC_ORDER=0
order8|-DFLACO_LPC_ORDER=8
varblock0|-DFLACO_VARBLOCK=0
chunk64|-DFLACO_CHUNK=64 -DFLACO_BUF=64
crc1|-DFLACO_CRC_SLICES=1"
dec_cfgs="base|
crc1|-DFLACOD_CRC_SLICES=1
small|-DFLACOD_CHECKS=0 -DFLACOD_SEEK=0 -DFLACOD_LPC_UNROLL=0 -DFLACOD_MAX_CHANNELS=2
cache32|-DFLACOD_CACHE_BITS=32
plain|-DFLACOD_PLAIN_C -DFLACOD_FUSED=0
readbuf|-DFLACOD_READ_BUF=512"
jobs=$(mktemp)
for cc in gcc clang arm-none-eabi-gcc x86_64-w64-mingw32-gcc; do
  command -v $cc >/dev/null 2>&1 || continue
  case $cc in arm-none-eabi-gcc) arch="-mcpu=cortex-m3 -mthumb"; dump=arm-none-eabi-objdump; opts="-Os -O2";;
              x86_64-w64-mingw32-gcc) arch=""; dump=x86_64-w64-mingw32-objdump; opts="-O3";;
              *) arch=""; dump=objdump; opts="-O2 -O3 -Os";; esac
  for o in $opts; do
    printf '%s\n' "$enc_cfgs" | while IFS='|' read -r name flags; do
      echo "$cc|$arch $o $flags|$dump|src/flaco.c|$cc$o-enc-$name" >> "$jobs"
    done
    printf '%s\n' "$dec_cfgs" | while IFS='|' read -r name flags; do
      echo "$cc|$arch $o $flags|$dump|src/flacod.c|$cc$o-dec-$name" >> "$jobs"
    done
    [ $cc = arm-none-eabi-gcc ] || echo "$cc|$o -pthread|$dump|src/flaco_mt.c|$cc$o-mt" >> "$jobs"
    [ $cc = arm-none-eabi-gcc ] || echo "$cc|$o -DFLACO_THREADS|$dump|tools/flaco_cli.c|$cc$o-cli" >> "$jobs"
  done
  [ $cc = gcc ] && echo "$cc|-O3 -march=x86-64-v3 -DFLACO_SPLIT=0|objdump|src/flaco.c|gcc-O3-enc-avx2" >> "$jobs"
done
tmp=$(mktemp -d)
export src out tmp
xargs -P "$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)" -I{} sh -c '
  IFS="|"; set -- $(echo "{}"); cc=$1 flags=$2 dump=$3 file=$4 name=$5; unset IFS
  $cc $flags -std=c99 -c -I"$src/src" "$src/$file" -o "$tmp/$name.o" || { echo "FAILED: $name"; exit 1; }
  secs=$($dump -h "$tmp/$name.o" | awk "/^ *[0-9]+ /{print \$2}" | grep -v "^\.debug\|^\.comment\|^\.note\|^\.ARM.attributes" | sed "s/^/-j /" | tr "\n" " ")
  { $dump -d -r "$tmp/$name.o"; $dump -s $secs "$tmp/$name.o"; } | grep -v "file format" > "$out/$name.txt"
  size "$tmp/$name.o" 2>/dev/null | tail -1 | awk "{print \$1, \$2, \$3}" > "$out/$name.size" || true
' < "$jobs"
rm -r "$tmp" "$jobs"
echo "$(ls "$out"/*.txt | wc -l) builds in $out"
