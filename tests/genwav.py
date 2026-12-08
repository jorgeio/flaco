#!/usr/bin/env python3
"""Test signals as WAVE files, for any channel count and sample size.
    genwav.py OUT.wav RATE CHANNELS BITS SECONDS SEED [music|noise|silence|loud]
Samples are left-justified in whole bytes (WAVE_FORMAT_EXTENSIBLE with the valid bit count for
more than two channels, more than 16 bits, or a size that is not whole bytes)."""
import sys, struct, math, random

out, rate, ch, bits, secs, seed = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), float(sys.argv[5]), int(sys.argv[6])
kind = sys.argv[7] if len(sys.argv) > 7 else "music"
random.seed(seed)
n = int(rate * secs)
by = (bits + 7) // 8
full = 1 << (bits - 1)
data = bytearray()
ph = [random.random() * 6.28 for _ in range(ch)]
for i in range(n):
    t = i / rate
    base = 0.45 * math.sin(2 * math.pi * (110 + 900 * t) * t) + 0.2 * math.sin(2 * math.pi * 997 * t)
    for c in range(ch):
        if kind == "noise":
            v = random.uniform(-1, 1)
        elif kind == "silence":
            v = 0.0
        elif kind == "loud":
            v = 1.0 if (i // 37 + c) % 2 else -1.0
        else:
            v = base * (1 - 0.08 * c) + 0.15 * math.sin(2 * math.pi * (300 + 50 * c) * t + ph[c]) + 0.01 * random.uniform(-1, 1) * (1 + c)
        s = max(-full, min(full - 1, int(round(v * full))))
        if by == 1:
            u = ((s << (8 - bits)) + 128) & 255          # 8-bit WAVE is unsigned
        else:
            u = (s << (8 * by - bits)) & ((1 << 8 * by) - 1)
        data += u.to_bytes(by, "little")
ext = ch > 2 or bits > 16 or bits % 8
fmt = struct.pack("<HHIIHH", 0xFFFE if ext else 1, ch, rate, rate * by * ch, by * ch, 8 * by)
if ext:
    masks = [0, 4, 3, 7, 0x33, 0x37, 0x3F, 0x70F, 0x63F]
    fmt += struct.pack("<HHI", 22, bits, masks[ch]) + bytes([1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71])
w = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt + b"data" + struct.pack("<I", len(data)) + bytes(data) + (b"\0" if len(data) & 1 else b"")
open(out, "wb").write(b"RIFF" + struct.pack("<I", len(w)) + w)
