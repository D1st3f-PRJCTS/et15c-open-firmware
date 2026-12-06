#!/usr/bin/env python3
"""mkspl.py <in.bin> <out.sunxi> - eGON.BT0 image (length 0x2000, checksum with the 0x5F0A6C39 stamp), the same
header/length/checksum rule as sdboot/tools/mkegon.py (proven with the BROM on the device)."""
import struct
import sys

STAMP = 0x5F0A6C39
LENGTH = 0x2000
CODE_MAX = 0x2000


def egon_checksum(img: bytes) -> int:
    b = bytearray(img)
    b[0x0C:0x10] = struct.pack("<I", STAMP)
    return sum(struct.unpack("<%dI" % (len(b) // 4), bytes(b))) & 0xFFFFFFFF


def main():
    src, dst = sys.argv[1], sys.argv[2]
    raw = open(src, "rb").read()
    if len(raw) > CODE_MAX:
        raise SystemExit("image %d bytes > %d" % (len(raw), CODE_MAX))
    if raw[4:12] != b"eGON.BT0":
        raise SystemExit("missing eGON.BT0 magic")
    img = bytearray(raw.ljust(LENGTH, b"\0"))
    img[0x10:0x14] = struct.pack("<I", LENGTH)
    img[0x0C:0x10] = struct.pack("<I", egon_checksum(bytes(img)))
    open(dst, "wb").write(bytes(img))
    print("%s: code %d bytes, image %d bytes, checksum 0x%08x" %
          (dst, len(raw), len(img), struct.unpack_from("<I", img, 0x0C)[0]))


if __name__ == "__main__":
    main()
