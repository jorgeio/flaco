#!/bin/sh
# Part of the release workflow (.github/workflows/release.yml): puts a built program with the
# README, LICENSE and CHANGELOG into out/flaco-VERSION-NAME.zip or .tar.gz.
#   sh tools/release/package.sh VERSION NAME zip|tar.gz PROGRAM
set -eu
v=$1 name=$2 kind=$3 prog=$4
cd "$(dirname "$0")/../.."
d=flaco-$v-$name
rm -rf "pkg/$d" && mkdir -p "pkg/$d" out
cp "$prog" "pkg/$d/"
case "$name" in
  *avx2*) note="This build needs a processor with AVX2 (x86-64-v3: Intel Haswell, AMD Excavator or Zen, 2013 on); it writes the same files as the plain build, faster." ;;
  *) note="" ;;
esac
if [ "$kind" = zip ]; then
  for f in README.md LICENSE CHANGELOG.md; do sed 's/\r$//; s/$/\r/' "$f" > "pkg/$d/$f"; done
  [ -z "$note" ] || printf '%s\r\n' "$note" > "pkg/$d/AVX2.txt"
  (cd pkg && rm -f "../out/$d.zip" && zip -q -r -9 "../out/$d.zip" "$d")
else
  cp README.md LICENSE CHANGELOG.md "pkg/$d/"
  [ -z "$note" ] || printf '%s\n' "$note" > "pkg/$d/AVX2.txt"
  (cd pkg && tar -czf "../out/$d.tar.gz" "$d")
fi
rm -r pkg
ls -l out/
