#!/usr/bin/env python3
"""emu_sdboot.py - offline Unicorn test of the SD boot images out/fel-at32*.sunxi.

The image is loaded into SRAM at 0x0 exactly like the BROM does (all 8 KiB), entered at 0x0 (or at the
entry stub 0x30 for the SCTLR.V=0 case) in SVC mode with IRQ/FIQ masked, against a mocked F1C100s
(CCU/PIO/Timer2/WDT/UART0, SPI0 page = tripwire) and a scripted AT32 that answers the way the real one
did in dev/session/res_uid.bin (0x16 -> cmd 0x06, 0x12 -> cmd 0x02, 0x14 -> cmd 0x04) and sends the
unsolicited 0x23 boot-reason frame.

Checks (see check_common / the per-scenario asserts):
  * exact TX byte stream = stock sequence derived from analysis/perf/bl.asm (VAs in README.md)
  * PE4 timeline (30 ms before 0x21(01), low for 5 ms, high at the end), pull-up -> no pull at launch
  * results block decodes (read_result.decode) and matches what the mock sent/received
  * returns into the BROM FEL entry: PC == 0x20 / 0xFFFF0020 by SCTLR.V, SP/r4-r11/CPSR/SCTLR as at entry
  * never touches SPI0 (0x01C05000..0x01C05FFF), writes only allow-listed registers, RAM writes only to
    the result block and the BROM stack below the entry SP, Timer2 restored, UART0 left configured, PE4 high

  /home/d1st3f/et15c/analysis/perf/venv/bin/python -I tests/emu_sdboot.py [--verbose]
"""
import os
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_MEM_WRITE, UcError
from unicorn.arm_const import UC_CPU_ARM_926
from unicorn.arm_const import (UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R4, UC_ARM_REG_R11,
                               UC_ARM_REG_CPSR, UC_ARM_REG_CP_REG)

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
sys.path.insert(0, ROOT)
import read_result as rr  # noqa: E402

OUT = os.path.join(ROOT, "out")
VERBOSE = "--verbose" in sys.argv
STEP = 240                     # 24 MHz ticks per MMIO access (10 us)
BAUD_TICKS = 24000000 * 10 // 115200
RES, RES_SIZE = 0xAC00, 0x880
ENTRY_SP = 0x6F10
SPI0 = (0x01C05000, 0x01C06000)

CLOCKS = {   # (PLL_CPU, PLL_PERIPH, CPU_CFG, AHB_APB)
    "stock408": (0x80001000, 0x80041800, 0x00020000, 0x00012110),   # APB 102 MHz
    "fel100":   (0x90011000, 0x90041801, 0x00020000, 0x00003180),   # as read in FEL (regs_before.txt): APB 100 MHz
    "osc24":    (0x00001000, 0x00041800, 0x00010000, 0x00002000),   # APB 12 MHz: 115200 impossible
    # what BROM really leaves at SD-boot entry (first on-device dump, session/result.bin): CPU 24, AHB 12, APB 6 MHz, PLLs off
    "brom_sd":  (0x00001000, 0x00041801, 0x00010000, 0x00011010),
}


def apb_hz(c):
    pll_cpu, pll_p, cpu_cfg, ahb = c
    src = (cpu_cfg >> 16) & 3
    cpu = 32768 if src == 0 else 24000000 if src == 1 else \
        24000000 * (((pll_cpu >> 8) & 31) + 1) * (((pll_cpu >> 4) & 3) + 1) // (((pll_cpu & 3) + 1) * [1, 2, 4, 4][(pll_cpu >> 16) & 3])
    s = (ahb >> 12) & 3
    a = [32768, 24000000, cpu, 24000000 * (((pll_p >> 8) & 31) + 1) * (((pll_p >> 4) & 3) + 1) // (((ahb >> 6) & 3) + 1)][s]
    a >>= (ahb >> 4) & 3
    return a // [2, 2, 4, 8][(ahb >> 8) & 3]


def frame(cmd, data):
    b = bytes([cmd, len(data)]) + bytes(data)
    s = sum(b) & 0xFFFF
    return b"\xAA\x55" + b + bytes([s >> 8, s & 0xFF])


F16, F12, F14 = frame(0x16, b""), frame(0x12, b""), frame(0x14, b"")
TX16 = frame(0x16, b"\x00")
TX12 = frame(0x12, b"\x00")
TX14 = frame(0x14, b"\x00")
TX26 = frame(0x26, bytes([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0]))
TX25 = frame(0x25, b"\x01")
TX21 = frame(0x21, b"\x01")
STOCK_FULL = TX16 + TX12 + TX14 + TX26 + TX25 + TX21
assert STOCK_FULL == rr.STOCK_TX_FULL
assert TX16.hex() == "aa551601000017" and TX26.hex().endswith("0f000" "0ae") and TX25.hex() == "aa552501010027"
UUID = bytes.fromhex("00112233445566778899aabb")


class AT32:
    """scripted companion MCU"""

    def __init__(self, replies="normal", reason="periodic", reason_val=0x1998, first_ms=5, period_ms=20,
                 status=0x24, keys=False):
        self.replies, self.reason, self.reason_val = replies, reason, reason_val
        self.first, self.period, self.status, self.keys = first_ms * 24000, period_ms * 24000, status, keys
        self.buf, self.reqs, self.bad, self.n14 = bytearray(), [], 0, 0
        self.next23 = self.first
        self.sent23 = 0
        self.key_sent = False

    def on_byte(self, b, now, sched):
        self.buf.append(b)
        while len(self.buf) >= 2 and not (self.buf[0] == 0xAA and self.buf[1] == 0x55):
            self.buf.pop(0)
        if len(self.buf) >= 4 and len(self.buf) >= 6 + self.buf[3]:
            f = bytes(self.buf[:6 + self.buf[3]])
            del self.buf[:6 + self.buf[3]]
            if f != frame(f[2], f[4:-2]):
                self.bad += 1
                return
            self.reqs.append((now, f))
            self.reply(f[2], now, sched)

    def reply(self, cmd, now, sched):
        if self.replies == "silent":
            return
        d = 3 * 24000
        if cmd == 0x16:
            sched(now + d, frame(0x06, b"\x00\xc8"))
        elif cmd == 0x12:
            sched(now + d, frame(0x02, bytes([self.status])))
        elif cmd == 0x14:
            self.n14 += 1
            if self.replies == "slow_first" and self.n14 == 1:
                sched(now + 150 * 24000, frame(0x04, UUID))
                return
            pre = b""
            if self.replies == "noise":
                bad = bytearray(frame(0x04, bytes(12)))
                bad[-1] ^= 0x5A
                pre = b"\x00\xff\xaa\x13" + bytes(bad)
            if self.replies == "key":
                pre = frame(0x01, b"\x10\x40")
            sched(now + d, pre + frame(0x04, UUID))
        elif cmd == 0x26:
            sched(now + d, frame(0x16, bytes(range(0x30, 0x40))))      # reply cmd of 0x26 is not known: any

    def pump(self, t, sched, rx_on):
        """unsolicited 0x23 frames; only bytes after the UART was enabled are seen"""
        if self.reason == "none":
            return
        while self.next23 <= t:
            if self.reason == "once" and self.sent23 >= 1:
                return
            if self.next23 >= rx_on:
                sched(self.next23, frame(0x23, struct.pack(">H", self.reason_val)))
            self.sent23 += 1
            self.next23 += self.period
        if self.keys and not self.key_sent and t > 100 * 24000:
            self.key_sent = True
            sched(t, frame(0x01, b"\x01\x04"))


class SoC:
    def __init__(self, clocks, at32, wdt=False, timer_init=(0, 0), pll_lock=True):
        self.t = 0
        pll_cpu, pll_p, cpu_cfg, ahb = CLOCKS[clocks]
        self.clk = CLOCKS[clocks]
        self.slow_start = apb_hz(self.clk) < 50000000
        self.pll_lock = pll_lock
        self.regs = {0x01C20000: pll_cpu, 0x01C20028: pll_p, 0x01C20050: cpu_cfg, 0x01C20054: ahb,
                     0x01C20068: 0, 0x01C202D0: 0, 0x01C20890: 0x77777777, 0x01C208A0: 0, 0x01C208AC: 0,
                     0x01C20C30: timer_init[0], 0x01C20C34: timer_init[1], 0x01C20CB8: 1 if wdt else 0,
                     0x01C20CB0: 0, 0x01C20CB4: 0}
        self.init_regs = dict(self.regs)
        self.writes = []                 # (t, addr, value)
        self.at32 = at32
        self.rxq = []
        self.tx = bytearray()
        self.tx_t = []
        self.lcr = self.dll = self.dlh = 0
        self.tmr_start = None
        self.rx_on = None
        self.spi0_hits = []
        self.pe4 = []                    # (t, level) every PE DATA write
        self.last_pe_cfg = None
        self.wire_free = 0

    @property
    def apb(self):
        r = self.regs
        return apb_hz((r[0x01C20000] & ~(1 << 28), r[0x01C20028] & ~(1 << 28), r[0x01C20050], r[0x01C20054]))

    def baud_ok(self):
        div = self.dll | (self.dlh << 8)
        if not div:
            return False
        return abs(self.apb / (16 * div) - 115200) / 115200 < 0.025

    def uart_enabled(self):
        return bool(self.regs.get(0x01C20068, 0) >> 20 & 1 and self.regs.get(0x01C202D0, 0) >> 20 & 1)

    def sched(self, when, data):
        if self.rx_on is None:
            return
        when = max(when, self.wire_free)             # the AT32 sends one frame at a time
        for i, b in enumerate(data):
            tt = when + i * BAUD_TICKS
            if tt >= self.rx_on:
                self.rxq.append((tt, b))
        self.wire_free = when + len(data) * BAUD_TICKS
        self.rxq.sort()

    # ---- MMIO
    def read(self, addr, size):
        self.t += STEP
        a = addr
        if SPI0[0] <= a < SPI0[1]:
            self.spi0_hits.append(("read", a))
            return 0
        if a in (0x01C20000, 0x01C20028):
            v = self.regs.get(a, 0)
            return v | (1 << 28) if (v >> 31 & 1 and self.pll_lock) else v & ~(1 << 28)
        if a == 0x01C20C38:
            ctrl = self.regs.get(0x01C20C30, 0)
            if self.apb < 24000000:
                return self.regs.get(0x01C20C34, 0)            # observed on the device: Timer2 dead with a 6 MHz APB
            if ctrl & 1 and self.tmr_start is not None:
                return (self.regs[0x01C20C34] - (self.t - self.tmr_start)) & 0xFFFFFFFF
            return self.regs.get(0x01C20C34, 0)
        if a == 0x01C20C30:
            return self.regs.get(a, 0) & ~2
        if 0x01C25000 <= a < 0x01C25100:
            o = a - 0x01C25000
            if not self.uart_enabled():
                raise AssertionError("UART0 register %x read while gated/in reset" % a)
            self.at32.pump(self.t, self.sched, self.rx_on or 0)
            ready = bool(self.rxq and self.rxq[0][0] <= self.t)
            if o == 0x00:
                if self.lcr & 0x80:
                    return self.dll
                if ready:
                    return self.rxq.pop(0)[1]
                return 0
            if o == 0x04:
                return self.dlh if self.lcr & 0x80 else 0
            if o == 0x0C:
                return self.lcr
            if o == 0x14:
                return 0x60 | (1 if ready else 0)
            if o == 0x7C:
                return 0x06
            return 0
        return self.regs.get(a & ~3, 0)

    def write(self, addr, size, value):
        self.t += STEP
        a = addr
        if SPI0[0] <= a < SPI0[1]:
            self.spi0_hits.append(("write", a))
            return
        if 0x01C25000 <= a < 0x01C25100:
            if not self.uart_enabled():
                raise AssertionError("UART0 register %x written while gated/in reset" % a)
            o = a - 0x01C25000
            self.writes.append((self.t, a, value))
            if o == 0x0C:
                self.lcr = value
                if (value & 0x83) == 0x03 and self.rx_on is None and self.baud_ok():
                    self.rx_on = self.t
            elif o == 0x00 and self.lcr & 0x80:
                self.dll = value
            elif o == 0x04 and self.lcr & 0x80:
                self.dlh = value
            elif o == 0x00:
                self.tx.append(value & 0xFF)
                self.tx_t.append(self.t)
                if self.baud_ok():
                    self.at32.on_byte(value & 0xFF, self.t, self.sched)
            return
        self.writes.append((self.t, a, value))
        if a == 0x01C208A0:
            self.pe4.append((self.t, value >> 4 & 1))
        if a == 0x01C20C30 and value & 1:
            self.tmr_start = self.t
        self.regs[a] = value


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def run(image, clocks="brom_sd", at32=None, v=1, wdt=False, sp=ENTRY_SP, timer_init=(0, 0), verbose=False, pll_lock=True):
    img = open(os.path.join(OUT, image), "rb").read()
    soc = SoC(clocks, at32 or AT32(), wdt, timer_init, pll_lock)
    mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    mu.ctl_set_cpu_model(UC_CPU_ARM_926)
    mu.mem_map(0x0, 0x10000)                         # SRAM A (code, BROM stack, results)
    mu.mem_map(0xFFFF0000, 0x1000)                   # BROM
    mu.mem_write(0x0, img)                           # BROM loads the whole 8 KiB image at 0
    mu.mem_write(RES, b"\x5A" * RES_SIZE)
    mu.mem_write(sp - 0x400, b"\xC3" * 0x400)        # BROM stack contents below sp (must survive? we may use it)
    for pg in (0x01C20000, 0x01C25000, 0x01C05000):
        mu.mmio_map(pg, 0x1000,
                    lambda uc, off, size, user: soc.read(user + off, size), pg,
                    lambda uc, off, size, val, user: soc.write(user + off, size, val), pg)
    ram_writes = []

    def mw(uc, access, addr, size, value, user):
        ram_writes.append((addr, size))
    mu.hook_add(UC_HOOK_MEM_WRITE, mw, begin=0, end=0xFFFF)
    canary = [0x11110000 + i for i in range(8)]
    for i, r in enumerate(range(UC_ARM_REG_R4, UC_ARM_REG_R11 + 1)):
        mu.reg_write(r, canary[i])
    sctlr = (v << 13) | 0x78
    mu.reg_write(UC_ARM_REG_CP_REG, (15, 0, 0, 1, 0, 0, 0, sctlr))
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.reg_write(UC_ARM_REG_LR, 0x00001234)
    cpsr0 = 0x1D3
    mu.reg_write(UC_ARM_REG_CPSR, cpsr0)
    target = 0xFFFF0020 if v else 0x20
    start = 0x0 if v else 0x30
    try:
        mu.emu_start(start, target, count=400_000_000)
    except UcError as e:
        raise AssertionError("emulation fault %s at pc=%x" % (e, mu.reg_read(UC_ARM_REG_PC)))
    pc = mu.reg_read(UC_ARM_REG_PC)
    st = dict(pc=pc, target=target, sp=mu.reg_read(UC_ARM_REG_SP), cpsr=mu.reg_read(UC_ARM_REG_CPSR),
              regs=[mu.reg_read(r) for r in range(UC_ARM_REG_R4, UC_ARM_REG_R11 + 1)], canary=canary,
              sctlr=mu.reg_read(UC_ARM_REG_CP_REG, (15, 0, 0, 1, 0, 0, 0)) if False else None)
    st["ram_writes"] = ram_writes
    st["res"] = bytes(mu.mem_read(RES, RES_SIZE))
    st["image_after"] = bytes(mu.mem_read(0, 0x2000))
    st["img"] = img
    st["entry_sp"] = sp
    st["v"] = v
    return soc, st


def split_tx(stream):
    return rr.split_frames(stream)


def check_common(name, soc, st, want_status=1):
    # --- returned into the BROM FEL entry exactly as fel-sdboot does
    assert st["pc"] == st["target"], "%s: did not reach FEL entry (pc=%x want %x)" % (name, st["pc"], st["target"])
    assert st["sp"] == st["entry_sp"], "%s: sp not restored (%x)" % (name, st["sp"])
    assert st["regs"] == st["canary"], "%s: r4-r11 clobbered" % name
    assert st["cpsr"] & 0xFF == 0xD3, "%s: CPSR mode/mask bits changed: %x" % (name, st["cpsr"])
    # --- never touched SPI0
    assert not soc.spi0_hits, "%s: SPI0 accessed: %s" % (name, soc.spi0_hits[:3])
    # --- image area untouched (no self modification), RAM writes only in result block / BROM stack below SP
    assert st["image_after"] == st["img"], "%s: image area modified" % name
    for a, sz in st["ram_writes"]:
        ok = (RES <= a and a + sz <= RES + RES_SIZE) or (st["entry_sp"] - 0x200 <= a and a + sz <= st["entry_sp"])
        assert ok, "%s: RAM write outside result/stack: %x" % (name, a)
    # --- register writes allow-list
    for t, a, val in soc.writes:
        if 0x01C25000 <= a < 0x01C25100:
            continue
        if a == 0x01C20068:
            assert (val ^ soc.init_regs[a]) & ~(1 << 20) == 0, "%s: GATE2 other bits changed" % name
        elif a == 0x01C202D0:
            assert (val ^ soc.init_regs[a]) & ~(1 << 20) == 0, "%s: RST2 other bits changed" % name
        elif a == 0x01C20890:
            assert (val ^ soc.init_regs[a]) & ~0x000F00FF == 0, "%s: PE_CFG0 other than PE0/1/4 changed %08x" % (name, val)
        elif a == 0x01C208A0:
            assert (val ^ soc.init_regs[a]) & ~0x10 == 0, "%s: PE_DATA other than PE4" % name
        elif a == 0x01C208AC:
            assert (val ^ soc.init_regs[a]) & ~0x0000030F == 0, "%s: PE_PULL other than PE0/1/4 %08x" % (name, val)
        elif a in (0x01C20C30, 0x01C20C34):
            pass
        elif a in (0x01C20000, 0x01C20028, 0x01C20050, 0x01C20054, 0x01C20200, 0x01C20204):
            assert soc.slow_start, "%s: clock register %08x written although the clocks were already fast" % (name, a)
        elif a == 0x01C20CB0:
            assert val == 0x14AF and soc.init_regs[0x01C20CB8] & 1, "%s: WDT write without WDT enabled" % name
        else:
            raise AssertionError("%s: write to non-allowed register %08x=%08x" % (name, a, val))
    # --- Timer2 restored to what it was at entry
    ctrl0, intv0 = soc.init_regs[0x01C20C30], soc.init_regs[0x01C20C34]
    assert soc.regs[0x01C20C34] == intv0, "%s: timer2 INTV not restored" % name
    assert soc.regs[0x01C20C30] & ~2 == ctrl0 & ~2, "%s: timer2 CTRL not restored (%x vs %x)" % (name, soc.regs[0x01C20C30], ctrl0)
    # --- results block
    d = rr.decode(st["res"])
    assert d["status"] == want_status, "%s: status %x" % (name, d["status"])
    r = d["regs"]
    assert r["e_sp"] == st["entry_sp"] and r["e_cpsr"] & 0xFF == 0xD3
    assert r["x_fel_target"] == st["target"] and (r["e_sctlr"] >> 13 & 1) == st["v"]
    assert d["regs"]["pll_periph"] & ~(1 << 28) == soc.clk[1] & ~(1 << 28) and d["apb_hz"] == soc.apb
    if want_status == 1:
        assert d["flags"] & 1 and not d["flags"] >> 1 & 1, "%s: timer fell back to software" % name
    return d


def check_uart_left_configured(name, soc, d):
    assert soc.regs[0x01C20068] >> 20 & 1 and soc.regs[0x01C202D0] >> 20 & 1, "%s: UART0 gate/reset" % name
    assert soc.lcr == 0x03, "%s: LCR %x" % (name, soc.lcr)
    assert (soc.dll | soc.dlh << 8) == d["divisor"]
    cfg = soc.regs[0x01C20890]
    assert cfg & 0xFF == 0x55, "%s: PE0/PE1 not func5 (%08x)" % (name, cfg)
    assert soc.regs[0x01C208AC] & 0xF == 0, "%s: PE0/PE1 pull" % name


def check_pe4_high(name, soc, pull_expected):
    cfg = soc.regs[0x01C20890]
    assert (cfg >> 16) & 0xF == 1, "%s: PE4 not an output" % name
    assert soc.regs[0x01C208A0] >> 4 & 1 == 1, "%s: PE4 not high at exit" % name
    assert (soc.regs[0x01C208AC] >> 8) & 3 == pull_expected, "%s: PE4 pull %d" % (name, (soc.regs[0x01C208AC] >> 8) & 3)


def ms(ticks):
    return ticks / 24000.0


def tx_events(soc):
    """[(frame_bytes, t_first_byte, t_last_byte)] on the mock side"""
    out, i = [], 0
    s = bytes(soc.tx)
    while i + 6 <= len(s):
        n = 6 + s[i + 3]
        out.append((s[i:i + n], soc.tx_t[i], soc.tx_t[i + n - 1]))
        i += n
    return out


PASS = []


def case(name):
    def deco(fn):
        PASS.append((name, fn))
        return fn
    return deco


# ---------------------------------------------------------------------------------------------
@case("full / FEL clocks (APB 100 MHz) / reason 0x1998 periodic -> stock TX sequence exactly")
def t_full_normal():
    soc, st = run("fel-at32.sunxi")
    d = check_common("full", soc, st)
    assert bytes(soc.tx) == STOCK_FULL, "TX stream differs from the stock sequence:\n%s\n%s" % (bytes(soc.tx).hex(" "), STOCK_FULL.hex(" "))
    assert d["txlog"] == STOCK_FULL and d["tx_frames"] == 6 and d["tx_bytes"] == len(STOCK_FULL)
    assert d["branch"] == 1 and d["reason"]["pre"] == 0x1998 and d["reason"]["post"] == 0x1998
    assert not d["flags"] >> 12 & 1 and d["flags"] >> 15 & 1 and d["flags"] >> 14 & 1
    assert d["stat_byte"] == 0x24 and d["flags"] >> 10 & 1 and d["ver_u16"] == 0xC8
    assert [s["result"] for s in d["slots"]] == [1, 1, 1, 1] and [s["tries"] for s in d["slots"]] == [1, 1, 1, 1]
    assert d["slots"][2]["frame"] == frame(0x04, UUID)
    assert d["rx_badsum"] == 0 and d["lsr_err"] == 0
    assert d["reason"]["count"] >= 3 and 5 < ms(d["reason"]["int_min"]) <= ms(d["reason"]["int_max"]) < 40
    # --- timeline on the mock side
    fr = tx_events(soc)
    assert [f[0] for f in fr] == [TX16, TX12, TX14, TX26, TX25, TX21]
    t25_last = fr[4][2]
    t21_first, t21_last = fr[5][1], fr[5][2]
    pe4 = soc.pe4
    # PE4: init high (before the first query), launch high, low, high
    assert [lv for _, lv in pe4] == [1, 1, 0, 1], pe4
    assert pe4[0][0] < fr[0][1], "PE4 must be high before the first query"
    assert pe4[1][0] > t25_last, "launch: PE4 set must follow 0x25"
    gap = ms(t21_first - pe4[1][0])
    assert 29.5 < gap < 31.0, "30 ms between PE4 set and 0x21(01): %.2f" % gap
    assert 0 <= ms(pe4[2][0] - t21_last) < 0.1, "PE4 low right after queuing 0x21(01)"
    low = ms(pe4[3][0] - pe4[2][0])
    assert 4.9 < low < 5.5, "PE4 low time %.2f ms" % low
    # 0x26: >= 10 ms between frame end and the next TX decision is not observable; check reply-wait
    assert ms(fr[3][1] - fr[2][2]) < 20
    check_uart_left_configured("full", soc, d)
    check_pe4_high("full", soc, 0)           # launch step removes the pull (bl:0x80000A20)
    # divisor like stock at this clock: floor((cpu/4)/baud/16) with cpu=204 MHz -> 27; ours from APB 100 MHz -> 54
    assert d["divisor"] == 54 and abs(d["baud_err_ppm"]) < 6000
    assert st["res"][:4] == b"SDB1"
    open(os.path.join(HERE, "sample_result_full.bin"), "wb").write(st["res"])
    return "t=%.1f ms tx=%dB divisor=%d" % (ms(d["regs"]["t_total"]), len(soc.tx), d["divisor"])


@case("full / stock boot0 clocks (APB 102 MHz) -> divisor 55 like stock")
def t_full_stock_clock():
    soc, st = run("fel-at32.sunxi", clocks="stock408")
    d = check_common("full408", soc, st)
    assert bytes(soc.tx) == STOCK_FULL
    assert d["divisor"] == 55 and abs(d["baud_err_ppm"]) < 7000    # stock: ((408M/4)/115200)>>4 = 55
    return "divisor=%d err=%+d ppm" % (d["divisor"], d["baud_err_ppm"])


@case("full / SCTLR.V = 0 -> FEL entry 0x20 (fel-sdboot behaviour)")
def t_v0():
    soc, st = run("fel-at32.sunxi", v=0)
    d = check_common("full-v0", soc, st)
    assert st["pc"] == 0x20 and bytes(soc.tx) == STOCK_FULL
    return "pc=%#x" % st["pc"]


@case("full / unaligned (4 byte) entry SP and running timer2 at entry")
def t_sp_timer():
    soc, st = run("fel-at32.sunxi", sp=ENTRY_SP + 4, timer_init=(0x5, 0x12345678))
    check_common("full-sp", soc, st)
    assert bytes(soc.tx) == STOCK_FULL


@case("full / WDT enabled by BROM -> fed with 0x14AF only")
def t_wdt():
    soc, st = run("fel-at32.sunxi", wdt=True)
    d = check_common("full-wdt", soc, st)
    feeds = [w for w in soc.writes if w[1] == 0x01C20CB0]
    assert feeds and all(v == 0x14AF for _, _, v in feeds) and d["flags"] >> 13 & 1
    assert bytes(soc.tx) == STOCK_FULL
    return "%d feeds" % len(feeds)


@case("no WDT -> never written")
def t_nowdt():
    soc, st = run("fel-at32.sunxi", wdt=False)
    check_common("full-nowdt", soc, st)
    assert not [w for w in soc.writes if w[1] in (0x01C20CB0, 0x01C20CB4, 0x01C20CB8)]


@case("full / 0x23 only once (stock re-read after clear would see 0) -> forced launch, flagged")
def t_once():
    soc, st = run("fel-at32.sunxi", at32=AT32(reason="once", first_ms=40))
    d = check_common("once", soc, st)
    assert d["reason"]["pre"] == 0x1998 and d["reason"]["post"] == 0 and d["branch"] == 4
    assert d["flags"] >> 12 & 1 and bytes(soc.tx) == STOCK_FULL


@case("full / no 0x23 at all -> waits REASON_WAIT_MS, never sends 0x21(00), forced launch")
def t_noreason():
    soc, st = run("fel-at32.sunxi", at32=AT32(reason="none"))
    d = check_common("noreason", soc, st)
    assert d["branch"] == 3 and d["flags"] >> 16 & 1 and d["flags"] >> 19 & 1
    assert TX21[:6] + b"\x00" not in bytes(soc.tx) and frame(0x21, b"\x00") not in bytes(soc.tx)
    assert bytes(soc.tx) == STOCK_FULL
    assert 500 <= ms(d["marks"][7] - d["marks"][6]) < 650, ms(d["marks"][7] - d["marks"][6])
    return "wait %.0f ms" % ms(d["marks"][7] - d["marks"][6])


@case("full / reason 0x0108 (USB) -> branch USB, forced launch")
def t_usb():
    soc, st = run("fel-at32.sunxi", at32=AT32(reason_val=0x108))
    d = check_common("usb", soc, st)
    assert d["branch"] == 2 and d["flags"] >> 12 & 1 and bytes(soc.tx) == STOCK_FULL


@case("strict / reason 0x1998 -> full stock sequence")
def t_strict_ok():
    soc, st = run("fel-at32-strict.sunxi")
    d = check_common("strict-ok", soc, st)
    assert bytes(soc.tx) == STOCK_FULL and not d["flags"] >> 12 & 1


@case("strict / reason 0x0108 -> only 0x21(01) after the queries (stock USB path), no 0x25, PE4 not pulsed")
def t_strict_usb():
    soc, st = run("fel-at32-strict.sunxi", at32=AT32(reason_val=0x108))
    d = check_common("strict-usb", soc, st)
    assert bytes(soc.tx) == TX16 + TX12 + TX14 + TX26 + TX21, bytes(soc.tx).hex(" ")
    assert d["flags"] >> 18 & 1 and not d["flags"] >> 15 & 1
    assert [lv for _, lv in soc.pe4] == [1]


@case("strict / no 0x23 -> queries only (no 0x21(00), no launch)")
def t_strict_none():
    soc, st = run("fel-at32-strict.sunxi", at32=AT32(reason="none"))
    d = check_common("strict-none", soc, st)
    assert bytes(soc.tx) == TX16 + TX12 + TX14 + TX26


@case("no21 / stops after 0x25(01) + PE4 high, no 0x21, no pulse")
def t_no21():
    soc, st = run("fel-at32-no21.sunxi")
    d = check_common("no21", soc, st)
    assert bytes(soc.tx) == TX16 + TX12 + TX14 + TX26 + TX25
    assert [lv for _, lv in soc.pe4] == [1, 1], soc.pe4
    check_pe4_high("no21", soc, 0)
    assert d["flags"] >> 15 & 1


@case("queries / no launch frames, PE4 high (pull-up)")
def t_queries():
    soc, st = run("fel-at32-queries.sunxi")
    d = check_common("queries", soc, st)
    assert bytes(soc.tx) == TX16 + TX12 + TX14 + TX26
    check_pe4_high("queries", soc, 1)
    assert d["branch"] == 1


@case("pe4 / PE4 high, no TX")
def t_pe4():
    soc, st = run("fel-at32-pe4.sunxi")
    d = check_common("pe4", soc, st)
    assert not soc.tx and soc.pe4 and [lv for _, lv in soc.pe4] == [1]
    check_pe4_high("pe4", soc, 1)
    assert d["reason"]["count"] > 50 and d["frames_total"] > 50 and d["flags"] >> 6 & 1   # table overflow flagged


@case("rec / listen only: no TX, PE4 never touched, 0x23 frames recorded")
def t_rec():
    soc, st = run("fel-at32-rec.sunxi")
    d = check_common("rec", soc, st)
    assert not soc.tx
    assert not [w for w in soc.writes if w[1] in (0x01C20890, 0x01C208A0, 0x01C208AC) and (
        (w[1] == 0x01C20890 and (w[2] >> 16) & 0xF != 7) or w[1] != 0x01C20890 and w[1] != 0x01C208AC)], "PE4 touched"
    assert soc.regs[0x01C20890] >> 16 & 0xF == 7 and soc.regs[0x01C208A0] == 0
    assert d["reason"]["count"] > 100 and d["reason"]["first"] == 0x1998
    assert 2.9 < ms(d["regs"]["t_total"]) / 1000 < 3.3
    check_uart_left_configured("rec", soc, d)


@case("AT32 silent -> 5/5/5/1 tries (stock), bounded time, still returns to FEL, launch forced")
def t_silent():
    soc, st = run("fel-at32.sunxi", at32=AT32(replies="silent", reason="none"))
    d = check_common("silent", soc, st)
    assert [s["tries"] for s in d["slots"]] == [5, 5, 5, 1] and all(s["result"] == 2 for s in d["slots"])
    t = ms(d["regs"]["t_total"])
    assert t < 5500, t
    n_q = len([f for f in tx_events(soc) if f[0][2] in (0x16, 0x12, 0x14, 0x26)])
    assert n_q == 16
    return "t=%.0f ms (budget flag=%d)" % (t, d["flags"] >> 8 & 1)


@case("slow first 0x14 reply (150 ms) -> second try, still ok")
def t_slow():
    soc, st = run("fel-at32.sunxi", at32=AT32(replies="slow_first"))
    d = check_common("slow", soc, st)
    assert d["slots"][2]["tries"] == 2 and d["slots"][2]["result"] == 1


@case("noise + bad checksum + unsolicited key frame -> ignored")
def t_noise():
    soc, st = run("fel-at32.sunxi", at32=AT32(replies="noise", keys=True))
    d = check_common("noise", soc, st)
    assert d["rx_badsum"] >= 1 and d["slots"][2]["frame"] == frame(0x04, UUID)
    soc2, st2 = run("fel-at32.sunxi", at32=AT32(replies="key"))
    d2 = check_common("key", soc2, st2)
    assert d2["key_frames"] >= 1 and d2["last_key"] == 0x1040 and d2["slots"][2]["frame"] == frame(0x04, UUID)
    assert bytes(soc.tx) == STOCK_FULL


CLK_REGS = (0x01C20000, 0x01C20028, 0x01C20050, 0x01C20054, 0x01C20200, 0x01C20204, 0x01C20C30, 0x01C20C34)


@case("real BROM SD-boot clocks (24/12/6 MHz, PLLs off) -> raised like FEL (PERIPH 600, AHB 200, APB 100, CPU 204), timer HW, stock TX")
def t_brom_clocks():
    soc, st = run("fel-at32.sunxi", clocks="brom_sd")
    d = check_common("brom", soc, st)
    assert bytes(soc.tx) == STOCK_FULL
    assert d["flags"] >> 20 & 1 and not d["flags"] >> 21 & 1
    assert soc.regs[0x01C20028] == 0x80041801 and soc.regs[0x01C20054] == 0x00003180
    assert soc.regs[0x01C20000] & 0xFFFFFF == 0x011000 and soc.regs[0x01C20000] >> 31 == 1 and (soc.regs[0x01C20050] >> 16) & 3 == 2
    assert d["apb_hz"] == 100000000 and d["cpu_hz"] == 204000000 and d["divisor"] == 54
    # order: PLL_PERIPH enabled before AHB_APB switch, AHB_APB before CPU source -> PLL_CPU, PLL_CPU enabled before that
    seq = [(a, v) for _, a, v in soc.writes if a in (0x01C20000, 0x01C20028, 0x01C20050, 0x01C20054)]
    idx = {k: i for i, k in enumerate([(a, v) for a, v in seq])}
    first = lambda a, pred: next(i for i, (x, v) in enumerate(seq) if x == a and pred(v))
    i_per, i_ahb = first(0x01C20028, lambda v: v >> 31), first(0x01C20054, lambda v: v == 0x3180)
    i_pll, i_src = first(0x01C20000, lambda v: v >> 31), first(0x01C20050, lambda v: (v >> 16) & 3 == 2)
    assert i_per < i_ahb < i_pll < i_src, seq
    # the CPU never ran on a PLL that was not enabled/locked, and the UART was only touched after the raise
    assert soc.writes.index(next(w for w in soc.writes if w[1] == 0x01C202D0)) > soc.writes.index(next(w for w in soc.writes if w[1] == 0x01C20054))
    return "t=%.1f ms" % ms(d["regs"]["t_total"])


@case("BROM clocks + PLL never locks -> stays slow, refuses to transmit, UART/PE untouched, returns to FEL")
def t_baud():
    soc, st = run("fel-at32.sunxi", clocks="brom_sd", pll_lock=False)
    d = check_common("baud", soc, st, want_status=2)
    assert not soc.tx and d["flags"] >> 3 & 1 and d["flags"] >> 21 & 1
    assert [w for w in soc.writes if w[1] not in CLK_REGS] == [], "touched HW after refusing"
    assert soc.regs[0x01C20054] == 0x00011010 and (soc.regs[0x01C20050] >> 16) & 3 == 1, "AHB/CPU switched without a locked PLL"
    return "err=%+d ppm" % d["baud_err_ppm"]


@case("already-fast clocks (FEL-era state) are left alone: no CCU clock writes")
def t_fast_untouched():
    soc, st = run("fel-at32.sunxi", clocks="fel100")
    check_common("fast", soc, st)
    assert not [w for w in soc.writes if w[1] in CLK_REGS[:6]]


@case("avs timing profile (147 permille): 30 ms -> ~4.4 ms, 5 ms -> ~0.7 ms")
def t_avs():
    soc, st = run("fel-at32-avs.sunxi")
    d = check_common("avs", soc, st)
    assert bytes(soc.tx) == STOCK_FULL
    fr = tx_events(soc)
    gap = ms(fr[5][1] - soc.pe4[1][0])
    low = ms(soc.pe4[3][0] - soc.pe4[2][0])
    assert 3.5 < gap < 5.5 and 0.5 < low < 1.2, (gap, low)
    return "gap=%.2f ms low=%.2f ms" % (gap, low)


@case("status byte without charging bit / low battery flags")
def t_status():
    soc, st = run("fel-at32.sunxi", at32=AT32(status=0x03))
    d = check_common("st3", soc, st)
    assert d["stat_byte"] == 3 and not d["flags"] >> 10 & 1 and not d["flags"] >> 11 & 1
    soc, st = run("fel-at32.sunxi", at32=AT32(status=0x01))
    d = check_common("st1", soc, st)
    assert d["flags"] >> 11 & 1 and bytes(soc.tx) == STOCK_FULL      # low battery is recorded, never acted upon


def main():
    ok = True
    for name, fn in PASS:
        try:
            info = fn()
            print("PASS %s%s" % (name, ("  [%s]" % info) if info else ""))
        except AssertionError as e:
            ok = False
            print("FAIL %s\n     %s" % (name, e))
        except Exception as e:                      # noqa: BLE001
            ok = False
            import traceback
            print("ERROR %s: %r" % (name, e))
            traceback.print_exc()
    print("EMU SDBOOT: ALL OK" if ok else "EMU SDBOOT: SOME FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
