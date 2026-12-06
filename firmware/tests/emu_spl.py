#!/usr/bin/env python3
"""
Offline Unicorn tests of the SD-boot SPL (out/spl.sunxi, fw/spl/spl.c) from the real BROM SD-boot entry state.

Entry state (sdboot/tests/sample_result_full.bin, device dump): CPU on OSC24M (CPU_CFG 0x10000), PLL_CPU
0x1000, PLL_PERIPH 0x41801 (off), AHB_APB 0x11010 (APB 6 MHz), SP 0x6F10, SCTLR.V = 1 (BROM FEL entry
0xFFFF0020). The image is loaded at SRAM 0 exactly as the BROM does.

Models: emu_m2 F1C100sModel (DRAMC with 32 MiB aliasing as the Stage A test, CCU, Timer2, UART0),
emu_sdw Smhc (SMHC0 + SD card, strict about clocks / flags), a scripted AT32 (answers 0x16/0x12/0x14/0x26,
unsolicited 0x23 after the 0x26 reply, optional held-key frames).

Scenarios: good app -> jump to the entry; bad payload CRC / bad header CRC / blank header / oversize length /
no card -> BROM FEL (PC 0xFFFF0020) with the error code in the results block; FEL key held -> FEL before any
SD access. Always: handshake TX sequence, clock + DRAM register parity with Stage A, SRAM writes confined
to bss + results block + stack, no SPI0 access.
"""
import os
import random
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.abspath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(FW_DIR, "spl"))
import emu_m2 as M                                       # noqa: E402
import emu_sdw as SD                                     # noqa: E402
import mkapp                                             # noqa: E402

from unicorn import UC_HOOK_MEM_WRITE, UcError           # noqa: E402
from unicorn.arm_const import (UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR,   # noqa: E402
                               UC_ARM_REG_CP_REG)

OUT = M.OUT_DIR
HZ = 24_000_000
FEL_HIGH = 0xFFFF0020
ENTRY = 0x80080000
RES = 0xAC00
BROM_REGS = {0x01C20000: 0x00001000, 0x01C20028: 0x00041801, 0x01C20050: 0x00010000, 0x01C20054: 0x00011010}
CHAL = bytes(list(range(1, 16)) + [0])


class SplSoc(SD.Smhc):
    def __init__(self, key_from=None, **kw):
        super().__init__(alias_32m=True, **kw)
        self.regs.update(BROM_REGS)
        self.tx_log = []
        self.nframes = 0
        self.key_next = 0 if key_from is not None else None
        self.uart_dll = None
        self.off_frames = 0                                  # AT32 0x21 00 frames the SPL sent (R2: power off instead of FEL)
        self.mu = None
        self.on_uart0_tx_frame = self._on_tx

    def _on_tx(self, s):
        fr = M.parse_frames(bytes(self.uart0_tx))
        while self.nframes < len(fr):
            cmd, data = fr[self.nframes]
            self.nframes += 1
            self.tx_log.append((cmd, data))
            if cmd == 0x21 and data == b"\x00":
                self.off_frames += 1
                if self.off_frames >= 3 and self.mu:
                    self.mu.emu_stop()
            if cmd == 0x16:
                self.uart0_rx.extend(M.make_frame(0x06, b"\x00\xC8"))
            elif cmd == 0x12:
                self.uart0_rx.extend(M.make_frame(0x02, b"\x24"))
            elif cmd == 0x14:
                self.uart0_rx.extend(M.make_frame(0x04, bytes(range(12))))
            elif cmd == 0x26:
                self.uart0_rx.extend(M.make_frame(0x07, bytes(range(16))))
                self.uart0_rx.extend(M.make_frame(0x23, b"\x19\x98"))     # unsolicited boot reason

    def _keys(self):
        while self.key_next is not None and self.key_next <= self.t:
            self.uart0_rx.extend(M.make_frame(0x01, b"\x06\x44"))        # Power + OK held
            self.key_next += int(0.006 * HZ)

    def mmio_r(self, uc, off, size, base):
        if 0x01C25000 <= base + off < 0x01C25100:
            self._keys()
        return super().mmio_r(uc, off, size, base)

    def mmio_w(self, uc, off, size, val, base):
        a = base + off
        if a == 0x01C25000 and (self.uart0_lcr & 0x80):
            self.uart_dll = val
        return super().mmio_w(uc, off, size, val, base)


def make_app(n=34816, seed=1):
    rnd = random.Random(seed)
    payload = bytes(rnd.getrandbits(8) for _ in range(n))
    return payload, mkapp.build_app(payload, ENTRY, ENTRY, b"emu_spl test build")


def run_spl(soc, until_entry=True):
    mu = M.new_arm926_uc()
    soc.mu = mu
    mu.mem_map(0x00000000, 0x10000)
    mu.mem_map(0x80000000, 0x02000000)                    # replaced by the DRAM model below
    mu.mem_unmap(0x80000000, 0x02000000)
    mu.mmio_map(0x80000000, 0x02000000, soc.dram_r, None, soc.dram_w, None)
    mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)
    img = open(os.path.join(OUT, "spl.sunxi"), "rb").read()
    mu.mem_write(0, img)
    sram = []

    def on_w(uc, acc, addr, size, val, ud):
        if addr < 0x10000:
            sram.append(addr)
    mu.hook_add(UC_HOOK_MEM_WRITE, on_w)
    sp = 0x6F10
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.reg_write(UC_ARM_REG_LR, 0x1234)
    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    mu.reg_write(UC_ARM_REG_CP_REG, (15, 0, 0, 1, 0, 0, 0, 0x2078))   # SCTLR.V = 1 like the BROM at SD boot
    mu.mem_map(0xFFFF0000, 0x1000)                       # BROM stub: the FEL entry address is reached, not executed
    mu.mem_write(0xFFFF0020, struct.pack("<I", 0xEAFFFFFE))
    pc = None
    from unicorn import UC_HOOK_CODE

    def stop_fel(uc, addr, size, ud):
        uc.emu_stop()
    mu.hook_add(UC_HOOK_CODE, stop_fel, begin=FEL_HIGH, end=FEL_HIGH)
    try:
        mu.emu_start(0x0, ENTRY, count=400_000_000)
    except UcError:
        pass
    pc = mu.reg_read(UC_ARM_REG_PC)
    res = bytes(mu.mem_read(RES, 0x880))
    return mu, pc, res, sram, sp


def fld(res, off):
    return struct.unpack_from("<I", res, off)[0]


def common(soc, sram, sp):
    assert not soc.spi0_touched, "SPI0 touched: %s" % soc.spi0_touched[:3]
    bad = [a for a in sram if not (0x3000 <= a < 0x3800 or RES <= a < RES + 0x880 or sp - 0x800 <= a < sp)]
    assert not bad, "SRAM writes outside bss / results / stack: %s" % [hex(a) for a in sorted(set(bad))[:6]]
    frames = soc.tx_log
    assert frames[:4] == [(0x16, b"\x00"), (0x12, b"\x00"), (0x14, b"\x00"), (0x26, CHAL)], frames[:5]
    assert frames[4:6] == [(0x25, b"\x01"), (0x21, b"\x01")], frames
    pe4 = [v for i, v in enumerate(soc.pe4_history) if i == 0 or v != soc.pe4_history[i - 1]]
    assert pe4 == [1, 0, 1], pe4
    assert soc.uart_dll == 55, soc.uart_dll


def stage_a_regs(clk):
    """final CCU/DRAMC registers of the standalone Stage A image from the same BROM entry state"""
    code = open(os.path.join(OUT, "dram_init.bin"), "rb").read()
    soc = M.F1C100sModel(initial_clocks="osc24", alias_32m=True)
    soc.regs.update(BROM_REGS)
    mu = M.new_arm926_uc()
    mu.mem_map(0x00000000, 0xC000)
    mu.mem_write(0x8800, code)
    mu.mem_write(0x8000, struct.pack("<I", 0xEAFFFFFE))
    mu.mmio_map(0x80000000, 0x02000000, soc.dram_r, None, soc.dram_w, None)
    mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)
    mu.reg_write(UC_ARM_REG_SP, 0x6F00)
    mu.reg_write(UC_ARM_REG_LR, 0x8000)
    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    mu.emu_start(0x8800, 0x8000, count=50_000_000)
    return soc.regs


def parity(soc):
    ref = stage_a_regs(None)
    for reg in (0x01C20000, 0x01C20028, 0x01C20050, 0x01C20054, 0x01C20100, 0x01C01000, 0x01C01004,
                0x01C01008, 0x01C01010):
        mask = ~(1 << 28) if reg in (0x01C20000, 0x01C20028) else 0xFFFFFFFF
        assert soc.regs.get(reg, 0) & mask == ref.get(reg, 0) & mask, \
            "reg %08x: SPL %08x != Stage A %08x" % (reg, soc.regs.get(reg, 0), ref.get(reg, 0))


def t_good():
    payload, app = make_app()
    soc = SplSoc()
    soc.disk[64 * 512:64 * 512 + len(app)] = app
    mu, pc, res, sram, sp = run_spl(soc)
    assert pc == ENTRY, "stopped at %#x, error %d stage %d" % (pc, fld(res, 0x128), fld(res, 0x124))
    assert fld(res, 0x120) == 0x314C5053 and fld(res, 0) == 0x31424453
    assert fld(res, 0x124) == 11 and fld(res, 0x128) == 0 and fld(res, 0x12C) == 0
    assert bytes(soc.dram[0x80000:0x80000 + len(payload)]) == payload, "payload not in DRAM at the load address"
    assert fld(res, 0x130) == ENTRY and fld(res, 0x134) == ENTRY and fld(res, 0x138) == len(payload)
    assert fld(res, 0x13C) == fld(res, 0x140) == mkapp.zlib.crc32(payload)
    assert fld(res, 0xD4) == 0x24 and fld(res, 0x0C) & (1 << 9), "AT32 status not recorded"
    assert fld(res, 0xB4) == 0x1998 or fld(res, 0xB0) == 0x1998, "boot reason not recorded"
    assert fld(res, 0xD8) == 0xC8 and fld(res, 0x0C) & (1 << 15), "version / launched flag"
    assert fld(res, 0x144) == 32, "DRAM size %s" % fld(res, 0x144)
    assert fld(res, 0x148) & 0xC0000000 == 0xC0000000
    common(soc, sram, sp)
    parity(soc)
    # SD side: init order then one CMD18 for the 68 payload blocks (+ the header block with CMD17)
    idx = [c[0] for c in soc.cmds if c[0] not in (55, 41)]
    assert idx == [0, 8, 2, 3, 9, 7, 16, 17, 18], idx
    assert soc.clk_writes[0] == 0x8002000E and soc.clk_writes[-1] == 0x80500001, [hex(x) for x in soc.clk_writes]
    print("  good app: SPL -> clocks/DRAM (parity with Stage A), handshake, SD init, 68 blocks CRC OK -> jump to "
          "0x%08x after %.0f ms (handshake done at %.0f ms)" % (pc, soc.t / HZ * 1000, fld(res, 0x158) / 1000.0))


def t_fail(name, mutate, code, stage, card=True, key=False, sd_cmds_expected=True):
    payload, app = make_app()
    soc = SplSoc(card=card, key_from=0 if key else None)
    soc.disk[64 * 512:64 * 512 + len(app)] = app
    mutate(soc)
    mu, pc, res, sram, sp = run_spl(soc)
    if key:                                                   # the FEL key (OK held): the BROM FEL routine
        assert pc == FEL_HIGH, "%s: stopped at %#x (error %d)" % (name, pc, fld(res, 0x128))
    else:                                                     # R2: everything else: the camera switches off (0x21 00 x3), never FEL with the power latched
        assert pc != FEL_HIGH and soc.off_frames == 3, "%s: stopped at %#x, %d power-off frames" % (name, pc, soc.off_frames)
    assert fld(res, 0x128) == code and fld(res, 0x124) == stage, \
        "%s: error %d stage %d, expected %d / %d" % (name, fld(res, 0x128), fld(res, 0x124), code, stage)
    assert fld(res, 0x120) == 0x314C5053 and fld(res, 0x08) == 2
    common(soc, sram, sp)
    if not sd_cmds_expected:
        assert not soc.cmds, "%s: SD touched" % name
    print("  %-22s -> %s, error %d at stage %d" % (name, "BROM FEL (0xFFFF0020)" if key else "camera switched off (0x21 00 x3)", code, stage))


def t_tools():
    """host side: mkapp header <-> sdw.py checks (same rules as the SPL)"""
    import importlib.util
    spec = importlib.util.spec_from_file_location("sdw_host", os.path.join(FW_DIR, "sdw", "sdw.py"))
    sdw = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(sdw)
    payload, app = make_app()
    d = sdw.check_app_image(app)
    assert d["length"] == len(payload) and d["build"] == "emu_spl test build" and d["load"] == ENTRY
    bad = bytearray(app)
    bad[512 + 100] ^= 1
    for name, img, why in (("payload bit flip", bytes(bad), "payload CRC"),
                           ("truncated", app[:-512], "file size"),
                           ("not 512-aligned", app[:-1], "multiple of 512")):
        try:
            sdw.check_app_image(img)
        except ValueError as e:
            assert why in str(e), (name, str(e))
        else:
            raise AssertionError("%s accepted" % name)
    try:
        mkapp.build_app(bytes(1983 * 512 + 1), ENTRY, ENTRY, b"x")
    except ValueError:
        pass
    else:
        raise AssertionError("oversize app accepted by mkapp")
    mkapp.build_app(bytes(1983 * 512), ENTRY, ENTRY, b"x")                  # exactly LBA 65..2047 fits
    spl = open(os.path.join(OUT, "spl.sunxi"), "rb").read()
    assert sdw.check_boot0(spl) is None, sdw.check_boot0(spl)
    print("  host tools: mkapp header round trip, corrupted / truncated / oversize images refused, spl.sunxi passes "
          "the boot0 check")


def main():
    for f in ("spl.sunxi", "dram_init.bin"):
        assert os.path.exists(os.path.join(OUT, f)), f
    print("[SPL] from the BROM SD-boot entry state")
    t_good()

    def flip_payload(soc):
        soc.disk[70 * 512 + 5] ^= 0x55

    def flip_hdr_crc(soc):
        soc.disk[64 * 512 + 0x1C] ^= 0x01

    def blank(soc):
        soc.disk[64 * 512:65 * 512] = bytes(512)

    def oversize(soc):
        _, big = make_app(40000, 2)
        h = bytearray(big[:512])
        struct.pack_into("<I", h, 0x14, 1983 * 512 + 1)
        struct.pack_into("<I", h, 0x1C, mkapp.header_crc(bytes(h)))
        soc.disk[64 * 512:65 * 512] = bytes(h)

    t_fail("bad payload CRC", flip_payload, 10, 10)
    t_fail("bad header CRC", flip_hdr_crc, 7, 8)
    t_fail("blank header (no app)", blank, 6, 8)
    t_fail("length beyond LBA 2047", oversize, 8, 8)
    t_fail("no card", lambda s: None, 4, 7, card=False)
    t_fail("FEL key (OK) held", lambda s: None, 11, 6, key=True, sd_cmds_expected=False)
    t_tools()
    print("ALL SPL OFFLINE TESTS: PASS")


if __name__ == "__main__":
    main()
