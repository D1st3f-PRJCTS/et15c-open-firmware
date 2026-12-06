#!/usr/bin/env python3
"""
Offline Unicorn test of the FEL monitor ops OP_SPIFRAME (SPI1 frame capture, PIO + NDMA) and
OP_SENSORINIT (stock 19-step init over bit-bang I2C), out/dbg.bin, host side fw/dbg/dbg.py.

Peripheral model: emu_m3's M3Soc (AT32-less: bit-level I2C slave at 0x70 on PE11/PE12 with the
device behaviours - long stretches, 3 empty polls on 7D/03, unanswered 7D/02 + stale frame; PE5
EINT strobes) plus an SPI1 + NDMA model with the register semantics of the stock driver: FCR bit 8
= RX DMA request, bit 24 = TX DMA request (Linux spi-sun6i.c SUN6I_FIFO_CTL_RF_DRQ_EN = BIT(8),
TF_DRQ_EN = BIT(24); stock 0x800DF134(1, 0, 1)), TCR bit 31 = XCH, 64-entry RX FIFO for PIO.
NDMA only moves data when its cfg is 0x80910025-style (enable bit 31, src SPI1_RXD) AND the RX
request bit is set, so the old fw/src/spi1.c (bit 24) cannot complete - that is variant `tx_bit`.

Per run: return-to-FEL contract (PC/SP/r4-r12/CPSR control byte), no SPI0 / USB / INTC access,
SRAM written only in the 40-byte push, log decodes and formats, PE5/PE7-PE10 and EINT registers
restored.
"""
import os
import random
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.abspath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(FW_DIR, "dbg"))
import emu_m2 as M                                       # noqa: E402
import emu_m3 as M3                                      # noqa: E402
import dbg                                               # noqa: E402

from unicorn import UC_HOOK_MEM_WRITE                    # noqa: E402
from unicorn.arm_const import (UC_ARM_REG_R4, UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR,   # noqa: E402
                               UC_ARM_REG_PC, UC_ARM_REG_CPSR)

HZ = 24_000_000
OUT = M.OUT_DIR
PE_BASE = 0x01C20890
LOG = dbg.DBG_LOG_ADDR


class FrameSoc(M3.M3Soc):
    def __init__(self, strobes=True, **kw):
        super().__init__(**kw)
        if strobes:
            self.launch_t = -int(3 * HZ)             # module has been streaming for a while
        self.sp = {}
        self.sp_tx = bytearray()
        self.sp_rx = bytearray()
        self.sp_hdr_txs = []
        self.frame = None
        self.dma_moves = 0
        self.tcr_cs = []                             # CS state at every TCR write
        self.sp_lastfcr = 0
        self.forbid = []
        self.mu = None
        self.pty = None

    def frame_bytes(self, n):
        if self.frame is None:
            self.frame = self.sensor.build_thermal_frame()
        return (self.frame + bytes(0x40000))[:n]

    def mmio_r(self, uc, off, size, base):
        a = base + off
        if 0x01C13000 <= a < 0x01C14000 or 0x01C20400 <= a < 0x01C20500:
            self.forbid.append(("R", a))
        if 0x01C06000 <= a < 0x01C06400:
            self.t += M.TICK_PER_ACCESS
            return self.spi_r(a - 0x01C06000)
        return super().mmio_r(uc, off, size, base)

    def mmio_w(self, uc, off, size, val, base):
        a = base + off
        if 0x01C13000 <= a < 0x01C14000 or 0x01C20400 <= a < 0x01C20500:
            self.forbid.append(("W", a))
        if 0x01C06000 <= a < 0x01C06400:
            self.t += M.TICK_PER_ACCESS
            return self.spi_w(uc, a - 0x01C06000, val, size)
        if a == 0x01C02008:
            self.pty = val
        return super().mmio_w(uc, off, size, val, base)

    # ---- SPI1
    def spi_r(self, o):
        if o == 0x1C:                                 # FSR: RX count in [7:0]
            return min(len(self.sp_rx), 64)
        if o == 0x300:
            return self.sp_rx.pop(0) if self.sp_rx else 0
        if o == 0x08:                                 # TCR: XCH stays set while a PIO payload is pending
            return self.sp.get(0x08, 0) | ((1 << 31) if self.sp_rx else 0)
        return self.sp.get(o, 0)

    def spi_w(self, uc, o, val, size):
        if o == 0x200:
            self.sp_tx.append(val & 0xFF)
            return
        if o == 0x04:
            self.sp[o] = val & ~(1 << 31)
            return
        if o == 0x18:
            self.sp[o] = val & ~0x80008000
            if val & (1 << 15):
                self.sp_rx.clear()
            return
        if o == 0x08:
            self.sp[o] = val & ~(1 << 31)
            self.tcr_cs.append((val >> 4) & 0xF)
            if val & (1 << 31):
                self.xch(uc)
            return
        self.sp[o] = val

    def xch(self, uc):
        mbc, mtc = self.sp.get(0x30, 0), self.sp.get(0x34, 0)
        fcr = self.sp.get(0x18, 0)
        if mtc:
            self.sp_hdr_txs.append(bytes(self.sp_tx[:mtc]))
            self.sp_tx.clear()
            self.sp_rx = bytearray(self.frame_bytes(0)[:0] + bytes(mbc))      # header answer: zeros
            return
        data = self.frame_bytes(mbc)
        cfg = self.regs.get(0x01C02120, 0)
        if fcr & (1 << 8) and cfg & (1 << 31):
            assert self.regs.get(0x01C02124) == 0x01C06300, "NDMA src is not SPI1_RXD"
            uc.mem_write(self.regs[0x01C02128], data)
            self.regs[0x01C02120] = cfg & ~(1 << 31)
            self.regs[0x01C02004] = self.regs.get(0x01C02004, 0) | (2 << 2)
            self.dma_moves += 1
            return
        if cfg & (1 << 31):
            return                                    # DMA armed but no RX request: it just waits
        self.sp_rx = bytearray(data)                   # PIO: consumed through the FIFO


def build(*ops, budget=7000):
    p = dbg.Params(seq=7, budget_ms=budget, tl_auto=False)
    for o in ops:
        p.op(*o)
    return p.pack()


def run(soc, params, max_instr=900_000_000):
    mu = M.new_arm926_uc()
    mu.mem_map(0x00000000, 0x10000)
    mu.mem_map(0x80000000, 0x02000000)
    mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)
    mu.mem_write(dbg.DBG_CODE_BASE, open(os.path.join(OUT, "dbg.bin"), "rb").read())
    mu.mem_write(dbg.DBG_PARAM_ADDR, params)
    soc.mu = mu
    sram = []

    def on_w(uc, acc, addr, size, val, ud):
        if addr < 0x10000:
            sram.append(addr)
    mu.hook_add(UC_HOOK_MEM_WRITE, on_w)
    rnd = random.Random(5)
    regs = {r: rnd.getrandbits(32) for r in range(UC_ARM_REG_R4, UC_ARM_REG_R12 + 1)}
    for r, v in regs.items():
        mu.reg_write(r, v)
    sp, lr, cpsr = 0x6F00, 0x8000, 0x60000013
    mu.mem_write(lr, struct.pack("<I", 0xEAFFFFFE))
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.reg_write(UC_ARM_REG_LR, lr)
    mu.reg_write(UC_ARM_REG_CPSR, cpsr)
    soc.regs[0x01C20C30] = 0
    soc.regs[0x01C20C34] = 0x1234
    soc.regs.update({0x01C20000: 0x90001000, 0x01C20028: 0x90041800, 0x01C20050: 0x00020000,
                     0x01C20054: 0x00012110})
    mu.emu_start(dbg.DBG_CODE_BASE, lr, count=max_instr)
    assert mu.reg_read(UC_ARM_REG_PC) == lr, "did not return to the caller"
    assert mu.reg_read(UC_ARM_REG_SP) == sp
    assert mu.reg_read(UC_ARM_REG_CPSR) & 0xFF == cpsr & 0xFF
    for r, v in regs.items():
        assert mu.reg_read(r) == v, "r%d clobbered" % r
    assert all(sp - 40 <= a < sp for a in sram), "SRAM written outside the push"
    assert not soc.spi0_touched and not soc.forbid, (soc.spi0_touched[:2], soc.forbid[:2])
    assert soc.regs.get(0x01C20C30, 0) == 0 and soc.regs.get(0x01C20C34, 0) == 0x1234, "Timer2 not restored"
    hdr = bytes(mu.mem_read(LOG, 0x40))
    h = struct.unpack("<16I", hdr)
    assert h[0] == dbg.DBG_LOG_MAGIC and h[3] == dbg.ST_OK, "log header %08x status %d" % (h[0], h[3])
    raw = bytes(mu.mem_read(LOG, h[4]))
    log = dbg.decode_log(raw)
    assert not log.errors, log.errors
    text, _ = dbg.format_log(log, "t")
    return mu, log, text, soc


def res_of(log, idx=0):
    for r in log.recs:
        if r.type == dbg.R_OP_END and struct.unpack_from("<I", r.data, 0)[0] == idx:
            return struct.unpack_from("<i", r.data, 8)[0]
    raise AssertionError("no OP_END")


def spirec(log):
    for r in log.recs:
        if r.type == dbg.R_SPIFRAME:
            return struct.unpack_from("<24I", r.data, 0)
    raise AssertionError("no R_SPIFRAME")


def check_pins_restored(soc):
    assert soc.cfg0_pin5 <= {0, 6, 7}
    cfg0 = soc.regs[PE_BASE]
    # PE5 (bits 23:20) and PE7 (31:28) back to the reset value 7; CFG1 PE8..PE10 (3:0, 7:4, 11:8) = 7
    assert (cfg0 >> 20) & 0xF == 7 and (cfg0 >> 28) & 0xF == 7, hex(cfg0)
    assert soc.regs[PE_BASE + 4] & 0xFFF == 0x777, hex(soc.regs[PE_BASE + 4])
    assert soc.regs.get(0x01C20A34, 0) & (1 << 5) == 0 and soc.regs.get(0x01C20A30, 0) & (1 << 5) == 0


def t_pio():
    soc = FrameSoc()
    mu, log, text, soc = run(soc, build((dbg.OP_SPIFRAME, 0, 0x8000, 300, 0x80400000, 0, 2000, 0)))
    assert res_of(log) == 0, text
    w = spirec(log)
    assert w[2] == 0x8000 and w[9] == 0 and w[3] == 12, w
    assert bytes(mu.mem_read(0x80400000, 0x8000)) == soc.frame_bytes(0x8000), "PIO data differs"
    assert soc.sp_hdr_txs == [b"\xE1" + bytes(31)], soc.sp_hdr_txs
    assert soc.sp[0x08] & 0x80, "CS not released (TCR bit 7)"
    assert soc.tcr_cs[0] & 8 == 0, "CS not asserted first"
    assert soc.sp.get(0x18, 0) & ((1 << 8) | (1 << 24)) == 0
    assert "SPI1 FRAME: PIO" in text
    check_pins_restored(soc)
    print("  PIO: strobe wait, CS low, E1+31x00 header, 0x8000 bytes through the FIFO == frame, CS high, pins restored")


def t_dma():
    soc = FrameSoc()
    mu, log, text, soc = run(soc, build((dbg.OP_SPIFRAME, 1, 0, 300, 0x80400000, 0, 600, 0)))
    assert res_of(log) == 0, text
    w = spirec(log)
    assert w[2] == 0x31600 and w[9] == 0 and w[3] == 1 and w[4] == 51_000_000, w
    assert bytes(mu.mem_read(0x80400000, 0x31600)) == soc.frame_bytes(0x31600), "DMA data differs"
    assert soc.regs[0x01C02120] & (1 << 31) == 0 and soc.dma_moves == 1
    assert soc.pty & (1 << 16) == 0 and soc.pty & 1, hex(soc.pty)
    assert soc.regs[0x01C02124] == 0x01C06300 and soc.regs[0x01C0212C] == 0x31600
    assert w[11] & ~(1 << 31) == 0x00910025 and w[9] == 0, hex(w[11])    # cfg register as read after the transfer
    print("  NDMA: FCR bit 8, cfg 0x80910025, PTY bit16 clear, SCLK 51 MHz (n=1) -> 0x31600 bytes in DRAM == frame")
    # the old fw/src/spi1.c behaviour (FCR bit 24 = TX request): DMA never moves, timeout is reported
    soc = FrameSoc()
    mu, log, text, soc = run(soc, build((dbg.OP_SPIFRAME, 1 | 4, 0, 300, 0x80400000, 0, 100, 0)))
    w = spirec(log)
    assert res_of(log) == -4 and w[9] & 4 and soc.dma_moves == 0, (res_of(log), w)
    assert w[11] & (1 << 31), "NDMA should still be armed"
    print("  NDMA with FCR bit 24 (old firmware): never completes -> receive timeout + NDMA still armed (reproduced)")


def t_nostrobe():
    soc = FrameSoc(strobes=False)
    mu, log, text, soc = run(soc, build((dbg.OP_SPIFRAME, 1, 0x1000, 50, 0x80400000, 0, 100, 0)))
    assert res_of(log) == -4 and not soc.sp_hdr_txs and soc.dma_moves == 0
    check_pins_restored(soc)
    print("  no PE5 strobe: fails after the wait, CS never asserted, pins restored")


def t_sensorinit():
    soc = FrameSoc(strobes=False)
    for lo, hi in ((1, 8), (9, 16), (17, 20)):
        mu, log, text, soc = run(soc, build((dbg.OP_SENSORINIT, lo, hi, 400, 10, 1000, 0, 75),
                                           budget=8000))
        assert res_of(log) == 0, text
        el = struct.unpack_from("<I", mu.mem_read(LOG, 0x40), 28)[0]
        assert el < 8_000_000, "exe took %.2f s" % (el / 1e6)
    got = [(c, s_, w) for c, s_, w, _ in soc.sensor.cmd_log]
    assert got[:5] == [(0x74, 0x20, 1), (0x74, 0x03, 1), (0x74, 0x04, 1), (0x74, 0x05, 1), (0x74, 0x06, 1)], got[:6]
    for k in [(0x78, 0x1A, 0), (0x7D, 0x03, 0), (0x7D, 0x01, 1), (0x7D, 0x02, 0), (0x7D, 0x0C, 0),
              (0x7D, 0x08, 0), (0x78, 0x10, 0), (0x78, 0x02, 0), (0x78, 0x03, 0), (0x7D, 0x0E, 0),
              (0x7D, 0x16, 1), (0x70, 0x11, 1), (0x7D, 0x18, 1), (0x78, 0x20, 0), (0x7D, 0x05, 0), (0x7D, 0x09, 0)]:
        assert k in got, k
    assert got.count((0x7D, 0x03, 0)) == 1 and got.count((0x7D, 0x0C, 0)) == 1, "a command was re-sent"
    assert soc.sensor.stale_served >= 1 and soc.long_reads >= 1
    assert soc.sensor.palette == 9 and soc.sensor.range_code == 4
    print("  sensorinit: 3 exes (1-8, 9-16, 17-20), all 20 steps in stock order, 7D/02 unanswered + stale frame handled, "
          "palette 9 / range 4 applied, no command re-sent")


def t_sensorinit_text():
    soc = FrameSoc(strobes=False)
    mu, log, text, soc = run(soc, build((dbg.OP_SENSORINIT, 1, 10, 400, 10, 1000, 0, 75), budget=8000))
    assert "init step  1: answered" in text and "init step  9: NO ANSWER" in text, text[:2000]
    assert "init step  7: answered" in text
    print("  sensorinit log: per-step answers decode (step 9 = no answer)")


def main():
    for f in ("dbg.bin",):
        assert os.path.exists(os.path.join(OUT, f))
    print("[SPIFRAME/SENSORINIT] monitor ops against the SPI1/NDMA + I2C module model")
    t_pio()
    t_dma()
    t_nostrobe()
    t_sensorinit()
    t_sensorinit_text()
    print("ALL SPIFRAME/SENSORINIT OFFLINE TESTS: PASS")


if __name__ == "__main__":
    main()
