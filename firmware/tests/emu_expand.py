#!/usr/bin/env python3
"""
First-boot expand of the install image (src/store.c store_expand_*) on card models.

  large      70 MiB card, 34 MiB image: partition grown to the card, FAT32 / label ET15C, OS.BIN + README.TXT back, photo saved afterwards;
             every write below LBA 2048 is accounted for (only LBA 0 = the partition size, 2045 = state block, the settings / palette cache / boot record
             blocks), the boot area LBA 1..2039 is byte-identical to the image, LBA 0 differs only in partition 1's type and size
  small      card of exactly the image size: nothing changes except that the marker is removed (no more capacity probes)
  nomarker / userfile / hidden / part2   not touched: no marker, a user file, a hidden user folder, a partition 2 in the free space (E2, E8);
             the capacity probe (CMD9 deselects the card) is not even run (E4)
  junk       Windows' hidden $RECYCLE.BIN on the volume does not stop it (E8)
  newer      OS.BIN newer than the raw copy: parked in the slot at LBA 1024, restored from it after a cut (E6)
  safeboot   the loader's failed-start count is cleared before the format starts (E5)
  cuts       power cut after every kind of write (state, MBR, VBR, FAT zeroing 25/50/75 %, the last writes before the end, torn state clear, torn state
             write); the next start finishes the expand every time (T2)
  failure    a write error (no power cut) while OS.BIN is restored: saves are refused, the next start finishes (E3, E10)
  resume     pending state block + a user file on the volume: abandoned, nothing formatted; state block of a card of another size: abandoned (E3, E9)
  sdsc       SDSC card (CSD v1, byte addressing)
  big        64 GiB card (sparse model): cluster size, 32-bit sizes, format time
  csd        CMD9 fails: no expand, the card is still usable; CMD7 reselect fails 3 times: the card is re-initialised and the expand goes on (E4)
Usage: emu_expand.py [scenario[:filter] ...]
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, os.path.join(HERE, "..", "spl"))
import emu_m3 as T                                       # noqa: E402
import emu_sdw as E                                      # noqa: E402
import fatimg as F                                       # noqa: E402
import mkimage                                           # noqa: E402

OUT = T.OUT
IMG_MIB = 34
CARD_MIB = 70
BOOT_AREA = 2040                                         # LBA 1..2039 must never change


class Vol:
    """read-only FAT32 reader over partition 1 of a disk image (bytes-like with slicing)"""

    def __init__(self, d):
        self.d = d
        self.start = struct.unpack_from("<I", d[0x1BE + 8:0x1BE + 12])[0]
        self.size = struct.unpack_from("<I", d[0x1BE + 12:0x1BE + 16])[0]
        b = d[self.start * 512:(self.start + 1) * 512]
        assert b[510:512] == b"\x55\xAA", "no boot sector"
        self.bps, self.spc, self.rsv, self.nfat = struct.unpack_from("<HBHB", b, 11)
        self.fatsz = struct.unpack_from("<I", b, 36)[0]
        self.root = struct.unpack_from("<I", b, 44)[0]
        assert bytes(b[82:90]) == b"FAT32   ", bytes(b[82:90])
        self.data0 = self.start + self.rsv + self.nfat * self.fatsz

    def fat(self, c):
        o = (self.start + self.rsv) * 512 + c * 4
        return struct.unpack_from("<I", self.d[o:o + 4])[0] & 0x0FFFFFFF

    def chain(self, c):
        out = []
        while 2 <= c < 0x0FFFFFF8:
            out.append(c)
            c = self.fat(c)
            assert len(out) < 1 << 21
        return out

    def read(self, first, size=None):
        data = b"".join(bytes(self.d[(self.data0 + (c - 2) * self.spc) * 512:(self.data0 + (c - 1) * self.spc) * 512]) for c in self.chain(first))
        return data if size is None else data[:size]

    def entries(self, c):
        raw = self.read(c)
        for i in range(0, len(raw), 32):
            e = raw[i:i + 32]
            if e[0] == 0:
                break
            if e[0] != 0xE5 and e[11] != 0x0F:
                yield e

    def listdir(self, c):
        out = {}
        for e in self.entries(c):
            if e[11] & 0x08:
                continue
            nm = e[0:8].decode("latin1").rstrip()
            ext = e[8:11].decode("latin1").rstrip()
            full = nm + ("." + ext if ext else "")
            first = struct.unpack_from("<H", e, 20)[0] << 16 | struct.unpack_from("<H", e, 26)[0]
            out[full] = (e[11], first, struct.unpack_from("<I", e, 28)[0])
        return out

    def vol_label(self):
        for e in self.entries(self.root):
            if e[11] & 0x08:
                return bytes(e[0:11])
        return None

    def file(self, path):
        c = self.root
        parts = path.strip("/").split("/")
        for p in parts[:-1]:
            c = self.listdir(c)[p][1]
        ent = self.listdir(c)[parts[-1]]
        return self.read(ent[1], ent[2])


def os_app():
    return open(os.path.join(OUT, "m3.app"), "rb").read()


def os_same(data, ref=None):
    ref = ref or os_app()
    n = 512 + struct.unpack_from("<I", ref, 0x14)[0]
    return data == ref[:n]


def image():
    spl = open(os.path.join(OUT, "spl.sunxi"), "rb").read()
    ld = open(os.path.join(OUT, "loader.app"), "rb").read()
    return mkimage.build(spl, ld, os_app(), IMG_MIB)


_IMG = None


def base_image():
    global _IMG
    if _IMG is None:
        _IMG = bytes(image())
    return _IMG


def card(mib=CARD_MIB):
    d = bytearray(base_image())
    d.extend(bytes(mib * 1024 * 1024 - len(d)))
    return d


def mbr_size(d):
    return struct.unpack_from("<I", d[0x1BE + 12:0x1BE + 16])[0]


def state_block(d):
    return bytes(d[2045 * 512:2046 * 512])


def total_sectors(d):
    return len(d) // 512


def stop_after_state(sdc):
    """power cut right after the first state-block write: that write reaches the card, every later one is dropped"""
    done = []

    def hook(lba, data):
        if done:
            return None, data, True
        if lba == 2045 and data != bytes(512):
            done.append(1)
            return True, data, True
        return True, data, False
    sdc.write_hook = hook


def mk_run(d, name="expand", **kw):
    r = T.Run(name, spl=True, card=d, **kw)
    r.soc.sdc.mu = r.mu
    return r


def ok_now(d, sectors, newer=None):
    try:
        v = Vol(d)
        return v.size == sectors - 2048 and os_same(v.file("ET15C/OS.BIN"), newer)
    except Exception:                                      # noqa: BLE001
        return False


def run_until_done(r, d, cap_s=120, newer=None, chunk=60_000):
    r.run(lambda r: state_block(d) == bytes(512) and ok_now(d, total_sectors(d), newer), cap_s=cap_s, chunk=chunk)


def finish(d, newer=None, name="resume", **kw):
    r = mk_run(d, name, **kw)
    run_until_done(r, d, newer=newer)
    return r


def expanded_ok(d, newer=None):
    sectors = total_sectors(d)
    v = Vol(d)
    assert mbr_size(d) == sectors - 2048, (mbr_size(d), sectors - 2048)
    assert d[0x1BE + 4] == 0x0C and v.size == mbr_size(d)
    assert v.vol_label() == b"ET15C      ", v.vol_label()
    assert os_same(v.file("ET15C/OS.BIN"), newer), "OS.BIN not restored"
    assert b"UPDATE" in v.file("README.TXT")
    assert "EXPAND.FLG" not in v.listdir(v.listdir(v.root)["ET15C"][1])
    assert state_block(d) == bytes(512), "state block not cleared"
    return v


def boot_area_untouched(d, ref=None):
    """T1: LBA 1..2039 byte for byte, LBA 0 apart from partition 1's type and size"""
    ref = ref or base_image()
    assert bytes(d[512:BOOT_AREA * 512]) == ref[512:BOOT_AREA * 512], "boot area LBA 1..2039 changed"
    a, b = bytearray(d[:512]), bytearray(ref[:512])
    for i in (0x1BE + 4, 0x1BE + 12, 0x1BE + 13, 0x1BE + 14, 0x1BE + 15):
        a[i] = b[i] = 0
    assert a == b, "MBR changed beyond partition 1"


def writes_ok(r, extra=()):
    """T1: nothing below LBA 2048 is written except LBA 0, the state block, the settings / palette cache / boot record blocks (and the slot)"""
    bad = [(l, n) for (l, n) in r.soc.sdc.write_log if l < 2048 and not (l == 0 and n == 1) and l not in (2040, 2041, 2042, 2043, 2044, 2045, 2046, 2047) and
           not any(a <= l and l + n <= b for (a, b) in extra)]
    assert not bad, bad


def photo_check(r, d):
    r.run_for(14)                                           # module bring-up before the first picture
    r.key(1, 0x01)
    r.run_for(4)
    v = Vol(d)
    root = v.listdir(v.root)
    assert "DCIM" in root, root.keys()
    files = v.listdir(v.listdir(root["DCIM"][1])["ET15C"][1])
    assert any(k.upper().startswith("IR_") and k.lower().endswith(".jpg") for k in files), files


# ------------------------------------------------------------------ scenarios
def t_large():
    d = card()
    r = mk_run(d)
    run_until_done(r, d)
    expanded_ok(d)
    boot_area_untouched(d)
    writes_ok(r)
    log = r.soc.sdc.write_log
    assert any(l == 2045 for l, n in log) and any(l == 0 for l, n in log)
    photo_check(r, d)
    assert not r.soc.sdc.violations, r.soc.sdc.violations[:3]
    print("   %d MiB card: partition grown to %d sectors, label ET15C, OS.BIN + README.TXT restored, boot area untouched, %d writes, photo saved afterwards" %
          (CARD_MIB, mbr_size(d), len(log)))


def untouched(d, label, marker_removed=False, no_probe=False):
    ref = bytes(d)
    r = mk_run(d, "expand-" + label)
    r.run_for(16)
    if no_probe:                                             # E4: the capacity probe (CMD9 deselects the card) only runs when every cheap check said yes
        assert not any(c[0] == 9 for c in r.soc.sdc.cmds), "the card was put through stand-by although the cheap checks fail"
    assert bytes(d[:BOOT_AREA * 512]) == ref[:BOOT_AREA * 512] and mbr_size(d) == struct.unpack_from("<I", ref, 0x1BE + 12)[0], label
    assert state_block(d) == bytes(512)
    v = Vol(d)
    has_marker = "EXPAND.FLG" in v.listdir(v.listdir(v.root)["ET15C"][1])
    assert has_marker != marker_removed, (label, has_marker)
    assert not r.soc.sdc.violations, r.soc.sdc.violations[:3]
    return r


def t_small():
    d = bytearray(base_image())
    untouched(d, "small", marker_removed=True)
    print("   card of exactly the image size: nothing expanded, the marker is removed (no probing at every start)")


def t_nomarker():
    d = card()
    v = Vol(d)
    et = v.listdir(v.root)["ET15C"][1]
    o = (v.data0 + (et - 2) * v.spc) * 512
    for i in range(16):
        if bytes(d[o + i * 32:o + i * 32 + 11]) == b"EXPAND  FLG":
            d[o + i * 32] = 0xE5
    untouched(d, "nomarker", marker_removed=True, no_probe=True)
    print("   large card without the marker file: untouched, no capacity probe (user data protected)")


def t_userfile():
    d = card()
    f = F.Fat(d)
    f.next = 60000
    f.add_file(2, b"MYDATA  TXT", b"user data")
    untouched(d, "userfile", no_probe=True)
    print("   large card with a user file on the volume: untouched, no capacity probe")


def t_hidden():
    d = card()
    f = F.Fat(d)
    f.next = 60000
    f.add_entry(2, b"SECRET     ", 0x12, 0, 0, nt=0)          # a hidden directory entry of the user
    untouched(d, "hidden", no_probe=True)
    print("   a hidden user folder counts as user data: untouched (E8)")


def t_part2():
    d = card()
    start = total_sectors(d) - 20000
    e = 0x1BE + 16
    d[e + 4] = 0x83
    struct.pack_into("<II", d, e + 8, start, 10000)          # a partition the user created in the free space
    untouched(d, "part2", no_probe=True)
    print("   a partition 2 in the free space: partition 1 is never grown over it (E2), nothing touched")


def t_junk():
    d = card()
    f = F.Fat(d)
    f.next = 60000
    f.add_entry(2, b"$RECYCLEBIN", 0x16, 0, 0, nt=0)          # hidden + system directory entry Windows creates
    r = mk_run(d)
    run_until_done(r, d)
    expanded_ok(d)
    print("   Windows' hidden $RECYCLE.BIN on the volume does not stop the expand")


def t_safeboot():
    """E5: the expand clears the loader's failed-start count before it starts (a long format must not count as a crash)"""
    d = card()
    w = [0x544F4F42, 1, 1, 0x1234, 0, 0]
    w[5] = w[0] ^ ((w[1] * 3) & 0xFFFFFFFF) ^ ((w[2] * 5) & 0xFFFFFFFF) ^ w[3] ^ ((w[4] * 7) & 0xFFFFFFFF) ^ 0x5A5A5A5A
    struct.pack_into("<6I", d, 2047 * 512, *w)
    r = mk_run(d, "safeboot")
    sdc = r.soc.sdc
    stop_after_state(sdc)
    r.run(lambda r: any(l == 2045 for l, n in sdc.write_log), cap_s=60, chunk=60_000)
    assert struct.unpack_from("<I", d[2047 * 512 + 4:2047 * 512 + 8])[0] == 0, "the failed-start count must be cleared before the format starts"
    print("   the failed-start count is cleared before the format starts (it cannot count as a crash)")


def put_os_bin(d, img):
    """replace ET15C/OS.BIN of the volume by img (new cluster chain)"""
    v = Vol(d)
    et = v.listdir(v.root)["ET15C"][1]
    o = (v.data0 + (et - 2) * v.spc) * 512
    f = F.Fat(d)
    f.next = 60000
    cl = f.alloc((len(img) + 511) // 512)
    f.write_chain(cl, img)
    for i in range(16):
        if bytes(d[o + i * 32:o + i * 32 + 11]) == b"OS      BIN":
            struct.pack_into("<HH", d, o + i * 32 + 20, cl[0] >> 16, 0)
            struct.pack_into("<H", d, o + i * 32 + 26, cl[0] & 0xFFFF)
            struct.pack_into("<I", d, o + i * 32 + 28, len(img))


def t_newer():
    d = card()
    old = os_app()
    import mkapp
    n = struct.unpack_from("<I", old, 0x14)[0]
    newer = mkapp.build_app(old[512:512 + n], 0x80080000, 0x80080000, b"newer than the raw copy")      # same payload, another header
    put_os_bin(d, newer)
    r = mk_run(d)
    sdc = r.soc.sdc
    stop_after_state(sdc)
    r.run(lambda r: any(l == 2045 for l, n in sdc.write_log), cap_s=60, chunk=60_000)
    assert any(l == 1024 for l, n in sdc.write_log), "the newer image was not parked in the slot"
    assert bytes(d[1024 * 512:1024 * 512 + 8]) == b"ET15APP1"
    r2 = finish(d, newer=newer)
    r2.run_for(0.5)                                          # (the slot header is cleared right after the state block)
    expanded_ok(d, newer)
    assert bytes(d[256 * 512:256 * 512 + 512]) == base_image()[256 * 512:256 * 512 + 512], "the raw copy must stay"
    writes_ok(r2, extra=[(1024, 1024 + 1 + 1015)])
    assert bytes(d[1024 * 512:1025 * 512]) == bytes(512), "the slot header is cleared after the restore"
    print("   OS.BIN newer than the raw copy: parked at LBA 1024, restored from there after a power cut, raw copy untouched")


def reference_log():
    d = card()
    r = mk_run(d, "ref")
    run_until_done(r, d)
    return list(r.soc.sdc.write_log)


def cut_points(log):
    idx_state = next(i for i, (l, n) in enumerate(log) if l == 2045)
    idx_mbr = next(i for i, (l, n) in enumerate(log) if l == 0)
    idx_vbr = next(i for i, (l, n) in enumerate(log) if l >= 2048)
    idx_last = max(i for i, (l, n) in enumerate(log) if l == 2045)          # the final state clear
    pts = {"state block": idx_state, "MBR": idx_mbr, "first write of the new volume": idx_vbr}
    for pct in (25, 50, 75):
        pts["FAT / format %d %%" % pct] = idx_vbr + (idx_last - idx_vbr) * pct // 100
    for k in (5, 3, 2, 1):
        pts["%d writes before the end" % k] = idx_last - k
    pts["state clear (torn)"] = idx_last
    return pts


def cut_run(name, k, torn):
    d = card()
    r = mk_run(d, "cut")
    sdc = r.soc.sdc

    def hook(lba, data):
        i = len(sdc.write_log)
        if i > k:
            return None, data, True                          # after the cut nothing reaches the card
        if i == k:
            if torn and len(data) == 512:                    # a torn sector: the first half is new, the second half is what was there
                data = data[:256] + bytes(d[lba * 512 + 256:lba * 512 + 512])
            return True, data, True
        return True, data, False
    sdc.write_hook = hook
    r.run(lambda r: len(sdc.write_log) > k, cap_s=120, chunk=60_000)
    assert len(sdc.write_log) == k + 1, (name, len(sdc.write_log), k)
    rs = finish(d, name="resume-" + name)
    expanded_ok(d)
    writes_ok(rs)


def t_cuts(only=None):
    log = reference_log()
    pts = cut_points(log)
    print("   %d writes in an uninterrupted expand; cutting at %d points" % (len(log), len(pts)))
    for name, k in pts.items():
        if only and only not in name:
            continue
        cut_run(name, k, name.endswith("(torn)"))
        print("   power cut at '%s' (write #%d of %d): the next start finished the expand" % (name, k, len(log)))
    # a torn FIRST write of the state block: no valid state -> a fresh start (the marker is still there)
    d = card()
    r = mk_run(d, "tornstate")
    sdc = r.soc.sdc
    torn_done = []

    def hook(lba, data):
        if torn_done:
            return None, data, True
        if lba == 2045 and data != bytes(512):
            old = bytes(d[lba * 512:(lba + 1) * 512])
            torn_done.append(1)
            return True, data[:256] + old[256:], True
        return True, data, False
    sdc.write_hook = hook
    r.run(lambda r: any(l == 2045 for l, n in sdc.write_log), cap_s=60, chunk=60_000)
    assert mbr_size(d) == struct.unpack_from("<I", base_image(), 0x1BE + 12)[0], "the MBR must not have been written yet"
    finish(d, name="resume-tornstate")
    expanded_ok(d)
    print("   a torn state-block write (power cut inside it): the next start is a fresh start and finishes the expand")


def t_failure():
    """a write error (no power cut) while OS.BIN is restored"""
    d = card()
    log = reference_log()
    idx_last = max(i for i, (l, n) in enumerate(log) if l == 2045)
    r = mk_run(d, "failure")
    sdc = r.soc.sdc

    def hook(lba, data):
        i = len(sdc.write_log)
        if i >= idx_last - 22 and i < idx_last and lba >= 2048 and len(data) >= 1024:      # the OS.BIN data writes of the new volume
            return False, data, False
        return True, data, False
    sdc.write_hook = hook
    r.run(lambda r: r.probe("frames") > 10, cap_s=60)
    assert state_block(d) != bytes(512), "the state block must stay after a failed expand"
    sdc.write_hook = None
    n_before = len(sdc.write_log)
    r.key(1, 0x01)                                          # MARK: photo - refused, nothing may be written to the volume that the next start formats
    r.run_for(4.0)
    v = Vol(d)
    root = v.listdir(v.root)
    assert "DCIM" not in root and "PicS61234" not in root, root.keys()
    assert not [1 for (l, n) in sdc.write_log[n_before:] if l >= 2048], "writes to the volume while it is locked"
    finish(d, name="resume-failure")
    expanded_ok(d)
    print("   write error while OS.BIN is restored: state block stays, the photo key writes nothing, the next start finishes the expand")


def t_resume():
    # pending state block + a user file on the (old) volume: abandoned, nothing formatted
    d = card()
    r = mk_run(d, "r1")
    sdc = r.soc.sdc
    stop_after_state(sdc)
    r.run(lambda r: any(l == 2045 for l, n in sdc.write_log), cap_s=60, chunk=60_000)
    assert state_block(d) != bytes(512)
    d2 = bytearray(d)
    f = F.Fat(d2)
    f.next = 60000
    f.add_file(2, b"MYDATA  TXT", b"user data")
    size0 = mbr_size(d2)
    r2 = mk_run(d2, "r2")
    r2.run_for(16)
    assert mbr_size(d2) == size0, "the volume with user files was formatted"
    assert state_block(d2) == bytes(512), "the pending expand must be abandoned and cleared"
    assert b"user data" in Vol(d2).file("MYDATA.TXT")
    print("   pending state block + user file on the volume: abandoned, state cleared, nothing formatted")
    # the same state block on a card of another size (a dd copy of a half-expanded card)
    d3 = bytearray(d)
    d3.extend(bytes(10 * 1024 * 1024))
    size0 = mbr_size(d3)
    r3 = mk_run(d3, "r3")
    r3.run_for(16)
    assert mbr_size(d3) == size0 and state_block(d3) == bytes(512)
    print("   state block of a card of another capacity: abandoned (E9)")


def t_r4():
    """R4: the slot (LBA 1024..) is never written over a raw copy that is longer than 767 payload blocks - judged by its header block only"""
    import mkapp
    old = os_app()
    n = struct.unpack_from("<I", old, 0x14)[0]
    newer = mkapp.build_app(old[512:512 + n], 0x80080000, 0x80080000, b"newer than the raw copy")
    big = mkapp.build_app(bytes(range(256)) * (2 * 800), 0x80080000, 0x80080000, b"a raw copy of 800 blocks")     # 800 payload blocks: LBA 257..1056
    assert len(big) == 512 + 800 * 512
    for label, damage in (("valid", None), ("payload CRC bad (the copy cannot be read as an image)", 400 * 512), ("header CRC bad", 0x1F)):
        d = card()
        img = bytearray(big)
        if damage is not None:
            img[damage] ^= 0x55
        d[256 * 512:256 * 512 + len(img)] = img
        put_os_bin(d, newer)
        ref = bytes(d)
        r = mk_run(d, "r4")
        r.run_for(20)
        assert not any(1024 <= l < 2040 for l, c in r.soc.sdc.write_log), (label, "the slot was written over the raw copy", [x for x in r.soc.sdc.write_log if 1024 <= x[0] < 2040][:3])
        assert bytes(d[512:2040 * 512]) == ref[512:2040 * 512] and mbr_size(d) == struct.unpack_from("<I", ref, 0x1BE + 12)[0], label
        assert state_block(d) == bytes(512) and not r.soc.sdc.violations
    print("   raw copy of 800 blocks (valid / bad payload CRC / bad header CRC): the slot is never written, the card is left as it was")
    # a raw copy of exactly 767 blocks is fine (it ends at LBA 1023)
    d = card()
    ok = mkapp.build_app(bytes(range(256)) * (2 * 767), 0x80080000, 0x80080000, b"a raw copy of 767 blocks")
    d[256 * 512:256 * 512 + len(ok)] = ok
    put_os_bin(d, newer)
    r = mk_run(d, "r4ok")
    stop_after_state(r.soc.sdc)
    r.run(lambda r: any(l == 2045 for l, n in r.soc.sdc.write_log), cap_s=60, chunk=60_000)
    assert bytes(d[1024 * 512:1024 * 512 + 8]) == b"ET15APP1" and bytes(d[256 * 512 + 766 * 512:257 * 512 + 766 * 512]) == bytes(ok[766 * 512:767 * 512]), "767 blocks fit below the slot"
    print("   raw copy of 767 blocks (ends at LBA 1023): the slot is used")
    # the build side: mkimage refuses an OS that would not leave the slot free
    spl = open(os.path.join(OUT, "spl.sunxi"), "rb").read()
    ld = open(os.path.join(OUT, "loader.app"), "rb").read()
    mkimage.build(spl, ld, mkapp.build_app(bytes(767 * 512), 0x80080000, 0x80080000, b"fits"), IMG_MIB)
    try:
        mkimage.build(spl, ld, mkapp.build_app(bytes(768 * 512), 0x80080000, 0x80080000, b"too big"), IMG_MIB)
        raise SystemExit("mkimage accepted an OS of 768 payload blocks")
    except AssertionError as e:
        assert "OS image" in str(e), e
    print("   mkimage: an OS of 767 payload blocks is accepted, 768 refused")


def t_r5():
    """R5: on a resume the volume that is already the NEW one is never judged by its content, a finished one is not formatted again, a foreign one is left alone"""
    # the state block of a normal fresh run (before anything destructive)
    d0 = card()
    r0 = mk_run(d0, "r5-state")
    stop_after_state(r0.soc.sdc)
    r0.run(lambda r: any(l == 2045 for l, n in r.soc.sdc.write_log), cap_s=60, chunk=60_000)
    sb = state_block(d0)
    assert sb != bytes(512)
    # 1. a cut right after the first write of the new volume (its VBR) and stale data in its root: not "foreign files", the resume goes on
    log = reference_log()
    k = next(i for i, (l, n) in enumerate(log) if l >= 2048)
    d = card()
    r = mk_run(d, "r5-cut")
    sdc = r.soc.sdc
    sdc.write_hook = lambda lba, data: (None, data, True) if len(sdc.write_log) > k else ((True, data, True) if len(sdc.write_log) == k else (True, data, False))
    r.run(lambda r: len(sdc.write_log) > k, cap_s=120, chunk=60_000)
    v = Vol(d)
    assert v.size == mbr_size(d) == total_sectors(d) - 2048, "the new volume's VBR must be on the card"
    o = (v.data0 + (v.root - 2) * v.spc) * 512
    d[o:o + 32] = b"MYDATA  TXT" + bytes([0x20]) + bytes(20)               # stale root entry (a sparse image onto a used card)
    assert "MYDATA.TXT" in Vol(d).listdir(Vol(d).root)
    finish(d, name="r5-stale")
    v = expanded_ok(d)
    assert "MYDATA.TXT" not in v.listdir(v.root), "the volume must have been formatted again"
    print("   cut after the new VBR + stale root entry: the resume continues (no 'foreign files' abandon), volume rebuilt")
    # 2. a finished volume that only lacks the clearing of the state block (power cut before it): nothing is formatted again, user files stay
    d = card()
    run_until_done(mk_run(d, "r5-full"), d)
    d[2045 * 512:2046 * 512] = sb
    f = F.Fat(d)
    f.next = 70000
    f.add_file(2, b"IR_0001 JPG", b"a photo that was taken meanwhile")
    ref = bytes(d)
    r = mk_run(d, "r5-done")
    r.run_for(16)
    assert state_block(d) == bytes(512), "the state block must be cleared"
    assert bytes(d[:2040 * 512]) == ref[:2040 * 512] and bytes(d[2048 * 512:]) == ref[2048 * 512:], "nothing but the state block (and the OS's own settings blocks) may change"
    assert not [1 for (l, n) in r.soc.sdc.write_log if l >= 2048 or l == 0], r.soc.sdc.write_log[:5]
    print("   finished volume + pending state block: only the state block is cleared, nothing is formatted again")
    # 3. a pending state block over a volume of ANOTHER size (neither the old nor the new one): left alone, state cleared
    d = card()
    r1 = mk_run(d, "r5-st")
    stop_after_state(r1.soc.sdc)
    r1.run(lambda r: any(l == 2045 for l, n in r.soc.sdc.write_log), cap_s=60, chunk=60_000)
    v = Vol(d)
    assert v.size == mbr_size(d)
    tot = struct.unpack_from("<I", d, 2048 * 512 + 32)[0]
    struct.pack_into("<I", d, 2048 * 512 + 32, tot - 64)                    # the BPB claims 64 sectors less than the partition
    ref = bytes(d)
    r2 = mk_run(d, "r5-foreign")
    r2.run_for(16)
    assert state_block(d) == bytes(512) and bytes(d[:2040 * 512]) == ref[:2040 * 512] and bytes(d[2048 * 512:]) == ref[2048 * 512:]
    print("   pending state block over a volume of another size: left alone (state cleared), nothing formatted")


def t_sdsc():
    d = card()
    r = mk_run(d, "sdsc", ocr=0x80FF8000)
    sdc = r.soc.sdc
    sdc.ccs = 0
    sdc.csd_v1 = True
    sdc.csd_blocks = total_sectors(d)
    run_until_done(r, d)
    expanded_ok(d)
    boot_area_untouched(d)
    print("   SDSC card (CSD v1, byte addressing): expanded")


def t_big():
    total = 64 * 1024 * 1024 * 1024
    d = E.SparseDisk(total, base_image())
    r = mk_run(d, "big")
    r.soc.sdc.csd_c_size = total // 512 // 1024 - 1
    run_until_done(r, d, cap_s=600, chunk=200_000)
    v = expanded_ok(d)
    assert v.spc * 512 >= 16384, "cluster size %d" % (v.spc * 512)
    assert v.data0 * 512 % (4 * 1024 * 1024) == 0, "data area not aligned to 4 MiB: %d" % (v.data0 * 512)
    print("   64 GiB card (sparse model): partition %d sectors, cluster %d KiB, data area 4 MiB aligned, format took %.0f s of card time" %
          (mbr_size(d), v.spc // 2, r.soc.t / T.HZ))


def t_csd():
    # CMD9 fails: the capacity is unknown, no expand, the card keeps working (a photo is saved)
    d = card()
    r = mk_run(d, "csd1")
    r.soc.sdc.fail_cmd9 = True
    r.run_for(2.0)
    assert state_block(d) == bytes(512) and mbr_size(d) == struct.unpack_from("<I", base_image(), 0x1BE + 12)[0]
    r.run(lambda r: r.probe("frames") > 10, cap_s=60)
    r.run_for(0.5)
    r.key(1, 0x01)
    r.run_for(4.0)
    v = Vol(d)
    assert "DCIM" in v.listdir(v.root), "the card must stay usable after a failed capacity probe"
    print("   CMD9 fails: no expand, the card stays usable (photo saved)")
    # the card does not come back on CMD7: re-initialised, the expand goes on
    d = card()
    r = mk_run(d, "csd2")
    r.soc.sdc.fail_select = 3
    run_until_done(r, d)
    expanded_ok(d)
    assert not r.soc.sdc.violations, r.soc.sdc.violations[:3]
    print("   CMD7 reselect fails 3 times: the card is re-initialised, the expand goes on")


SCEN = {"large": t_large, "small": t_small, "nomarker": t_nomarker, "userfile": t_userfile, "hidden": t_hidden, "part2": t_part2, "junk": t_junk,
        "newer": t_newer, "safeboot": t_safeboot, "cuts": t_cuts, "failure": t_failure, "resume": t_resume, "sdsc": t_sdsc, "big": t_big, "csd": t_csd, "r4": t_r4, "r5": t_r5}


def main():
    print("[expand] %s" % ", ".join(sys.argv[1:] or SCEN))
    for n in (sys.argv[1:] or [k for k in SCEN if k != "big"]):
        name, _, only = n.partition(":")
        SCEN[name](only) if only else SCEN[name]()
    print("emu_expand: ALL OK")


if __name__ == "__main__":
    main()
