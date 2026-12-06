#!/usr/bin/env python3
"""ET15C FEL SD writer - host side (Python 3, Linux/Windows).

Loads out/sdw.bin (fw/sdw/sdw.c) into DRAM, passes a parameter block, runs it with
`sunxi-fel exe` and reads back the status block. The payload initialises the SD controller
SMHC0 + the card (the service microSD inside the device) and reads/writes 512-byte blocks.

sunxi-fel is taken from $SUNXI_FEL, else <fw>/../sunxi-fel.exe, else <fw>/../sunxi-fel.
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
import mkapp                                                       # noqa: E402  (header format, CRC rule)


def find_fel(cli=None):
    cands = []
    if cli:
        cands.append(cli)
    if os.environ.get("SUNXI_FEL"):
        cands.append(os.environ["SUNXI_FEL"])
    cands += [os.path.join(FW_DIR, "..", "sunxi-fel.exe"), os.path.join(FW_DIR, "..", "sunxi-fel")]
    for c in cands:
        if os.path.exists(c):
            return c
    return cands[0] if cli or os.environ.get("SUNXI_FEL") else cands[-1]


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


def check_app_image(img):
    """-> header dict, or raises ValueError (same rules as the SPL)"""
    if len(img) < 1024 or len(img) % 512:
        raise ValueError("image is %d bytes: must be a multiple of 512 (header + payload)" % len(img))
    d = mkapp.decode_header(img[:512])
    if not d["hdr_crc_ok"]:
        raise ValueError("header CRC / version wrong")
    n = d["length"]
    blocks = (n + 511) // 512
    if len(img) != 512 + blocks * 512:
        raise ValueError("file size %d does not match payload length %d" % (len(img), n))
    if blocks > mkapp.APP_HOST_MAX_BLOCKS:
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
    a = ap.parse_args(argv)

    fel = Fel(find_fel(a.fel), a.dry_run)
    wr = Writer(fel, a.session, a.verbose)
    try:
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
    except (RuntimeError, subprocess.TimeoutExpired) as e:
        print("ERROR: %s" % e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
