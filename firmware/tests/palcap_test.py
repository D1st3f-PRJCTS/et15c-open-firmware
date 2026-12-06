#!/usr/bin/env python3
"""Offline test of the palette capture chain: synthetic frames (raw plane + YUV image made from a known ramp) go through
tools/palextract.py; the recovered 64-entry LUTs must match the ramp, empty bins are interpolated, a flat frame is
rejected, and the generated src/palette_lut.c has the layout the firmware expects."""
import math
import os
import random
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(FW, "tools"))
import palextract as P                                   # noqa: E402

STOPS = [(0x1B, 0x1B, 0x6B), (0xA1, 0x2B, 0xD1), (0xFF, 0x8A, 0x00), (0xFF, 0xF2, 0xA8)]


def ramp(t):                                              # t 0..1
    seg = min(int(t * (len(STOPS) - 1)), len(STOPS) - 2)
    f = t * (len(STOPS) - 1) - seg
    return tuple(int(round(STOPS[seg][c] * (1 - f) + STOPS[seg + 1][c] * f)) for c in range(3))


def rgb_to_yuv(r, g, b):
    y = 16 + (65.738 * r + 129.057 * g + 25.064 * b) / 256
    u = 128 + (-37.945 * r - 74.494 * g + 112.439 * b) / 256
    v = 128 + (112.439 * r - 94.154 * g - 18.285 * b) / 256
    return y, u, v


def make_frame(spread=True, seed=1):
    rnd = random.Random(seed)
    plane = []
    for y in range(256):
        for x in range(192):
            if spread:
                t = 3300 + 40 * x / 192 * 30 + 1800 * math.exp(-((x - 120) ** 2 + (y - 100) ** 2) / 2500.0) + 900 * y / 256
            else:
                t = 4800
            plane.append(int(t) + rnd.randint(0, 1))
    lo, hi = min(plane), max(plane)
    buf = bytearray(0x31600)
    struct.pack_into("<%dH" % len(plane), buf, P.PLANE, *plane)
    for y in range(256):
        for x in range(0, 192, 2):
            rgbs = []
            for k in (0, 1):
                tt = (plane[y * 192 + x + k] - lo) / max(hi - lo, 1)
                rgbs.append(ramp(tt))
            ys = [rgb_to_yuv(*c) for c in rgbs]
            u = (ys[0][1] + ys[1][1]) / 2
            v = (ys[0][2] + ys[1][2]) / 2
            o = P.YUV + y * 384 + x * 2
            buf[o:o + 4] = bytes([int(round(ys[0][0])), int(round(v)), int(round(ys[1][0])), int(round(u))])
    return bytes(buf)


def main():
    print("=== palette capture: synthetic frames -> tools/palextract.py ===")
    frame = make_frame()
    r, filled = P.extract(frame)
    assert filled >= 56, filled
    full = P.fill(r)
    err = 0.0
    for i, c in enumerate(full):
        e = ramp(i / 63.0)
        err = max(err, max(abs(c[k] - e[k]) for k in range(3)))
    assert err < 24, "ramp recovered with max error %d" % err
    print("  ramp recovered: %d/64 bins filled, max channel error %d (chroma is 4:2:2 + 8-bit rounding)" % (filled, err))
    flat = make_frame(spread=False)
    _, f2 = P.extract(flat)
    assert f2 <= 2, f2
    print("  flat scene: %d bins filled -> palextract warns / rejects below --min-bins" % f2)
    with tempfile.TemporaryDirectory() as td:
        open(os.path.join(td, "frame_pal05.bin"), "wb").write(frame)
        open(os.path.join(td, "frame_pal09.bin"), "wb").write(flat)
        out = os.path.join(td, "palette_lut.c")
        sys.argv = ["palextract", td, "--out", out]
        P.main()
        txt = open(out).read()
        assert "palette_lut_valid[15] = { 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 }" in txt, txt[:300]
        assert txt.count("\t{ ") == 15
    print("  generated table: palette 5 valid, flat palette 9 rejected: OK")
    print("ALL PALETTE CAPTURE TESTS: PASS")


if __name__ == "__main__":
    main()
