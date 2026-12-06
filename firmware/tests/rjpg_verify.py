#!/usr/bin/env python3
"""
Offline verification of the radiometric JPEG writer (src/jpeg.c + src/rjpg.c) with an independent reader: Image-ExifTool.

  1. builds out/rjpg_host_test (host C build of the writer), synthetic frames (full -20..550 C ramp, random incl. out-of-range, flat)
  2. `exiftool -FLIR:all` must show the tags (Planck R1/B/F/O/R2, Emissivity, ObjectDistance, temperatures, RawThermalImage, CameraModel ...)
  3. RawThermalImage extracted by exiftool (a PNG) -> counts (FLIR byte order) -> the standard FLIR raw -> temperature formula (the one of
     flirimageextractor / ThermImageJ, with every term: emissivity, distance, atmosphere, window) fed ONLY with the values exiftool printed
     -> compared pixel by pixel with the source plane (T = raw / 64 - 50 C): max error must stay < 0.05 C over -20..550 C
  4. the visible JPEG decodes (Pillow, when available) and matches the source picture (PSNR)
exiftool: $EXIFTOOL, `exiftool` in PATH, or perl + /tmp/et/Image-ExifTool-*/exiftool. Skipped (with a notice) when none is found.
"""
import glob
import json
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.abspath(os.path.join(HERE, ".."))
OUT = os.path.join(FW, "out", "rjpg")


def find_exiftool():
    if os.environ.get("EXIFTOOL"):
        return os.environ["EXIFTOOL"].split()
    if shutil.which("exiftool"):
        return ["exiftool"]
    for p in sorted(glob.glob("/tmp/et/Image-ExifTool-*/exiftool")):
        return ["perl", p]
    return None


def build():
    os.makedirs(OUT, exist_ok=True)
    exe = os.path.join(FW, "out", "rjpg_host_test")
    subprocess.check_call(["cc", "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Wno-unused-parameter", "-fsanitize=address,undefined",
                           "-I" + os.path.join(FW, "src"), os.path.join(HERE, "rjpg_host_test.c"), os.path.join(FW, "src", "rjpg.c"),
                           os.path.join(FW, "src", "jpeg.c"), "-o", exe])
    return exe


def frames():
    n = 192 * 256
    ramp = [1920 + i * (38400 - 1920) // (n - 1) for i in range(n)]               # every temperature -20 .. 550 C
    rnd = random.Random(3)
    wide = [rnd.randrange(0, 65536) if rnd.random() < 0.15 else rnd.randrange(1920, 38401) for _ in range(n)]
    flat = [(25 + 50) * 64] * n
    # all 36481 module counts of -20..550 C at least once
    allc = list(range(1920, 38401)) + [rnd.randrange(1920, 38401) for _ in range(n - 36481)]
    return {"ramp": ramp, "wide": wide, "flat": flat, "allcounts": allc}


def picture(kind):
    """320 x 427 test picture: smooth gradient, a hot blob, thin lines and text-like edges"""
    px = []
    for y in range(427):
        for x in range(320):
            r = int(255 * x / 319)
            g = int(255 * y / 426)
            b = 128 + int(100 * math.sin(x / 9.0) * math.cos(y / 11.0))
            if (x // 8 + y // 8) % 7 == 0 and 100 < y < 200:
                r, g, b = 255, 255, 255
            if abs(x - 160) < 2 or abs(y - 300) < 1:
                r, g, b = 0, 0, 0
            px.append(0xFF000000 | (r << 16) | (g << 8) | b)
    return px


def png_counts(png):
    """16-bit grey PNG -> list of u16 (raw bytes as stored: low byte first = FLIR order)"""
    assert png[:8] == b"\x89PNG\r\n\x1a\n"
    p, idat, w, h = 8, b"", 0, 0
    while p < len(png):
        ln, typ = struct.unpack_from(">I4s", png, p)
        body = png[p + 8:p + 8 + ln]
        crc = struct.unpack_from(">I", png, p + 8 + ln)[0]
        assert zlib.crc32(typ + body) & 0xFFFFFFFF == crc, "PNG chunk CRC " + typ.decode()
        if typ == b"IHDR":
            w, h, depth, ctype = struct.unpack_from(">IIBB", body)
            assert (depth, ctype) == (16, 0)
        elif typ == b"IDAT":
            idat += body
        p += 12 + ln
    raw = zlib.decompress(idat)
    assert len(raw) == h * (1 + 2 * w)
    out = []
    for y in range(h):
        row = raw[y * (1 + 2 * w):(y + 1) * (1 + 2 * w)]
        assert row[0] == 0
        out += [row[1 + 2 * x] | (row[2 + 2 * x] << 8) for x in range(w)]
    return out, w, h


def flir_temp(raw, t):
    """flirimageextractor.raw2temp (the widely used FLIR formula), inputs exactly as exiftool printed them"""
    E, OD, RTemp, ATemp, IRWTemp, IRT, RH = t["E"], t["OD"], t["RTemp"], t["ATemp"], t["IRWTemp"], t["IRT"], t["RH"]
    PR1, PR2, PB, PF, PO = t["R1"], t["R2"], t["B"], t["F"], t["O"]
    ATA1, ATA2, ATB1, ATB2, ATX = t["A1"], t["A2"], t["B1"], t["B2"], t["X"]
    emiss_wind = 1 - IRT
    refl_wind = 0
    h2o = (RH / 100) * math.exp(1.5587 + 0.06939 * ATemp - 0.00027816 * ATemp ** 2 + 0.00000068455 * ATemp ** 3)
    tau1 = ATX * math.exp(-math.sqrt(OD / 2) * (ATA1 + ATB1 * math.sqrt(h2o))) + (1 - ATX) * math.exp(-math.sqrt(OD / 2) * (ATA2 + ATB2 * math.sqrt(h2o)))
    tau2 = tau1
    raw_refl1 = PR1 / (PR2 * (math.exp(PB / (RTemp + 273.15)) - PF)) - PO
    raw_refl1_attn = (1 - E) / E * raw_refl1
    raw_atm1 = PR1 / (PR2 * (math.exp(PB / (ATemp + 273.15)) - PF)) - PO
    raw_atm1_attn = (1 - tau1) / E / tau1 * raw_atm1
    raw_wind = PR1 / (PR2 * (math.exp(PB / (IRWTemp + 273.15)) - PF)) - PO
    raw_wind_attn = emiss_wind / E / tau1 / IRT * raw_wind
    raw_refl2_attn = refl_wind / E / tau1 / IRT * raw_refl1
    raw_atm2 = raw_atm1
    raw_atm2_attn = (1 - tau2) / E / tau1 / IRT / tau2 * raw_atm2
    raw_obj = (raw / E / tau1 / IRT / tau2 - raw_atm1_attn - raw_atm2_attn - raw_wind_attn - raw_refl1_attn - raw_refl2_attn)
    return PB / math.log(PR1 / (PR2 * (raw_obj + PO)) + PF) - 273.15


def num(s):
    return float(str(s).split()[0])


def main():
    et = find_exiftool()
    if not et:
        print("rjpg_verify: exiftool not found (set EXIFTOOL or put Image-ExifTool in /tmp/et) - SKIPPED")
        return 0
    exe = build()
    try:
        from PIL import Image
    except ImportError:
        Image = None
    argb = picture("a")
    open(os.path.join(OUT, "argb.bin"), "wb").write(struct.pack("<%dI" % len(argb), *argb))
    worst_all = 0.0
    for name, counts in frames().items():
        plane = os.path.join(OUT, name + ".plane")
        jpg = os.path.join(OUT, name + ".jpg")
        open(plane, "wb").write(struct.pack("<%dH" % len(counts), *counts))
        r = subprocess.run([exe, plane, os.path.join(OUT, "argb.bin"), jpg, "95", "100"], capture_output=True, text=True)
        assert r.returncode == 0, (name, r.returncode, r.stdout, r.stderr)
        tags = json.loads(subprocess.check_output(et + ["-j", "-n", "-FLIR:all", jpg]))[0]
        pr = json.loads(subprocess.check_output(et + ["-j", "-FLIR:all", jpg]))[0]            # print-converted (what readers parse)
        for k in ("PlanckR1", "PlanckB", "PlanckF", "PlanckO", "PlanckR2", "Emissivity", "ObjectDistance", "ReflectedApparentTemperature",
                  "AtmosphericTemperature", "IRWindowTemperature", "IRWindowTransmission", "RelativeHumidity", "CameraModel",
                  "RawThermalImageWidth", "RawThermalImageHeight", "RawThermalImageType", "DateTimeOriginal"):
            assert k in pr, ("tag missing: " + k, sorted(pr))
        assert pr["RawThermalImageType"] == "PNG" and (pr["RawThermalImageWidth"], pr["RawThermalImageHeight"]) == (192, 256), pr
        png = subprocess.check_output(et + ["-b", "-RawThermalImage", jpg])
        cnt, w, h = png_counts(png)
        # the readers get the values as exiftool PRINTS them (8 significant digits, temperatures in C): use those
        t = dict(E=num(pr["Emissivity"]), OD=num(pr["ObjectDistance"]), RTemp=num(pr["ReflectedApparentTemperature"]),
                 ATemp=num(pr["AtmosphericTemperature"]), IRWTemp=num(pr["IRWindowTemperature"]), IRT=num(pr["IRWindowTransmission"]),
                 RH=num(pr["RelativeHumidity"]), R1=num(pr["PlanckR1"]), R2=num(pr["PlanckR2"]), B=num(pr["PlanckB"]), F=num(pr["PlanckF"]),
                 O=num(pr["PlanckO"]), A1=num(pr["AtmosphericTransAlpha1"]), A2=num(pr["AtmosphericTransAlpha2"]),
                 B1=num(pr["AtmosphericTransBeta1"]), B2=num(pr["AtmosphericTransBeta2"]), X=num(pr["AtmosphericTransX"]))
        worst, n_in = 0.0, 0
        cache = {}
        for c, m in zip(cnt, counts):
            if not 1920 <= m <= 38400:
                continue
            n_in += 1
            if c not in cache:
                cache[c] = flir_temp(c, t)
            worst = max(worst, abs(cache[c] - (m / 64.0 - 50.0)))
        assert worst < 0.05, "%s: max error %.4f C" % (name, worst)
        worst_all = max(worst_all, worst)
        extra = ""
        if Image:
            im = Image.open(jpg).convert("RGB")
            assert im.size == (320, 427)
            src = Image.new("RGB", (320, 427))
            src.putdata([((p >> 16) & 255, (p >> 8) & 255, p & 255) for p in argb])
            se = sum((a - b) ** 2 for pa, pb in zip(im.getdata(), src.getdata()) for a, b in zip(pa, pb))
            mse = se / (320 * 427 * 3)
            psnr = 99.0 if mse == 0 else 10 * math.log10(255 * 255 / mse)
            assert psnr > 30, psnr
            extra = ", JPEG decodes (Pillow) PSNR %.1f dB" % psnr
        print("   %-9s exiftool -FLIR:all ok (%d tags), %d px in -20..550 C: max error %.4f C%s" % (name, len(pr), n_in, worst, extra))
    print("rjpg_verify: ALL OK (worst %.4f C, limit 0.05 C)" % worst_all)
    print("   sample tags:", json.dumps({k: pr[k] for k in ("PlanckR1", "PlanckB", "PlanckF", "PlanckO", "PlanckR2", "Emissivity",
                                                                "ObjectDistance", "CameraModel")}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
