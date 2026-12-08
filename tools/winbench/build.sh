#!/bin/sh
# Builds the Windows benchmark folder and zip from this repository, with the mingw-w64 cross
# compiler. Usage: tools/winbench/build.sh OUTDIR [TUNED.txt]
set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
out=${1:?usage: build.sh OUTDIR [TUNED.txt]}
commit=$(git -C "$top" rev-parse --short HEAD)
[ -z "$(git -C "$top" status --porcelain)" ] || commit="$commit-dirty"
CC=${WINCC:-x86_64-w64-mingw32-gcc}
ccv=$($CC --version | head -1)
W="-Wall -Wextra"
d="$out/flaco-winbench-$commit"
rm -rf "$d" && mkdir -p "$d/bin" "$d/tools" "$d/src"
plain="-O3 -static -s"
avx2="-O3 -march=x86-64-v3 -DFLACO_SPLIT=0 -static -s"
thr="-DFLACO_THREADS"
$CC $plain $thr $W -I"$top/src" -o "$d/bin/flaco.exe" "$top/tools/flaco_cli.c" "$top/src/flaco.c" "$top/src/flacod.c" "$top/src/flaco_mt.c"
$CC $avx2 $thr $W -I"$top/src" -o "$d/bin/flaco-avx2.exe" "$top/tools/flaco_cli.c" "$top/src/flaco.c" "$top/src/flacod.c" "$top/src/flaco_mt.c"
$CC -O2 -static -s -municode $W -DBENCH_COMMIT="\"$commit\"" -DBENCH_BUILD="\"$ccv; plain: $plain; avx2: $avx2\"" -o "$d/bench.exe" "$here/bench.c"
cp "$top/src/flaco.c" "$top/src/flaco.h" "$top/src/flacod.c" "$top/src/flacod.h" "$top/src/flaco_mt.c" "$top/src/flaco_mt.h" "$top/tools/flaco_cli.c" "$here/bench.c" "$d/src/"
crlf() { sed 's/\r$//; s/$/\r/' "$1" > "$2"; }
crlf "$here/encoders.txt" "$d/encoders.txt"
crlf "$here/run.bat" "$d/run.bat"
sed "s/@COMMIT@/$commit/" "$here/README.txt" > "$d/README.tmp" && crlf "$d/README.tmp" "$d/README.txt" && rm "$d/README.tmp"
printf 'Put flac.exe (and, if you like, CUETools and ffmpeg.exe) in this folder.\r\n' > "$d/tools/PUT-FLAC-HERE.txt"
cat > "$d/src/BUILD.tmp" <<EOT
Built at commit $commit with: $ccv

$CC $plain $thr -Isrc -o bin/flaco.exe flaco_cli.c flaco.c flacod.c flaco_mt.c
$CC $avx2 $thr -Isrc -o bin/flaco-avx2.exe flaco_cli.c flaco.c flacod.c flaco_mt.c
$CC -O2 -static -s -municode -o bench.exe bench.c
EOT
crlf "$d/src/BUILD.tmp" "$d/src/BUILD.txt" && rm "$d/src/BUILD.tmp"
[ -z "$2" ] || crlf "$2" "$d/tuned.txt"
(cd "$out" && rm -f "flaco-winbench-$commit.zip" && zip -q -r "flaco-winbench-$commit.zip" "flaco-winbench-$commit")
echo "$out/flaco-winbench-$commit.zip"
