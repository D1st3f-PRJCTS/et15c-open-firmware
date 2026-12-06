#!/usr/bin/env python3
"""ET15C FEL SD writer - host side (Python 3, Linux/Windows).

Loads out/sdw.bin (fw/sdw/sdw.c) into DRAM, passes a parameter block, runs it with
`sunxi-fel exe` and reads back the status block. The payload initialises the SD controller
SMHC0 + the card (the service microSD inside the device) and reads/writes 512-byte blocks.

sunxi-fel is taken from --fel, $SUNXI_FEL, else <fw>/../sunxi-fel(.exe), else next to this file / in the current directory.
Only these sunxi-fel commands are used: write, read, exe, fill.

    sdw.py load                      upload out/sdw.bin to 0x80100000 (and verify)
    sdw.py info                      init the card, print OCR/CID/CSD/capacity
    sdw.py read LBA N FILE           read N blocks starting at LBA into FILE
    sdw.py write-boot0 IMAGE         back up LBA 16..31, write an 8192-byte eGON.BT0 image at
                                     LBA 16 (byte offset 8192), read it back, compare
    sdw.py restore-boot0 BACKUP      write a backup (8192 bytes) back to LBA 16 and verify
    sdw.py install-spl IMAGE         = write-boot0 for out/spl.sunxi (the SD-boot SPL), with backup + verify
    sdw.py install-app IMAGE         write out/m3.app (header + payload) at LBA 64, verify by read-back
    sdw.py info-app [--verify]       read the app header at LBA 64 and decode it (--verify: also the payload CRC)
    sdw.py stage-a [--stage-a FILE]  Stage A (DRAM + 408 MHz) over FEL, same as `dbg.py stage-a`, so this file + sunxi-fel is all that is needed
    sdw.py install-layout [--check]  put the file-based boot layout on a card that already holds photos: loader at LBA 64, raw OS copy at
                                     LBA 256, SPL at LBA 16 (last), boot-attempt record at LBA 2047 cleared; refuses unless partition 1
                                     starts at LBA >= 2048 and nothing overlaps LBA 16..2047; LBA 0..2047 are backed up first

Run Stage A first (fw/dbg/dbg.py stage-a). Every sunxi-fel command is echoed.
"""
import argparse
import os
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.abspath(os.path.join(HERE, ".."))

# ---- mirror of sdw.h ----
SDW_CODE_BASE = 0x80100000
SDW_PARAM_ADDR = 0x80140000
SDW_STATUS_ADDR = 0x80141000
SDW_BUF_A = 0x80200000
SDW_BUF_B = 0x80300000
SDW_MAX_BLOCKS = 2048
SDW_PARAM_MAGIC = 0x50574453
SDW_STATUS_MAGIC = 0x53574453
SDW_WRITE_CONFIRM = 0xA5C3E1F0
OP_INFO, OP_READ, OP_WRITE = 0, 1, 2
F_SLOW = 1
STAGES = ["timer", "pins", "reset", "clk400", "upclk", "cmd0", "cmd8", "acmd41", "cmd2", "cmd3",
          "cmd9", "cmd7", "cmd16", "clk-up", "op", "data", "prog", "readback", "compare"]
ERRS = {1: "timeout", 2: "controller error bits (RINT)", 3: "card busy timeout", 4: "controller reset timeout",
        5: "exe time budget exhausted", 6: "data error / compare mismatch", 7: "bad", 8: "card refused",
        9: "bad parameter block"}
STATUS_LEN = 0x200
BOOT0_LBA, BOOT0_BLOCKS, BOOT0_BYTES = 16, 16, 8192
CHUNK_BLOCKS = 256
STAMP = 0x5F0A6C39
APP_LBA = 64
sys.path.insert(0, os.path.join(FW_DIR, "spl"))
try:
    import mkapp                                                   # noqa: E402  (header format, CRC rule)
except ImportError:                                                # sdw.py copied alone (Windows kit): the same rules, built in
    import types
    import zlib as _zlib

    def _hdr_crc(h):
        return _zlib.crc32(h[0x20:0x40], _zlib.crc32(h[0x00:0x1C], 0)) & 0xFFFFFFFF

    def _decode_header(h):
        if len(h) < 0x40 or h[0:8] != b"ET15APP1":
            raise ValueError("no ET15APP1 magic")
        ver, load, entry, n, crc, hcrc = struct.unpack_from("<IIIIII", h, 8)
        return dict(version=ver, load=load, entry=entry, length=n, crc=crc, hdr_crc=hcrc,
                    build=h[0x20:0x40].split(b"\0")[0].decode("ascii", "replace"), hdr_crc_ok=(hcrc == _hdr_crc(h) and ver == 1))

    mkapp = types.SimpleNamespace(decode_header=_decode_header, APP_HOST_MAX_BLOCKS=1975, APP_MAX_BLOCKS=1983,
                                  LOAD_MIN=0x80010000, LOAD_MAX=0x81800000)


def find_fel(cli=None):
    cands = []
    if cli:
        cands.append(cli)
    if os.environ.get("SUNXI_FEL"):
        cands.append(os.environ["SUNXI_FEL"])
    cands += [os.path.join(FW_DIR, "..", "sunxi-fel.exe"), os.path.join(FW_DIR, "..", "sunxi-fel"),
              os.path.join(HERE, "sunxi-fel.exe"), os.path.join(HERE, "sunxi-fel"),                    # a kit folder (tools/mkkit.py)
              os.path.join(os.getcwd(), "sunxi-fel.exe"), os.path.join(os.getcwd(), "sunxi-fel")]
    for c in cands:
        if os.path.exists(c):
            return c
    return cands[0] if cli or os.environ.get("SUNXI_FEL") else cands[2]


class Fel:
    def __init__(self, path, dry=False):
        self.path, self.dry = path, dry

    def run(self, *args):
        cmd = [self.path] + [str(a) for a in args]
        print("$ " + " ".join(cmd), flush=True)
        if self.dry:
            return
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        txt = r.stdout.decode("utf-8", "replace")
        if txt.strip():
            sys.stdout.write(txt)
        if r.returncode != 0:
            raise RuntimeError("sunxi-fel failed (exit %d): %s" % (r.returncode, " ".join(cmd)))

    def write(self, addr, path):
        self.run("write", "0x%08x" % addr, path)

    def read(self, addr, n, path):
        self.run("read", "0x%08x" % addr, "0x%x" % n, path)
        if self.dry:
            return b"\0" * n
        with open(path, "rb") as f:
            return f.read()

    def exe(self, addr):
        self.run("exe", "0x%08x" % addr)

    def fill(self, addr, n, val):
        self.run("fill", "0x%08x" % addr, "0x%x" % n, "0x%02x" % val)


def build_params(op, lba=0, nblocks=0, buf_a=SDW_BUF_A, buf_b=SDW_BUF_B, budget_ms=0, flags=0,
                 confirm=0):
    return struct.pack("<9I", SDW_PARAM_MAGIC, op, lba, nblocks, buf_a, buf_b, budget_ms, flags, confirm)


def decode_status(raw):
    """-> dict (see fw/sdw/sdw.h struct sdw_status)"""
    w = struct.unpack("<%dI" % (len(raw) // 4), raw[:len(raw) // 4 * 4])
    st = {"magic": w[0], "version": w[1], "result": w[2], "stage": w[3], "op": w[4], "lba": w[5],
          "nblocks": w[6], "elapsed_us": w[7], "ocr": w[8], "rca": w[9], "ccs": w[10],
          "cid": w[11:15], "csd": w[15:19], "cap_blocks": w[19], "mismatches": w[20],
          "first_mismatch": w[21], "blocks_done": w[22], "last_rint": w[23], "last_star": w[24],
          "last_resp0": w[25], "done_magic": w[26], "step": w[27:51]}
    cl = w[51:51 + 64]
    n = w[51 + 64]
    st["cmdlog"] = [tuple(cl[i * 4:i * 4 + 4]) for i in range(16)]
    st["cmdlog_n"] = n
    return st


def describe_result(st):
    if st["magic"] != SDW_STATUS_MAGIC:
        return "no status block (payload not loaded / did not run?)"
    if st["done_magic"] != SDW_STATUS_MAGIC:
        return "payload started but did not finish (crash or FEL timeout)"
    r = st["result"]
    if r == 0:
        return "OK"
    stage, typ = r >> 24, r & 0xFF
    name = STAGES[stage] if stage < len(STAGES) else str(stage)
    return "FAILED at stage '%s': %s (result 0x%08x, last RINT 0x%08x, STAR 0x%08x)" % (
        name, ERRS.get(typ, typ), r, st["last_rint"], st["last_star"])


def cid_text(cid):
    b = b"".join(struct.pack(">I", x) for x in cid)
    name = b[3:8].decode("ascii", "replace")
    return "MID 0x%02x OID %s PNM '%s' PRV %d.%d PSN 0x%08x MDT %d/%02d" % (
        b[0], b[1:3].decode("ascii", "replace"), name, b[8] >> 4, b[8] & 15,
        struct.unpack(">I", b[9:13])[0], 2000 + ((b[13] & 15) << 4 | b[14] >> 4), b[14] & 15)


def print_status(st, verbose=False):
    print("  result: " + describe_result(st))
    if st["magic"] != SDW_STATUS_MAGIC:
        return
    steps = ["%s=%s" % (STAGES[i], "-" if v == 0xFFFFFFFF else ("ok" if v == 0 else "0x%x" % v))
             for i, v in enumerate(st["step"][:len(STAGES)])]
    print("  steps: " + " ".join(steps))
    if st["ocr"]:
        print("  OCR 0x%08x (%s)  RCA 0x%04x" % (st["ocr"], "SDHC/SDXC block addressing" if st["ccs"]
                                                  else "SDSC byte addressing", st["rca"]))
        print("  CID " + " ".join("%08x" % x for x in st["cid"]) + "  " + cid_text(st["cid"]))
        print("  CSD " + " ".join("%08x" % x for x in st["csd"]))
        print("  capacity: %d blocks = %.1f MiB" % (st["cap_blocks"], st["cap_blocks"] / 2048.0))
    print("  blocks done %d, mismatches %d, elapsed %.1f ms" % (st["blocks_done"], st["mismatches"],
                                                                 st["elapsed_us"] / 1000.0))
    if verbose or st["result"] != 0:
        n = st["cmdlog_n"]
        print("  last commands (idx|flags, arg, resp0, rint):")
        for k in range(max(0, n - 16), n):
            c = st["cmdlog"][k & 15]
            print("    CMD%-2d fl=0x%03x arg=0x%08x resp0=0x%08x rint=0x%08x" % (c[0] & 0xFF, c[0] >> 8, c[1], c[2], c[3]))


class Writer:
    def __init__(self, fel, session, verbose=False):
        self.fel, self.session, self.verbose = fel, session, verbose
        os.makedirs(session, exist_ok=True)

    def path(self, name):
        return os.path.join(self.session, name)

    def load(self, binpath):
        data = open(binpath, "rb").read()
        self.fel.write(SDW_CODE_BASE, binpath)
        rb = self.fel.read(SDW_CODE_BASE, len(data), self.path("sdw_readback.bin"))
        if not self.fel.dry and rb != data:
            raise RuntimeError("payload read-back mismatch")
        print("  payload loaded (%d bytes)" % len(data))

    def run(self, op, lba=0, nblocks=0, data=None, confirm=0, flags=0):
        """one exe; returns (status dict, data read back for OP_READ)"""
        pf = self.path("sdw_params.bin")
        with open(pf, "wb") as f:
            f.write(build_params(op, lba, nblocks, flags=flags, confirm=confirm))
        self.fel.fill(SDW_STATUS_ADDR, 0x100, 0)
        self.fel.write(SDW_PARAM_ADDR, pf)
        if data is not None:
            df = self.path("sdw_data_in.bin")
            with open(df, "wb") as f:
                f.write(data)
            self.fel.write(SDW_BUF_A, df)
        self.fel.exe(SDW_CODE_BASE)
        raw = self.fel.read(SDW_STATUS_ADDR, STATUS_LEN, self.path("sdw_status.bin"))
        st = decode_status(raw)
        out = None
        if op == OP_READ and (self.fel.dry or st["result"] == 0):
            out = self.fel.read(SDW_BUF_A, nblocks * 512, self.path("sdw_data_out.bin"))
        print_status(st, self.verbose)
        return st, out

    def ok(self, st):
        return self.fel.dry or (st["magic"] == SDW_STATUS_MAGIC and st["done_magic"] == SDW_STATUS_MAGIC
                                and st["result"] == 0)

    def read_blocks(self, lba, n):
        buf = b""
        while n > 0:
            c = min(n, CHUNK_BLOCKS)
            st, out = self.run(OP_READ, lba, c)
            if not self.ok(st):
                raise RuntimeError("read failed: " + describe_result(st))
            buf += out
            lba += c
            n -= c
        return buf


def check_boot0(img):
    """BROM boot0 image: exactly 8192 B, 'eGON.BT0' at offset 4, length field 8192, valid checksum"""
    if len(img) != BOOT0_BYTES:
        return "image is %d bytes, must be exactly %d" % (len(img), BOOT0_BYTES)
    if img[4:12] != b"eGON.BT0":
        return "no 'eGON.BT0' magic at offset 4"
    ck, ln = struct.unpack_from("<II", img, 0x0C)
    if ln != BOOT0_BYTES:
        return "header length field is %d, must be %d" % (ln, BOOT0_BYTES)
    w = list(struct.unpack("<%dI" % (BOOT0_BYTES // 4), img))
    w[3] = STAMP
    if sum(w) & 0xFFFFFFFF != ck:
        return "checksum mismatch (header 0x%08x, computed 0x%08x)" % (ck, sum(w) & 0xFFFFFFFF)
    return None


def write_blocks_verified(wr, lba, img):
    n = len(img) // 512
    st, _ = wr.run(OP_WRITE, lba, n, data=img, confirm=SDW_WRITE_CONFIRM)
    if not wr.ok(st):
        raise RuntimeError("write failed: " + describe_result(st))
    if not wr.fel.dry and st["mismatches"]:
        raise RuntimeError("payload read-back compare failed")
    # independent second pass: separate exe, card re-initialised, data read again
    back = wr.read_blocks(lba, n)
    if not wr.fel.dry and back != img:
        raise RuntimeError("host read-back mismatch after write")


def cmd_write_boot0(wr, a):
    img = open(a.image, "rb").read()
    bad = check_boot0(img)
    if bad:
        print("REFUSED: " + bad)
        return 2
    print("image OK: 8192 B eGON.BT0, checksum valid")
    old = wr.read_blocks(BOOT0_LBA, BOOT0_BLOCKS)
    bk = wr.path("boot0_backup_%s.bin" % time.strftime("%Y%m%d_%H%M%S"))
    with open(bk, "wb") as f:
        f.write(old)
    print("backup of LBA %d..%d saved: %s" % (BOOT0_LBA, BOOT0_LBA + BOOT0_BLOCKS - 1, bk))
    write_blocks_verified(wr, BOOT0_LBA, img)
    print("OK: boot0 written at LBA %d (byte offset %d), read back and compared. Backup: %s"
          % (BOOT0_LBA, BOOT0_LBA * 512, bk))
    return 0


def cmd_restore_boot0(wr, a):
    img = open(a.backup, "rb").read()
    if len(img) != BOOT0_BYTES:
        print("REFUSED: backup is %d bytes, must be exactly %d" % (len(img), BOOT0_BYTES))
        return 2
    write_blocks_verified(wr, BOOT0_LBA, img)
    print("OK: backup restored at LBA %d and verified" % BOOT0_LBA)
    return 0


def check_app_image(img, max_payload_blocks=None, load_addr=None):
    """-> header dict, or raises ValueError (same rules as the SPL); optional: payload block limit and the exact load address"""
    if len(img) < 1024 or len(img) % 512:
        raise ValueError("image is %d bytes: must be a multiple of 512 (header + payload)" % len(img))
    d = mkapp.decode_header(img[:512])
    if not d["hdr_crc_ok"]:
        raise ValueError("header CRC / version wrong")
    n = d["length"]
    blocks = (n + 511) // 512
    if len(img) != 512 + blocks * 512:
        raise ValueError("file size %d does not match payload length %d" % (len(img), n))
    if max_payload_blocks is not None and blocks > max_payload_blocks:
        raise ValueError("payload of %d blocks does not fit its area (%d blocks)" % (blocks, max_payload_blocks))
    if load_addr is not None and d["load"] != load_addr:
        raise ValueError("load address 0x%08x, expected 0x%08x (wrong image for this slot)" % (d["load"], load_addr))
    if max_payload_blocks is None and blocks > mkapp.APP_HOST_MAX_BLOCKS:
        raise ValueError("payload of %d blocks does not fit LBA 65..2039 (%d blocks; 2040.. reserved for settings)" % (blocks, mkapp.APP_HOST_MAX_BLOCKS))
    ld = d["load"]
    if ld & 3 or ld < mkapp.LOAD_MIN or ld + n > mkapp.LOAD_MAX or d["entry"] & 3 or not ld <= d["entry"] < ld + n:
        raise ValueError("load 0x%08x / entry 0x%08x / length %d out of range" % (ld, d["entry"], n))
    import zlib
    if zlib.crc32(img[512:512 + n]) & 0xFFFFFFFF != d["crc"]:
        raise ValueError("payload CRC32 does not match the header")
    return d


def cmd_install_app(wr, a):
    img = open(a.image, "rb").read()
    try:
        d = check_app_image(img)
    except ValueError as e:
        print("REFUSED: %s" % e)
        return 2
    n = len(img) // 512
    print("app image OK: build '%s', payload %d bytes at LBA 65..%d, load 0x%08x entry 0x%08x crc 0x%08x" % (
        d["build"], d["length"], APP_LBA + n - 1, d["load"], d["entry"], d["crc"]))
    old = wr.read_blocks(APP_LBA, n)
    bk = wr.path("app_backup_%s.bin" % time.strftime("%Y%m%d_%H%M%S"))
    with open(bk, "wb") as f:
        f.write(old)
    print("backup of LBA %d..%d saved: %s" % (APP_LBA, APP_LBA + n - 1, bk))
    write_blocks_verified(wr, APP_LBA, img)
    print("OK: app written at LBA %d, read back and compared (%d blocks). Backup: %s" % (APP_LBA, n, bk))
    return 0


def cmd_info_app(wr, a):
    hdr = wr.read_blocks(APP_LBA, 1)
    try:
        d = mkapp.decode_header(hdr)
    except ValueError as e:
        print("no application at LBA %d: %s" % (APP_LBA, e))
        return 1
    n = d["length"]
    print("app at LBA %d: build '%s'" % (APP_LBA, d["build"]))
    print("  payload %d bytes (%d blocks, LBA 65..%d), load 0x%08x entry 0x%08x" % (
        n, (n + 511) // 512, APP_LBA + (n + 511) // 512, d["load"], d["entry"]))
    print("  payload CRC32 0x%08x, header CRC32 0x%08x (%s)" % (d["crc"], d["hdr_crc"],
                                                              "ok" if d["hdr_crc_ok"] else "BAD"))
    if a.verify:
        import zlib
        blocks = (n + 511) // 512
        if blocks == 0 or blocks > mkapp.APP_MAX_BLOCKS:
            print("  payload length out of range, not verifying")
            return 1
        pay = wr.read_blocks(APP_LBA + 1, blocks)[:n]
        crc = zlib.crc32(pay) & 0xFFFFFFFF
        print("  payload CRC32 on the card 0x%08x: %s" % (crc, "OK" if crc == d["crc"] else "MISMATCH"))
        return 0 if crc == d["crc"] else 1
    return 0 if d["hdr_crc_ok"] else 1


# ============================================================ file-based boot layout (loader + raw OS copy + SPL)
LOADER_LBA, OS_LBA, RECORD_LBA = 64, 256, 2047
LOADER_MAX_BLOCKS = OS_LBA - LOADER_LBA                     # 192
OS_MAX_BLOCKS = 1024 - OS_LBA                               # header + payload up to LBA 1023: the first-boot expand parks a newer OS.BIN from LBA 1024 (R4)
LOADER_LOAD, OS_LOAD = 0x80010000, 0x80080000


def parse_mbr(b):
    """-> (valid, [(index, status, type, start, size), ...] for the non-empty entries)"""
    if len(b) < 512 or b[510] != 0x55 or b[511] != 0xAA:
        return False, []
    out = []
    for i in range(4):
        e = b[0x1BE + 16 * i:0x1BE + 16 * i + 16]
        st, typ, start, size = e[0], e[4], struct.unpack_from("<I", e, 8)[0], struct.unpack_from("<I", e, 12)[0]
        if typ:
            out.append((i + 1, st, typ, start, size))
    return True, out


def check_mbr(b):
    """-> list of reasons to refuse (empty = the raw area LBA 16..2047 is free of partitions)"""
    ok, parts = parse_mbr(b)
    bad = []
    if not ok:
        return ["no MBR signature 0x55AA at LBA 0 (a card without a partition table: the file system would start at LBA 0)"]
    if not parts:
        return ["the MBR has no partition"]
    if parts[0][0] != 1:
        bad.append("partition 1 is empty (the OS and the USB disk use partition 1)")
    for (i, st, typ, start, size) in parts:
        if typ == 0xEE:
            bad.append("partition %d is a GPT protective entry: GPT tables live in LBA 1..33, the SPL would destroy them" % i)
        if start < 2048:
            bad.append("partition %d (type 0x%02X) starts at LBA %d (< 2048): it overlaps the boot area LBA 16..2047" % (i, typ, start))
    return bad


def locate(path, name):
    """the given path, else next to sdw.py, else in the current directory (a kit copied to a Windows folder)"""
    for c in (path, os.path.join(HERE, name), os.path.join(os.getcwd(), name)):
        if c and os.path.exists(c):
            return c
    return path


def build_rev(d):
    w = d["build"].split()
    return w[1] if len(w) > 1 else "?"


def describe_boot_area(first_2048):
    """what the card holds in the boot area now (information only)"""
    out = []
    b0 = first_2048[16 * 512:16 * 512 + 16]
    out.append("LBA 16 : %s" % ("eGON.BT0 boot0 image" if b0[4:12] == b"eGON.BT0" else ("empty" if not any(first_2048[16 * 512:17 * 512]) else "something else")))
    h = first_2048[64 * 512:64 * 512 + 64]
    try:
        d = mkapp.decode_header(h)
        out.append("LBA 64 : ET15 image '%s' (load 0x%08x, %d bytes)" % (d["build"], d["load"], d["length"]))
    except ValueError:
        out.append("LBA 64 : %s" % ("empty" if not any(first_2048[64 * 512:65 * 512]) else "no ET15APP1 image"))
    out.append("LBA 256: %s" % ("empty" if not any(first_2048[256 * 512:257 * 512]) else "data (will be overwritten by the raw OS copy)"))
    for lba, nm in ((2040, "palette cache"), (2044, "settings A"), (2046, "settings B"), (2047, "boot record")):
        blk = first_2048[lba * 512:(lba + 1) * 512]
        out.append("LBA %d: %s" % (lba, "empty" if not any(blk) else "%s (kept)" % nm if lba != 2047 else "boot record (will be cleared)"))
    return out


def cmd_install_layout(wr, a):
    spl_p, ld_p, os_p = locate(a.spl, "spl.sunxi"), locate(a.loader, "loader.app"), locate(a.os, "m3.app")
    # 1. the card's partition table: read and print it, refuse before anything is written
    mbr = wr.read_blocks(0, 1)
    if wr.fel.dry:
        print("(dry run: the MBR is not read)")
    else:
        ok, parts = parse_mbr(mbr)
        print("MBR (LBA 0): %s" % ("signature 0x55AA ok" if ok else "NO SIGNATURE"))
        for (i, st, typ, start, size) in parts:
            print("  partition %d: status 0x%02X type 0x%02X start LBA %d size %d blocks (%.1f MiB)" % (i, st, typ, start, size, size / 2048.0))
        bad = check_mbr(mbr)
        if bad:
            print("REFUSED - nothing was written:")
            for r in bad:
                print("  - " + r)
            return 2
        print("OK: partition 1 starts at LBA %d (>= 2048), nothing overlaps LBA 16..2047" % parts[0][3])
    # 2. the three images (all must come from one build)
    try:
        spl = open(spl_p, "rb").read()
        loader = open(ld_p, "rb").read()
        osimg = open(os_p, "rb").read()
    except OSError as e:
        print("REFUSED: %s" % e)
        return 2
    bad = check_boot0(spl)
    if bad:
        print("REFUSED: %s: %s" % (spl_p, bad))
        return 2
    try:
        dl = check_app_image(loader, LOADER_MAX_BLOCKS - 1, LOADER_LOAD)
        do = check_app_image(osimg, OS_MAX_BLOCKS - 1, OS_LOAD)
    except ValueError as e:
        print("REFUSED: %s" % e)
        return 2
    if build_rev(dl) != build_rev(do) and not a.allow_mixed_builds:
        print("REFUSED: loader '%s' and OS '%s' are from different builds (rebuild with `make`, or --allow-mixed-builds)" % (dl["build"], do["build"]))
        return 2
    import hashlib
    for nm, p, img in (("SPL   ", spl_p, spl), ("loader", ld_p, loader), ("OS    ", os_p, osimg)):
        print("  %s %s  %d bytes  sha256 %s" % (nm, p, len(img), hashlib.sha256(img).hexdigest()[:16]))
    print("  loader build '%s', OS build '%s'" % (dl["build"], do["build"]))
    if a.check:
        print("--check: nothing was written")
        return 0
    # 3. back up LBA 0..2047
    old = wr.read_blocks(0, 2048)
    for line in describe_boot_area(old):
        print("  now " + line)
    bk = wr.path("layout_backup_%s_lba0-2047.bin" % time.strftime("%Y%m%d_%H%M%S"))
    with open(bk, "wb") as f:
        f.write(old)
    print("backup of LBA 0..2047 (1 MiB) saved: %s" % bk)
    # 4. raw OS copy, loader, boot record, SPL last; each written and read back
    print("writing the raw OS copy at LBA %d (%d blocks) ..." % (OS_LBA, len(osimg) // 512))
    write_blocks_verified(wr, OS_LBA, osimg)
    print("writing the loader at LBA %d (%d blocks) ..." % (LOADER_LBA, len(loader) // 512))
    write_blocks_verified(wr, LOADER_LBA, loader)
    print("clearing the boot-attempt record at LBA %d ..." % RECORD_LBA)
    write_blocks_verified(wr, RECORD_LBA, bytes(512))
    print("writing the SPL at LBA %d (last) ..." % BOOT0_LBA)
    write_blocks_verified(wr, BOOT0_LBA, spl)
    print("OK: file-based boot layout installed and verified (SPL, loader, raw OS copy). The FAT partition and your photos were not touched.")
    print("    Backup of LBA 0..2047: %s (the old SPL / application can be written back from it with sdw.py write-boot0 / install-app after cutting the blocks out)" % bk)
    print("    The raw copy boots by itself. To use OS.BIN updates later, copy m3.app as ET15C/OS.BIN onto the card (camera USB-disk mode or a card reader).")
    return 0


def cmd_stage_a(fel, a, session):
    """Stage A over FEL (dbg.py stage-a, RUNBOOK step 2): DRAM + 408 MHz, result block at 0xA000"""
    path = locate(a.stage_a, "dram_init.bin")
    data = open(path, "rb").read()
    os.makedirs(session, exist_ok=True)
    fel.fill(0xA000, 0x40, 0xEE)
    fel.write(0x8800, path)
    rb = fel.read(0x8800, len(data), os.path.join(session, "stage_a_readback.bin"))
    if not fel.dry:
        if rb != data:
            print("Stage A readback MISMATCH - not executing")
            return 1
        print("  STAGE_A_READBACK_OK")
    fel.exe(0x8800)
    if not fel.dry:
        time.sleep(0.3)
    res = fel.read(0xA000, 0x40, os.path.join(session, "stage_a_result.bin"))
    if fel.dry:
        return 0
    w = struct.unpack("<16I", res)
    print("  Stage A: magic=%08x status=%d size=%d MiB ddr=%d col=%d row=%d bw=%d verify=%d" % w[:8])
    if w[0] != 0x4D415244 or w[1] != 1 or w[7] != 1:
        print("Stage A FAILED - do not continue")
        return 1
    pat = os.path.join(session, "dram_pattern.bin")
    with open(pat, "wb") as f:
        f.write(bytes.fromhex("44332211"))
    fel.write(0x80100000, pat)
    if fel.read(0x80100000, 4, os.path.join(session, "dram_pattern_rb.bin")) != bytes.fromhex("44332211"):
        print("DRAM write/read check failed")
        return 1
    print("  DRAM OK")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--fel", help="path of sunxi-fel (else $SUNXI_FEL, ../sunxi-fel.exe, ../sunxi-fel)")
    ap.add_argument("--bin", default=os.path.join(FW_DIR, "out", "sdw.bin"))
    ap.add_argument("--session", default=os.path.join(HERE, "session"))
    ap.add_argument("--dry-run", action="store_true", help="print sunxi-fel commands, run nothing")
    ap.add_argument("-v", "--verbose", action="store_true")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("load")
    sub.add_parser("info")
    sp = sub.add_parser("read")
    sp.add_argument("lba", type=lambda x: int(x, 0))
    sp.add_argument("n", type=lambda x: int(x, 0))
    sp.add_argument("file")
    sp = sub.add_parser("write-boot0")
    sp.add_argument("image")
    sp = sub.add_parser("restore-boot0")
    sp.add_argument("backup")
    sp = sub.add_parser("install-spl")
    sp.add_argument("image")
    sp = sub.add_parser("install-app")
    sp.add_argument("image")
    sp = sub.add_parser("info-app")
    sp.add_argument("--verify", action="store_true")
    sp = sub.add_parser("stage-a")
    sp.add_argument("--stage-a", default=os.path.join(FW_DIR, "out", "dram_init.bin"))
    sp = sub.add_parser("install-layout")
    sp.add_argument("--spl", default=os.path.join(FW_DIR, "out", "spl.sunxi"))
    sp.add_argument("--loader", default=os.path.join(FW_DIR, "out", "loader.app"))
    sp.add_argument("--os", default=os.path.join(FW_DIR, "out", "m3.app"))
    sp.add_argument("--check", action="store_true", help="read the partition table and check the images, write nothing")
    sp.add_argument("--allow-mixed-builds", action="store_true")
    a = ap.parse_args(argv)

    fel = Fel(find_fel(a.fel), a.dry_run)
    wr = Writer(fel, a.session, a.verbose)
    try:
        if a.cmd == "stage-a":
            return cmd_stage_a(fel, a, a.session)
        a.bin = locate(a.bin, "sdw.bin")
        if a.cmd == "load":
            wr.load(a.bin)
            return 0
        wr.load(a.bin)                      # every command (re)loads: tiny, and exe state is clean
        if a.cmd == "info":
            st, _ = wr.run(OP_INFO)
            return 0 if wr.ok(st) else 1
        if a.cmd == "read":
            if a.n < 1:
                print("N must be >= 1")
                return 2
            data = wr.read_blocks(a.lba, a.n)
            with open(a.file, "wb") as f:
                f.write(data)
            print("OK: %d blocks from LBA %d -> %s" % (a.n, a.lba, a.file))
            return 0
        if a.cmd == "write-boot0":
            return cmd_write_boot0(wr, a)
        if a.cmd == "restore-boot0":
            return cmd_restore_boot0(wr, a)
        if a.cmd == "install-spl":
            return cmd_write_boot0(wr, a)
        if a.cmd == "install-app":
            return cmd_install_app(wr, a)
        if a.cmd == "info-app":
            return cmd_info_app(wr, a)
        if a.cmd == "install-layout":
            return cmd_install_layout(wr, a)
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        print("ERROR: %s" % e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
