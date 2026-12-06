#!/usr/bin/env python3
"""mkapp.py <in.bin> <out.app> [--load 0x80080000] [--entry 0x80080000] [--build STRING]

Application image for the SD-boot SPL (fw/spl/spl.c): 512-byte header + payload (zero padded to a multiple
of 512). The file is written to the card at LBA 64 (byte 32768); the payload therefore starts at LBA 65.

  0x00 "ET15APP1"          0x08 header version (1)      0x0C load address     0x10 entry address
  0x14 payload length      0x18 payload CRC32 (zlib)    0x1C header CRC32 over bytes 0x00..0x1B + 0x20..0x3F
  0x20 build id (32 bytes, NUL padded)                  0x40.. zero

Limits (SPL: LBA 65..2047; host tools sdw/mkapp CLI: LBA 65..2039, the rest is reserved for settings): payload in LBA 65..2047 (1983 blocks = 1015296 bytes), load address
in 0x80010000.., load + length <= 0x81800000, entry word aligned inside the payload.
"""
import argparse
import os
import struct
import subprocess
import sys
import time
import zlib

APP_LBA = 64
APP_MAX_BLOCKS = 1983          # what the SPL can load: LBA 65..2047
APP_HOST_MAX_BLOCKS = 1975     # what the host tools write: LBA 65..2039; 2040..2047 stay free (settings copies at 2044/2046)
LOAD_MIN, LOAD_MAX = 0x80010000, 0x81800000
MAGIC = b"ET15APP1"


def header_crc(h: bytes) -> int:
    return zlib.crc32(h[0x20:0x40], zlib.crc32(h[0x00:0x1C], 0)) & 0xFFFFFFFF


def build_app(payload: bytes, load=0x80080000, entry=0x80080000, build=b"") -> bytes:
    n = len(payload)
    blocks = (n + 511) // 512
    if n == 0 or blocks > APP_MAX_BLOCKS:
        raise ValueError("payload %d bytes: must be 1..%d" % (n, APP_MAX_BLOCKS * 512))
    if load & 3 or load < LOAD_MIN or load + n > LOAD_MAX:
        raise ValueError("bad load address 0x%08x for %d bytes" % (load, n))
    if entry & 3 or not load <= entry < load + n:
        raise ValueError("entry 0x%08x outside the payload" % entry)
    h = bytearray(512)
    h[0:8] = MAGIC
    struct.pack_into("<IIIII", h, 8, 1, load, entry, n, zlib.crc32(payload) & 0xFFFFFFFF)
    h[0x20:0x40] = build[:31].ljust(32, b"\0")
    struct.pack_into("<I", h, 0x1C, header_crc(bytes(h)))
    return bytes(h) + payload.ljust(blocks * 512, b"\0")


def decode_header(h: bytes):
    """-> dict, or raises ValueError with the reason (same checks as the SPL, minus the range limits)"""
    if len(h) < 0x40 or h[0:8] != MAGIC:
        raise ValueError("no ET15APP1 magic")
    ver, load, entry, n, crc, hcrc = struct.unpack_from("<IIIIII", h, 8)
    d = dict(version=ver, load=load, entry=entry, length=n, crc=crc, hdr_crc=hcrc,
             build=h[0x20:0x40].split(b"\0")[0].decode("ascii", "replace"),
             hdr_crc_ok=(hcrc == header_crc(h) and ver == 1))
    return d


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("src")
    ap.add_argument("dst")
    ap.add_argument("--load", type=lambda x: int(x, 0), default=0x80080000)
    ap.add_argument("--entry", type=lambda x: int(x, 0), default=None)
    ap.add_argument("--build", default=None)
    a = ap.parse_args()
    payload = open(a.src, "rb").read()
    build = a.build
    if build is None:
        try:
            rev = subprocess.check_output(["git", "-C", os.path.dirname(os.path.abspath(a.src)), "rev-parse",
                                           "--short", "HEAD"], stderr=subprocess.DEVNULL).decode().strip()
        except Exception:                                           # noqa: BLE001
            rev = "nogit"
        build = "%s %s %s" % (os.path.basename(a.src), rev, time.strftime("%Y%m%d-%H%M"))
    if (len(payload) + 511) // 512 > APP_HOST_MAX_BLOCKS:
        sys.exit("mkapp: payload %d bytes exceeds the host limit of %d blocks (LBA 2040.. is reserved for settings)" % (len(payload), APP_HOST_MAX_BLOCKS))
    img = build_app(payload, a.load, a.entry if a.entry is not None else a.load, build.encode("ascii", "replace"))
    open(a.dst, "wb").write(img)
    d = decode_header(img[:512])
    print("%s: payload %d bytes (%d blocks, LBA 65..%d), load 0x%08x entry 0x%08x crc 0x%08x, header crc 0x%08x, "
          "build '%s'" % (a.dst, d["length"], (d["length"] + 511) // 512, 64 + (d["length"] + 511) // 512,
                           d["load"], d["entry"], d["crc"], d["hdr_crc"], d["build"]))


if __name__ == "__main__":
    sys.exit(main())
