#!/usr/bin/env python3
"""
sdw.py install-layout against an in-memory card (no FEL, no Unicorn): the partition checks, the backup, the write order (raw OS copy, loader,
record clear, SPL last), read-back verification, refusal of bad images, and that the FAT partition (LBA >= 2048) and the MBR are never written.
Also: sdw.py runs with the standard library only and without fw/spl/mkapp.py (a copied-alone Windows kit).
"""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.abspath(os.path.join(HERE, ".."))
sys.path.insert(0, os.path.join(FW, "sdw"))
import sdw as S                                          # noqa: E402

OUT = os.path.join(FW, "out")


class FakeFel:
    dry = False


class FakeWriter:
    """the Writer interface install-layout uses, over a bytearray card; records every write (lba, blocks)"""
    def __init__(self, card, session):
        self.card, self.session, self.fel, self.writes = card, session, FakeFel(), []

    def path(self, n):
        return os.path.join(self.session, n)

    def ok(self, st):
        return st["result"] == 0

    def run(self, op, lba=0, nblocks=0, data=None, confirm=0, flags=0):
        assert op == S.OP_WRITE and confirm == S.SDW_WRITE_CONFIRM
        self.card[lba * 512:lba * 512 + len(data)] = data
        self.writes.append((lba, len(data) // 512))
        return {"result": 0, "mismatches": 0}, None

    def read_blocks(self, lba, n):
        return bytes(self.card[lba * 512:(lba + n) * 512])


def mbr(parts):
    b = bytearray(512)
    for i, (typ, start, size) in enumerate(parts):
        e = 0x1BE + 16 * i
        b[e + 4] = typ
        struct.pack_into("<II", b, e + 8, start, size)
    b[510:512] = b"\x55\xAA"
    return b


def card_with(parts, size_mib=64):
    c = bytearray(size_mib * 1024 * 1024)
    c[0:512] = mbr(parts)
    for i in range(2048, 2048 + 64):                      # "photos": recognisable FAT-area content
        c[i * 512:(i + 1) * 512] = bytes([i & 255]) * 512
    return c


class A:
    def __init__(self, **kw):
        self.spl = os.path.join(OUT, "spl.sunxi")
        self.loader = os.path.join(OUT, "loader.app")
        self.os = os.path.join(OUT, "m3.app")
        self.check = False
        self.allow_mixed_builds = False
        self.__dict__.update(kw)


def run(card, **kw):
    with tempfile.TemporaryDirectory() as d:
        wr = FakeWriter(card, d)
        rc = S.cmd_install_layout(wr, A(**kw))
        backups = [f for f in os.listdir(d) if f.startswith("layout_backup_")]
        data = open(os.path.join(d, backups[0]), "rb").read() if backups else None
    return rc, wr, data


def main():
    spl, loader, osimg = (open(os.path.join(OUT, n), "rb").read() for n in ("spl.sunxi", "loader.app", "m3.app"))
    # 1. a normal card (partition 1 at 2048, with data): installed, verified, FAT area untouched
    c = card_with([(0x0C, 2048, 100000)])
    before = bytes(c)
    c[2044 * 512:2045 * 512] = b"S" * 512                 # settings survive
    c[2047 * 512:2048 * 512] = b"R" * 512                 # a stale boot record is cleared
    before = bytes(c)
    rc, wr, backup = run(c)
    assert rc == 0, rc
    assert bytes(c[256 * 512:256 * 512 + len(osimg)]) == osimg
    assert bytes(c[64 * 512:64 * 512 + len(loader)]) == loader
    assert bytes(c[16 * 512:16 * 512 + 8192]) == spl
    assert bytes(c[2047 * 512:2048 * 512]) == bytes(512)
    assert bytes(c[2044 * 512:2045 * 512]) == b"S" * 512, "settings must stay"
    assert bytes(c[:512]) == before[:512] and bytes(c[2048 * 512:]) == before[2048 * 512:], "MBR / FAT area touched"
    assert backup == before[:2048 * 512], "backup of LBA 0..2047 is not the original"
    lbas = [w[0] for w in wr.writes]
    assert lbas == [256, 64, 2047, 16], lbas              # raw OS, loader, record, SPL last
    assert all(w[0] + w[1] <= 2048 for w in wr.writes)
    print("   normal card: raw OS at 256, loader at 64, record cleared, SPL last (%s); backup identical; MBR and FAT area untouched" % lbas)
    # 2. refusals: nothing may be written
    for name, parts in (("partition at LBA 63", [(0x0C, 63, 100000)]), ("partition at LBA 1024", [(0x0C, 1024, 100000)]),
                        ("second partition at LBA 500", [(0x0C, 2048, 1000), (0x83, 500, 10)]), ("GPT protective", [(0xEE, 1, 100000)]),
                        ("no partition", []), ("partition 1 empty, 2 ok", [(0, 0, 0), (0x0C, 4096, 1000)])):
        c = card_with(parts)
        before = bytes(c)
        rc, wr, _ = run(c)
        assert rc == 2 and not wr.writes and bytes(c) == before, name
    c = card_with([(0x0C, 2048, 1000)])
    c[510:512] = b"\0\0"
    rc, wr, _ = run(c)
    assert rc == 2 and not wr.writes, "no MBR signature"
    print("   refused, nothing written: partition at 63 / 1024, second partition inside the boot area, GPT, no partition, partition 1 missing, no signature")
    # 3. image checks
    with tempfile.TemporaryDirectory() as d:
        bad = bytearray(loader)
        bad[0x21] ^= 1                                    # header CRC
        p = os.path.join(d, "bad.app")
        open(p, "wb").write(bad)
        c = card_with([(0x0C, 2048, 1000)])
        rc, wr, _ = run(c, loader=p)
        assert rc == 2 and not wr.writes
        rc, wr, _ = run(c, loader=os.path.join(OUT, "m3.app"))           # the OS in the loader slot (wrong load address)
        assert rc == 2 and not wr.writes
        rc, wr, _ = run(c, os=os.path.join(OUT, "loader.app"))
        assert rc == 2 and not wr.writes
        sp = os.path.join(d, "spl_bad.sunxi")
        open(sp, "wb").write(spl[:-1] + bytes([spl[-1] ^ 1]))
        rc, wr, _ = run(c, spl=sp)
        assert rc == 2 and not wr.writes
    rc, wr, _ = run(card_with([(0x0C, 2048, 1000)]), check=True)
    assert rc == 0 and not wr.writes
    print("   bad loader / OS in the wrong slot / bad SPL refused; --check writes nothing")
    # 3b. R4: the raw OS copy must end below the expand's staging slot (LBA 1024): at most 767 payload blocks
    import mkapp
    with tempfile.TemporaryDirectory() as d:
        for blocks, ok in ((767, True), (768, False), (1500, False)):
            img = mkapp.build_app(bytes(range(256)) * (blocks * 2), build=b"R4 test")
            assert len(img) == 512 + blocks * 512
            p = os.path.join(d, "os_%d.app" % blocks)
            open(p, "wb").write(img)
            c = card_with([(0x0C, 2048, 1000)])
            rc, wr, _ = run(c, os=p, allow_mixed_builds=True)
            assert (rc == 0) == ok and (bool(wr.writes) == ok), (blocks, rc)
            if ok:
                assert max(w[0] + w[1] for w in wr.writes if w[0] == 256) <= 1024
    print("   R4: raw OS copy of 767 payload blocks accepted (ends at LBA 1023), 768 / 1500 refused")
    # 4. the Windows kit: sdw.py alone in a folder, stdlib only, no fw/spl/mkapp.py
    with tempfile.TemporaryDirectory() as d:
        import shutil
        shutil.copy(os.path.join(FW, "sdw", "sdw.py"), d)
        r = subprocess.run([sys.executable, "-I", os.path.join(d, "sdw.py"), "--dry-run", "--bin", os.path.join(OUT, "sdw.bin"), "--session", os.path.join(d, "s"),
                            "install-layout", "--check", "--spl", os.path.join(OUT, "spl.sunxi"), "--loader", os.path.join(OUT, "loader.app"),
                            "--os", os.path.join(OUT, "m3.app")], capture_output=True, text=True, cwd=d)
        assert r.returncode == 0 and "nothing was written" in r.stdout, (r.stdout[-400:], r.stderr[-400:])
    print("   sdw.py copied alone runs (standard library only)")
    print("sdw_layout_test: ALL OK")


if __name__ == "__main__":
    main()
