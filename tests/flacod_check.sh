#!/bin/sh
# flaco decoder: every file must decode to exactly the WAVE file it was made from.
#   sh tests/flacod_check.sh [BUILD_DIR]
# Sources are made by tests/genwav.py (1-8 channels, 4-32 bits, 8-192 kHz, music-like, noise,
# silence, full-scale squares). Encoders, run as programs only: flac (levels 0, 5, 8, and with a
# seek table, tags and a picture), FFmpeg (levels 0, 8, 12, multichannel), and flaco from this
# repository if built (levels 0, 3, 9 and 10, which write variable block sizes and order 32).
# For each file: `flaco -d` (WAVE output) against the source and `flaco -t`. For one file of each
# encoder per source: the interface test (build/flacod_test: pieces, seeks, damage) in the 64-bit
# build and in the small 32-bit build, several at a time.
cd "$(dirname "$0")/.." || exit 2
B=${1:-build}
P="$B/flaco"
V=$(sed -n 's/^#define FLACO_VERSION "\(.*\)"$/\1/p' src/flaco.h)
[ -x "$P" ] || { echo "flacod_check: build $P first (make test-dec)"; exit 2; }
T=$(mktemp -d)
trap 'rm -r "$T"' EXIT
G="python3 tests/genwav.py"
i=0
for spec in "44100 1 16" "44100 2 16" "48000 3 16" "48000 4 24" "44100 5 16" "48000 6 24" "44100 7 16" "96000 8 24" \
            "44100 2 8" "22050 2 12" "44100 2 20" "96000 2 24" "192000 2 24" "48000 2 32" "48000 1 32" "44100 6 32"; do
  set -- $spec; i=$((i + 1))
  $G "$T/m_$1_$2_$3.wav" $1 $2 $3 1.5 $i
done
$G "$T/n_noise.wav" 44100 2 16 1 99 noise
$G "$T/n_silence.wav" 44100 2 16 1 98 silence
$G "$T/n_loud.wav" 44100 2 24 1 97 loud
$G "$T/n_noise32.wav" 48000 2 32 1 96 noise
$G "$T/x_8000_1_4.wav" 8000 1 4 1.5 50
$G "$T/x_44100_2_4.wav" 44100 2 4 1 51
made=0
for w in "$T"/*.wav; do
  b=${w%.wav}
  if command -v flac >/dev/null; then
    for l in 0 5 8; do flac -s -f -$l "$w" -o "${b}__flac$l.flac" 2>/dev/null && made=$((made + 1)); done
  fi
  bits=$(basename "$b" | awk -F_ '{print ($1 == "m" || $1 == "x") ? $4 : ($2 ~ /32$/ ? 32 : 16)}')
  if command -v ffmpeg >/dev/null && { [ "$bits" = 16 ] || [ "$bits" = 24 ] || [ "$bits" = 32 ]; }; then   # (FFmpeg widens other sizes)
    for l in 0 8 12; do ffmpeg -v quiet -y -i "$w" -c:a flac -strict experimental -compression_level $l "${b}__ff$l.flac" && made=$((made + 1)); done
  fi
  for l in 0 3 9 10; do "$P" -s -$l "$w" "${b}__flaco$l.flac" && made=$((made + 1)); done
done
# metadata: tags, a picture, a seek table, padding; and an ID3v2 tag in front of the stream
if command -v flac >/dev/null; then
  printf 'P6\n2 2\n255\n%012d' 0 > "$T/pic.ppm"
  flac -s -f -5 -S 1s -T "TITLE=Prueba" -T "ARTIST=flaco" --picture="3|image/x-portable-pixmap|cover|2x2x24|$T/pic.ppm" --padding=512 "$T/m_44100_2_16.wav" -o "$T/m_44100_2_16__tags.flac" && made=$((made + 1))
  { printf 'ID3\003\000\000\000\000\000\020'; head -c 16 /dev/zero; cat "$T/m_44100_2_16__flac5.flac"; } > "$T/m_44100_2_16__id3.flac" && made=$((made + 1))
fi

bad=0; n=0
for f in "$T"/*.flac; do
  n=$((n + 1))
  src=${f%%__*}.wav
  name=$(basename "$f")
  "$P" -d -s -f "$f" "$T/out.wav" || { echo "  $name: decode failed"; bad=$((bad + 1)); continue; }
  cmp -s "$T/out.wav" "$src" || { echo "  $name: differs from its source"; bad=$((bad + 1)); }
  "$P" -s -t "$f" || { echo "  $name: -t failed"; bad=$((bad + 1)); }
  case "$name" in *__flac5.flac|*__ff12.flac|*__flaco9.flac|*__tags.flac|*__id3.flac)   # (one file of each encoder per source)
    for t in flacod_test flacod_test32; do [ -x "$B/$t" ] && echo "$B/$t $f $n" >> "$T/jobs"; done ;;
  esac
done
# the interface tests, several at a time
if [ -f "$T/jobs" ]; then
  J=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
  ASAN_OPTIONS=detect_leaks=0 xargs -P "$J" -L 1 sh -c 'r=$("$0" "$1" "$2" 2>&1 | tail -1); case "$r" in ok*) ;; *) echo "  $(basename "$1") ($(basename "$0")): $r";; esac' < "$T/jobs" > "$T/jobs.out"
  cat "$T/jobs.out"
  bad=$((bad + $(grep -c . "$T/jobs.out")))
fi
# --skip/--until against slices of the full decode, and --list
f="$T/m_44100_2_16__flac5.flac"
if [ -f "$f" ]; then
  "$P" -d -s -f --raw "$f" "$T/all.raw" && "$P" -d -s -f --raw --skip 12345 --until 54321 "$f" "$T/part.raw" &&
    dd if="$T/all.raw" of="$T/want.raw" bs=4 skip=12345 count=$((54321 - 12345)) 2>/dev/null && cmp -s "$T/part.raw" "$T/want.raw" ||
    { echo "  --skip/--until: wrong samples"; bad=$((bad + 1)); }
  n=$((n + 1))
fi
if [ -f "$T/m_44100_2_16__tags.flac" ]; then
  l=$("$P" --list "$T/m_44100_2_16__tags.flac")
  for want in "TITLE=Prueba" "ARTIST=flaco" "PICTURE" "SEEKTABLE" "PADDING (512 bytes)" "44100 Hz, 2 channels, 16 bits"; do
    case "$l" in *"$want"*) ;; *) echo "  --list: no \"$want\""; bad=$((bad + 1)) ;; esac
  done
  n=$((n + 1))
fi
# the program's encoder side: tags, pictures, seek table, padding, --verify, a FLAC input
# re-encoded with its metadata kept, threads writing the bytes of one thread
w="$T/m_44100_2_16.wav"
printf '\211PNG\r\n\032\n\000\000\000\rIHDR\000\000\000\003\000\000\000\002\010\002\000\000\000' > "$T/pic.png"
"$P" -s -f -V -T "TITLE=Prueba" -T "ARTIST=flaco" --picture "$T/pic.png" -S 0.5 --padding 300 "$w" -o "$T/e1.flac" ||
  { echo "  flaco -V with tags: failed"; bad=$((bad + 1)); }
"$P" -s -f -V -0 -T "ALBUM=Otra" "$T/e1.flac" -o "$T/e2.flac" || { echo "  flaco FLAC to FLAC: failed"; bad=$((bad + 1)); }
"$P" -s -f -d "$T/e2.flac" "$T/out.wav" && cmp -s "$T/out.wav" "$w" || { echo "  FLAC to FLAC: audio differs"; bad=$((bad + 1)); }
l=$("$P" --list "$T/e1.flac")
for want in "SEEKTABLE (54 bytes)" "PADDING (300 bytes)"; do   # (1.5 s: points at 0, 0.5 s, 1 s)
  case "$l" in *"$want"*) ;; *) echo "  flaco -S/--padding: no \"$want\" in --list"; bad=$((bad + 1)) ;; esac
done
l=$("$P" --list "$T/e2.flac")
for want in "vendor \"flaco " "TITLE=Prueba" "ARTIST=flaco" "ALBUM=Otra" "image/png, 3x2"; do
  case "$l" in *"$want"*) ;; *) echo "  flaco FLAC to FLAC: no \"$want\" in --list"; bad=$((bad + 1)) ;; esac
done
# every file names its encoder, also without tags, and FLAC to FLAC replaces the old vendor string
"$P" -s -f --no-padding --no-seektable "$w" -o "$T/plain.flac" && "$P" --list "$T/plain.flac" | grep -q "vendor \"flaco $V\"" ||
  { echo "  flaco: no vendor string \"flaco $V\" in a file without tags"; bad=$((bad + 1)); }
"$P" --list "$T/e2.flac" | grep -q "vendor \"flaco $V\"" || { echo "  flaco FLAC to FLAC: vendor string not \"flaco $V\""; bad=$((bad + 1)); }
# file and directory names outside ASCII, a tag outside ASCII, re-encoding in place
u="$T/carpeta ñ 日本/música Ωμέγα 🎵"
mkdir -p "$T/carpeta ñ 日本" && cp "$w" "$u.wav" &&
  "$P" -s -f -V -T "TITLE=Canción 日本語 🎵" "$u.wav" && "$P" -s -f -0 "$u.flac" && [ ! -e "$u.flac.flaco-tmp" ] &&
  "$P" -s -f -d "$u.flac" "$u out.wav" && cmp -s "$u out.wav" "$w" && "$P" --list "$u.flac" | grep -q "TITLE=Canción 日本語 🎵" ||
  { echo "  flaco: names or tags outside ASCII"; bad=$((bad + 1)); }
if command -v flac >/dev/null; then flac -s -t "$T/e1.flac" "$T/e2.flac" "$T/plain.flac" "$u.flac" || { echo "  flac -t: rejects flaco's metadata"; bad=$((bad + 1)); }; fi
"$P" -s -f -8 -j 1 "$w" -o "$T/j1.flac" && "$P" -s -f -8 -j 3 "$w" -o "$T/j3.flac" && cmp -s "$T/j1.flac" "$T/j3.flac" ||
  { echo "  flaco -j 3: other bytes than one thread"; bad=$((bad + 1)); }
n=$((n + 7))
[ $bad = 0 ] && echo "test-dec: PASS ($n checks on $made files)" || { echo "test-dec: FAIL ($bad)"; exit 1; }
