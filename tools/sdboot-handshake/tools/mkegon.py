#!/usr/bin/env python3
"""mkegon.py <in.bin> <out.sunxi> - turn the linked raw image (header @0, code @0x30) into a valid
eGON.BT0 SD boot image: length = 0x2000 (same as sunxi-tools fel-sdboot.sunxi), zero padded, checksum =
sum of all 32-bit LE words with the stamp 0x5F0A6C39 in the checksum field (mksunxiboot / mkimage sunxi_egon)."""
import struct
import sys

STAMP = 0x5F0A6C39
LENGTH = 0x2000
CODE_MAX = 0x1800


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
