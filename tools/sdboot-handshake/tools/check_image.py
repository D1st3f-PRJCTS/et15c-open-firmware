#!/usr/bin/env python3
"""check_image.py [--ref fel-sdboot.sunxi] image.sunxi... - static validation of the SD boot images:
 * eGON.BT0 magic, jump at 0x00, length == file size == 0x2000, checksum recomputed independently
 * header bytes 0x00..0x2F identical to the reference fel-sdboot.sunxi (except the checksum)
 * the FEL-return epilogue (mrc/tst/moveq) equals the fel-sdboot.S _main bytes
 * no 32-bit word anywhere in the image that points into SPI0 (0x01C05000..0x01C05FFF)
 * no BL to a target outside the image (no libgcc / external calls)"""
import struct
import sys

STAMP = 0x5F0A6C39


def checksum(img):
    b = bytearray(img)
    b[0x0C:0x10] = struct.pack("<I", STAMP)
    return sum(struct.unpack("<%dI" % (len(b) // 4), bytes(b))) & 0xFFFFFFFF


def check(path, ref):
    img = open(path, "rb").read()
    errs = []
    if len(img) != 0x2000:
        errs.append("size %d != 8192" % len(img))
    if img[4:12] != b"eGON.BT0":
        errs.append("bad magic")
    if struct.unpack_from("<I", img, 0)[0] != 0xEA000006:
        errs.append("word0 is not 'b 0x20'")
    if struct.unpack_from("<I", img, 0x10)[0] != len(img):
        errs.append("length field != file size")
    if struct.unpack_from("<I", img, 0x0C)[0] != checksum(img):
        errs.append("checksum mismatch")
    if ref is not None:
        if img[0:0x0C] != ref[0:0x0C] or img[0x10:0x30] != ref[0x10:0x30]:
            errs.append("header 0x00..0x2F differs from reference (outside checksum field)")
        # fel-sdboot _main: mrc p15,0,r0,c1,c0,0 ; tst r0,#0x2000 ; moveq lr,#0x20
        needle = ref[0x30:0x3C]
        if needle not in img:
            errs.append("fel-sdboot epilogue bytes (mrc/tst/moveq) not found")
        elif img.count(needle) != 1:
            errs.append("epilogue found %d times" % img.count(needle))
    code_end = max(i for i, v in enumerate(img) if v) + 1
    for off in range(0, len(img) & ~3, 4):
        w = struct.unpack_from("<I", img, off)[0]
        if 0x01C05000 <= w <= 0x01C05FFF:
            errs.append("word 0x%08x at 0x%x points into SPI0" % (w, off))
        # BL (cond=always) targets must stay inside the code
        if off >= 0x30 and (w >> 24) == 0xEB:
            imm = w & 0xFFFFFF
            if imm & 0x800000:
                imm -= 1 << 24
            tgt = off + 8 + imm * 4
            if not (0x30 <= tgt < code_end):
                errs.append("bl at 0x%x leaves the image (0x%x)" % (off, tgt))
    print("%-34s %s" % (path.split("/")[-1], "OK" if not errs else "FAIL: " + "; ".join(errs)),
          "(checksum 0x%08x, code end 0x%x)" % (struct.unpack_from("<I", img, 0x0C)[0], code_end))
    return not errs


def main():
    args = sys.argv[1:]
    ref = None
    if args[:1] == ["--ref"]:
        ref = open(args[1], "rb").read()
        args = args[2:]
    ok = all([check(p, ref) for p in args])
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
