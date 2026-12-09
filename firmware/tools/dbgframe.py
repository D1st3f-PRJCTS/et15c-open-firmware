#!/usr/bin/env python3
"""
Read a debug dump of the camera (Settings -> About -> Diagnostics -> MENU "Дамп кадру": ET15C/DBG_<NNNN>.BIN, app.c app_debug_dump)
and show what the module really sends:

  * the DEFE output (the picture the screen showed)                         -> <out>_defe.png
  * the YUV422 picture decoded with each of the four byte orders            -> <out>_yuv_UYVY.png ... (same nearest scaling as
    the DEFE: 192 x 256 -> 320 x 427), and the mean error of each against the DEFE output (the right order is ~0)
  * the learned palette ramps (15 x 64, cold left)                          -> <out>_ramps.png
  * the camera's own verdict (YUV order, errors) from the header

Usage: tools/dbgframe.py DBG_0001.BIN [out_prefix]      (Python 3, standard library only)
"""
import struct
import sys
import zlib

ORDERS = {0: ("UYVY", (0, 1, 2, 3)), 1: ("YUYV", (1, 0, 3, 2)), 2: ("VYUY", (2, 1, 0, 3)), 3: ("YVYU", (3, 0, 1, 2))}   # U, Y0, V, Y1


def png(path, w, h, rgb):
    raw = b"".join(b"\x00" + bytes(rgb[y * w * 3:(y + 1) * w * 3]) for y in range(h))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                           chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def clamp(v):
    return 0 if v < 0 else 255 if v > 255 else v


def yuv_to_rgb(yuv, order):
    """the module picture (192 x 256 YUV422 at +0x19600 of the frame) -> 320 x 427 RGB, DEFE-like nearest scaling, BT.601 CSC"""
    ou, oy0, ov, oy1 = ORDERS[order][1]
    out = bytearray(320 * 427 * 3)
    for oy in range(427):
        iy = min(255, oy * 256 // 427)
        row = iy * 384
        for ox in range(320):
            ix = min(191, ox * 192 // 320)
            pair = row + (ix & ~1) * 2
            y = yuv[pair + (oy1 if ix & 1 else oy0)] - 16
            u = yuv[pair + ou] - 128
            v = yuv[pair + ov] - 128
            o = (oy * 320 + ox) * 3
            out[o] = clamp((298 * y + 409 * v + 128) >> 8)
            out[o + 1] = clamp((298 * y - 100 * u - 208 * v + 128) >> 8)
            out[o + 2] = clamp((298 * y + 516 * u + 128) >> 8)
    return out


def main():
    d = open(sys.argv[1], "rb").read()
    pre = sys.argv[2] if len(sys.argv) > 2 else sys.argv[1].rsplit(".", 1)[0]
    h = struct.unpack_from("<16I", d, 0)
    assert h[0] == 0x35315445 and h[1] == 0x31474244, "not an ET15C debug dump"
    raw_n, lut_n, out_n = h[11], h[12], h[13]
    raw = d[64:64 + raw_n]
    lut = struct.unpack_from("<%dH" % (lut_n // 2), d, 64 + raw_n)
    argb = d[64 + raw_n + lut_n:64 + raw_n + lut_n + out_n]
    print("palette %d, learned mask %#06x, DEFE input format %#x; the camera's YUV order check: %s, errors x10 %s" % (
        h[3], h[4], h[10], ORDERS[h[5]][0] if h[5] < 4 else "not done", list(h[6:10])))
    defe = bytearray(320 * 427 * 3)
    for i in range(320 * 427):
        defe[3 * i], defe[3 * i + 1], defe[3 * i + 2] = argb[4 * i + 2], argb[4 * i + 1], argb[4 * i]
    png(pre + "_defe.png", 320, 427, defe)
    yuv = raw[0x19600:0x19600 + 192 * 256 * 2]
    for k, (name, _) in ORDERS.items():
        rgb = yuv_to_rgb(yuv, k)
        err = sum(abs(a - b) for a, b in zip(rgb[::7], defe[::7])) / (len(rgb[::7]))
        png("%s_yuv_%s.png" % (pre, name), 320, 427, rgb)
        print("  %s: mean |RGB - DEFE output| %.1f%s" % (name, err, "   <- DEFE input 0x112 configures this one" if k == (h[10] & 3) else ""))
    ramps = bytearray(64 * 4 * 15 * 12 * 3)
    for p in range(15):
        for i in range(64):
            c = lut[p * 64 + i] if h[4] & (1 << p) else 0
            rgb = ((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31
            for yy in range(12):
                for xx in range(4):
                    o = ((p * 12 + yy) * 256 + i * 4 + xx) * 3
                    ramps[o:o + 3] = bytes(rgb)
    png(pre + "_ramps.png", 256, 15 * 12, ramps)
    print("written %s_defe.png, %s_yuv_*.png, %s_ramps.png" % (pre, pre, pre))


if __name__ == "__main__":
    main()
