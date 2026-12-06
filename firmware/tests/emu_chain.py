#!/usr/bin/env python3
"""
The whole boot chain on the layout that `sdw.py install-layout` puts on a card that already holds photos: BROM state -> SPL (out/spl.sunxi) -> loader
(out/loader.app at LBA 64, SPL results block + card hand-over) -> the raw OS copy (LBA 256) -> entry of out/m3.app at 0x80080000.
The card is a FAT32 card with files; install-layout runs against it through the in-memory writer of sdw_layout_test; afterwards the FAT area is
byte-identical, the boot record counted one start, and the OS payload sits in DRAM. A second run with OS.BIN on the FAT partition starts that file.
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_spl as SP                                     # noqa: E402
import sdw_layout_test as L                              # noqa: E402
import fatimg as F                                       # noqa: E402

OUT = SP.OUT


def photo_card():
    d = F.new_card()
    fat = F.Fat(d)
    fat.add_file(2, b"IR1     BMP", bytes(range(256)) * 600)
    fat.add_file(2, b"NOTE    TXT", b"my photos")
    return d


def install(card):
    import tempfile
    with tempfile.TemporaryDirectory() as t:
        wr = L.FakeWriter(card, t)
        rc = L.S.cmd_install_layout(wr, L.A())
    assert rc == 0, rc


def run_chain(soc):
    """emu_spl.run_spl, but the DRAM becomes real RAM once the SPL jumped to the loader (code cannot be fetched from the MMIO-modelled DRAM)"""
    from unicorn import UC_HOOK_CODE, UcError
    from unicorn.arm_const import UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR, UC_ARM_REG_CP_REG
    mu = SP.M.new_arm926_uc()
    mu.mem_map(0x00000000, 0x10000)
    mu.mmio_map(0x80000000, 0x02000000, soc.dram_r, None, soc.dram_w, None)
    mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)
    mu.mem_write(0, open(os.path.join(OUT, "spl.sunxi"), "rb").read())
    sram = []
    from unicorn import UC_HOOK_MEM_WRITE
    mu.hook_add(UC_HOOK_MEM_WRITE, lambda uc, acc, addr, size, val, ud: sram.append(addr) if addr < 0x10000 else None)
    sp = 0x6F10
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.reg_write(UC_ARM_REG_LR, 0x1234)
    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    mu.reg_write(UC_ARM_REG_CP_REG, (15, 0, 0, 1, 0, 0, 0, 0x2078))
    mu.mem_map(0xFFFF0000, 0x1000)
    mu.mem_write(0xFFFF0020, struct.pack("<I", 0xEAFFFFFE))
    stop = lambda uc, addr, size, ud: uc.emu_stop()
    mu.hook_add(UC_HOOK_CODE, stop, begin=SP.FEL_HIGH, end=SP.FEL_HIGH)
    try:
        mu.emu_start(0x0, 0x80010000, count=400_000_000)            # SPL until it jumps to the loader
    except UcError:
        pass
    assert mu.reg_read(UC_ARM_REG_PC) == 0x80010000, hex(mu.reg_read(UC_ARM_REG_PC))
    ram = bytes(soc.dram)
    mu.mem_unmap(0x80000000, 0x02000000)
    mu.mem_map(0x80000000, 0x02000000)
    mu.mem_write(0x80000000, ram)
    try:
        mu.emu_start(0x80010000, SP.ENTRY, count=400_000_000)
    except UcError:
        pass
    pc = mu.reg_read(UC_ARM_REG_PC)
    return mu, pc, bytes(mu.mem_read(SP.RES, 0x880)), sram, sp


def boot(card, marks=()):
    soc = SP.SplSoc()
    for a, v in marks:                                       # what the previous (crashed) session left in the DRAM: the SPL's DRAM init runs over it first
        struct.pack_into("<I", soc.dram, a - 0x80000000, v)
    soc.disk = bytearray(card)
    soc.csd_c_size = len(card) // 512 // 1024 - 1
    mu, pc, res, sram, sp = run_chain(soc)
    soc.dram = bytearray(mu.mem_read(0x80000000, 0x02000000))
    return soc, mu, pc, res, sram, sp


def main():
    app = open(os.path.join(OUT, "m3.app"), "rb").read()
    n = struct.unpack_from("<I", app, 0x14)[0]
    payload = app[512:512 + n]
    card = photo_card()
    fat_before = bytes(card[2048 * 512:])
    install(card)
    assert bytes(card[2048 * 512:]) == fat_before, "the FAT area changed"
    soc, mu, pc, res, sram, sp = boot(card)
    assert pc == SP.ENTRY, "stopped at %#x (SPL error %d stage %d, loader codes %#x)" % (pc, SP.fld(res, 0x128), SP.fld(res, 0x124), SP.fld(res, 0x128))
    assert bytes(soc.dram[0x80000:0x80000 + n]) == payload, "the OS payload is not in DRAM at 0x80080000"
    assert SP.fld(res, 0x160) == 2, "source must be the raw copy (no OS.BIN on the card)"
    assert SP.fld(res, 0x130) == 0x80010000, "the SPL must have started the loader first"
    rec = struct.unpack_from("<6I", soc.disk, 2047 * 512)
    assert rec[0] == 0x544F4F42 and rec[1] == 1 and rec[2] == 2, rec
    assert bytes(soc.disk[2048 * 512:]) == fat_before, "boot changed the FAT area"
    assert not soc.violations, soc.violations[:3]
    print("   SPL -> loader (LBA 64) -> raw OS copy (LBA 256) -> 0x80080000 on a card with photos; FAT area identical; boot record: 1 start, source raw")

    # the owner copies OS.BIN later (camera USB-disk mode): that file is started instead
    d = bytearray(card)
    fat = F.Fat(d)
    fat.next = 40000
    et = fat.mkdir(2, b"ET15C      ")
    fat.add_file(et, b"OS      BIN", app)
    soc, mu, pc, res, sram, sp = boot(d)
    assert pc == SP.ENTRY and SP.fld(res, 0x160) == 1 and bytes(soc.dram[0x80000:0x80000 + n]) == payload
    print("   with ET15C/OS.BIN on the FAT partition the file is started (source 1)")
    # R1 end to end: the DRAM markers of a crashed session (RUN! / CRAS) survive the SPL's DRAM init and reach the loader, which counts the crash
    for label, marks in (("RUN!", [(0x80001010, 0x214E5552)]), ("CRAS", [(0x80001000, 0x53415243)])):
        soc, mu, pc, res, sram, sp = boot(d, marks)
        assert pc == SP.ENTRY, label
        rec = struct.unpack_from("<6I", soc.disk, 2047 * 512)
        assert rec[0] == 0x544F4F42 and (rec[2] >> 8) & 0xFF == 1 and rec[2] & 0xF == 1, (label, rec)
        assert struct.unpack_from("<I", soc.dram, 0x1010)[0] == 0, "the loader consumes RUN!"
    print("   a crashed session's DRAM marker (RUN! / CRAS) survives the SPL's DRAM init, the loader counts it (crash evidence in the boot record)")
    print("emu_chain: ALL OK")


if __name__ == "__main__":
    main()
