"""Minimal FAT32-on-MBR card image builder and reader for the offline tests (no mkfs/mtools on the build host).

Layout: MBR at LBA 0 with one FAT32-LBA partition at LBA 2048, 1 sector per cluster (>= 65525 clusters so FatFs
treats it as FAT32), 2 FATs, root = cluster 2. Files are plain 8.3 entries (stock cameras write ir<N>.bmp this way:
upper-case name + NT lower-case flags 0x18).
"""
import struct

PART = 2048
SPC = 1
RESERVED = 32
NCLUS = 65600
FATSZ = (NCLUS + 2 + 127) // 128
DATA0 = RESERVED + 2 * FATSZ                    # first data sector, relative to the partition
TOTAL = DATA0 + NCLUS


def new_card(volid=0x1234ABCD):
    d = bytearray((PART + TOTAL) * 512)
    mbr = bytearray(512)
    mbr[0x1BE + 4] = 0x0C
    struct.pack_into("<II", mbr, 0x1BE + 8, PART, TOTAL)
    mbr[0x1BE] = 0x80
    mbr[510:512] = b"\x55\xAA"
    d[0:512] = mbr
    b = bytearray(512)
    b[0:3] = b"\xEB\x58\x90"
    b[3:11] = b"MSDOS5.0"
    struct.pack_into("<HBHBHHBHHHII", b, 11, 512, SPC, RESERVED, 2, 0, 0, 0xF8, 0, 63, 255, PART, TOTAL)
    struct.pack_into("<IHHIHH", b, 36, FATSZ, 0, 0, 2, 1, 6)
    struct.pack_into("<BBBI", b, 64, 0x80, 0, 0x29, volid)
    b[71:82] = b"NO NAME    "
    b[82:90] = b"FAT32   "
    b[510:512] = b"\x55\xAA"
    d[PART * 512:(PART + 1) * 512] = b
    fsi = bytearray(512)
    struct.pack_into("<I", fsi, 0, 0x41615252)
    struct.pack_into("<III", fsi, 484, 0x61417272, 0xFFFFFFFF, 0xFFFFFFFF)
    fsi[510:512] = b"\x55\xAA"
    d[(PART + 1) * 512:(PART + 2) * 512] = fsi
    for f in range(2):
        o = (PART + RESERVED + f * FATSZ) * 512
        struct.pack_into("<III", d, o, 0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF)          # media, EOC, root cluster 2
    return d


class Fat:
    def __init__(self, d):
        self.d = d
        self.next = 3                              # next free cluster for the builder

    def fat_o(self, c):
        return (PART + RESERVED) * 512 + c * 4

    def fat_get(self, c):
        return struct.unpack_from("<I", self.d, self.fat_o(c))[0] & 0x0FFFFFFF

    def fat_set(self, c, v):
        for f in range(2):
            struct.pack_into("<I", self.d, self.fat_o(c) + f * FATSZ * 512, v)

    def clus_o(self, c):
        return (PART + DATA0 + (c - 2) * SPC) * 512

    def chain(self, c):
        out = []
        while 2 <= c < 0x0FFFFFF8:
            out.append(c)
            c = self.fat_get(c)
            assert len(out) < 200000
        return out

    # ---- builder (sequential allocation, enough for the fixtures)
    def alloc(self, n):
        cl = list(range(self.next, self.next + n))
        self.next += n
        for a, b in zip(cl, cl[1:]):
            self.fat_set(a, b)
        self.fat_set(cl[-1], 0x0FFFFFFF)
        return cl

    def write_chain(self, cl, data):
        for i, c in enumerate(cl):
            self.d[self.clus_o(c):self.clus_o(c) + 512] = data[i * 512:(i + 1) * 512].ljust(512, b"\0")

    def add_entry(self, dir_cluster, name83, attr, first, size, nt=0x18):
        o = self.clus_o(dir_cluster)
        for i in range(512 // 32):
            if self.d[o + i * 32] in (0, 0xE5):
                e = bytearray(32)
                e[0:11] = name83
                e[11] = attr
                e[12] = nt
                struct.pack_into("<HHHHHHHI", e, 14, 0, 0, 0, first >> 16, 0, 0x5000 | 1, first & 0xFFFF, size)
                self.d[o + i * 32:o + i * 32 + 32] = e
                return
        raise RuntimeError("dir full")

    def mkdir(self, parent, name83):
        cl = self.alloc(1)[0]
        self.write_chain([cl], b"")
        self.add_entry(parent, name83, 0x10, cl, 0, nt=0)
        return cl

    def add_file(self, dir_cluster, name83, data):
        n = (len(data) + 511) // 512 or 1
        cl = self.alloc(n)
        self.write_chain(cl, data)
        self.add_entry(dir_cluster, name83, 0x20, cl[0], len(data))

    # ---- reader
    def listdir(self, c):
        out = {}
        for cc in self.chain(c):
            o = self.clus_o(cc)
            for i in range(512 // 32):
                e = self.d[o + i * 32:o + i * 32 + 32]
                if e[0] == 0:
                    return out
                if e[0] == 0xE5 or e[11] == 0x0F:
                    continue
                nm = e[0:8].decode("latin1").rstrip()
                ext = e[8:11].decode("latin1").rstrip()
                nt = e[12]
                if nt & 8:
                    nm = nm.lower()
                if nt & 16:
                    ext = ext.lower()
                full = nm + ("." + ext if ext else "")
                first = struct.unpack_from("<H", e, 20)[0] << 16 | struct.unpack_from("<H", e, 26)[0]
                out[full] = (e[11], first, struct.unpack_from("<I", e, 28)[0])
        return out

    def read_file(self, ent):
        attr, first, size = ent
        data = b"".join(bytes(self.d[self.clus_o(c):self.clus_o(c) + 512]) for c in self.chain(first))
        return data[:size]


def fat_of(disk):
    f = Fat(disk)
    return f


def check_fs(disk):
    """Structural check: FAT1 == FAT2, every directory chain terminates, no cross-linked clusters."""
    f = Fat(disk)
    a = bytes(disk[(PART + RESERVED) * 512:(PART + RESERVED + FATSZ) * 512])
    b = bytes(disk[(PART + RESERVED + FATSZ) * 512:(PART + RESERVED + 2 * FATSZ) * 512])
    assert a == b, "FAT copies differ"
    seen = set()

    def walk(c):
        for cc in f.chain(c):
            assert cc not in seen, "cross-linked cluster %d" % cc
            seen.add(cc)
        for nm, ent in f.listdir(c).items():
            if nm in (".", ".."):
                continue
            if ent[0] & 0x10:
                walk(ent[1])
            elif ent[2]:
                for cc in f.chain(ent[1]):
                    assert cc not in seen, "cross-linked cluster %d (%s)" % (cc, nm)
                    seen.add(cc)
                assert len(f.chain(ent[1])) == (ent[2] + 511) // 512, "size/chain mismatch %s" % nm
    walk(2)
    return True
