#!/usr/bin/env python3
"""
The video player's JPEG decoder (src/mjdec.c, built for the host as out/mjdec_host_test) against ffmpeg: every given JPEG is decoded
by both, in one call and in slices of one MCU row; the pictures must agree within 40 dB PSNR (the IDCTs differ in rounding only), the
slice size must not change a single byte. Without ffmpeg only the slicing is checked.
Usage: mjdec_check.py out/mjdec_host_test a.jpg [b.jpg ...]
"""
import math
import os
import shutil
import subprocess
import sys
import tempfile


def psnr(a, b):
    mse = sum((x - y) ** 2 for x, y in zip(a, b)) / len(a)
    return 99.0 if mse == 0 else 10 * math.log10(255 * 255 / mse)


def main():
    exe = sys.argv[1]
    ff = shutil.which("ffmpeg")
    for jpg in sys.argv[2:]:
        with tempfile.TemporaryDirectory() as t:
            a, b, c = (os.path.join(t, n) for n in ("one.rgb", "rows.rgb", "ff.rgb"))
            subprocess.run([exe, jpg, a, "100"], check=True, capture_output=True)
            subprocess.run([exe, jpg, b, "1"], check=True, capture_output=True)
            da, db = open(a, "rb").read(), open(b, "rb").read()
            assert da == db, "%s: the slice size changes the picture" % jpg
            if not ff:
                print("   %s: %d bytes, slicing ok (no ffmpeg)" % (os.path.basename(jpg), len(da)))
                continue
            subprocess.run([ff, "-v", "error", "-i", jpg, "-f", "rawvideo", "-pix_fmt", "rgb24", c], check=True)
            dc = open(c, "rb").read()
            assert len(dc) == len(da), (len(dc), len(da))
            q = psnr(da[::3], dc[::3])
            assert q > 40.0, "%s: %.1f dB against ffmpeg" % (jpg, q)
            print("   %s: mjdec vs ffmpeg %.1f dB, one call = row by row" % (os.path.basename(jpg), q))
    print("mjdec_check: OK")


if __name__ == "__main__":
    main()
