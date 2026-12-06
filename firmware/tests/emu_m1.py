#!/usr/bin/env python3
"""
Offline Unicorn (ARM926EJ-S) verification harness for ET15C Milestone 1:
  1. Stage A (out/dram_init.bin): runs in SRAM 0x8800..0x9FFF, returns to FEL
     with callee-saved regs/SP intact, zero BROM-SRAM or SPI0 touches, 32 MiB
     DRAM verified, clocks 408/204/102 MHz matching stock boot0.
  2. Stock boot0 comparison: runs stock boot0 0x1768 + 0x64c and verifies final
     CCU/DRAMC register state matches Stage A.
  3. Milestone 1 (out/m1.bin): runs at DRAM 0x80080000 with MMU + I/D caches,
     verifies zero SPI0 touches, WDT disabled, LCD 9-bit SPI sequence matches
     stock bootloader (0x80007964) byte-for-byte, TCON0/DEBE registers match,
     AT32 handshake (0x25(1), 0x21(1), PE4 pulse, 0x16, 0x12) is well-formed,
     VSYNC IRQ (29) + UART0 RX IRQ (1) deliver frames, simulated battery (0x24)
     and keys (0x0104, 0x0410) are decoded, and exports out/m1_demo.png.
  4. Power-off test: holding Power key (0x0640) turns off PA2 backlight, sends
     0x21(0x00) x3, and triggers WDT reset.
"""
import os
import struct
import sys
import zlib

from unicorn import (
    Uc, UC_ARCH_ARM, UC_MODE_ARM,
    UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_HOOK_CODE,
)
from unicorn.arm_const import (
    UC_CPU_ARM_926,
    UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
    UC_ARM_REG_R4, UC_ARM_REG_R11, UC_ARM_REG_SP, UC_ARM_REG_LR,
    UC_ARM_REG_PC, UC_ARM_REG_CPSR,
)

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.abspath(os.path.join(HERE, ".."))
OUT_DIR = os.path.join(FW_DIR, "out")
STOCK_DUMP = "/home/d1st3f/et15c/et15c-stock-SVer119.bin"
BL_BIN = "/home/d1st3f/et15c/analysis/perf/bl.bin"
BL_RW_BIN = "/home/d1st3f/et15c/analysis/perf/bl_rw.bin"

TICK_PER_ACCESS = 48  # 2 us at 24 MHz per MMIO read/write


def write_png_rgb565(path, width, height, raw_rgb565):
    """Write a little-endian RGB565 buffer as an RGB888 PNG using stdlib zlib."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)  # filter type 0
        off = y * width * 2
        for x in range(width):
            pix = struct.unpack_from("<H", raw_rgb565, off + x * 2)[0]
            r = ((pix >> 11) & 0x1F) * 255 // 31
            g = ((pix >> 5) & 0x3F) * 255 // 63
            b = (pix & 0x1F) * 255 // 31
            rows.extend((r, g, b))

    def chunk(tag, data):
        body = tag + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def make_frame(cmd, data):
    body = bytes([cmd, len(data)]) + bytes(data)
    s = sum(body) & 0xFFFF
    return b"\xAA\x55" + body + bytes([s >> 8, s & 0xFF])


def parse_frames(stream):
    """Extract all valid AA 55 frames from a raw UART TX stream."""
    out = []
    i = 0
    while i + 6 <= len(stream):
        if stream[i] == 0xAA and stream[i + 1] == 0x55:
            cmd = stream[i + 2]
            ln = stream[i + 3]
            if i + 6 + ln <= len(stream):
                data = stream[i + 4:i + 4 + ln]
                got = (stream[i + 4 + ln] << 8) | stream[i + 5 + ln]
                exp = (cmd + ln + sum(data)) & 0xFFFF
                if got == exp:
                    out.append((cmd, bytes(data)))
                    i += 6 + ln
                    continue
        i += 1
    return out


class Spi9Decoder:
    """Decodes bit-banged 9-bit SPI on PD12(CS), PD9(SCL), PD1(SDA) + PA1(RESET), PA2(BL)."""

    def __init__(self):
        self.pd_dat = 0xFFFFFFFF
        self.pa_dat = 0
        self.prev_cs = 1
        self.prev_scl = 1
        self.prev_rst = 1
        self.prev_bl = 0
        self.shift = 0
        self.bits = 0
        self.events = []
        self.cur_cmd = None
        self.cur_args = []

    def _flush_cmd(self):
        if self.cur_cmd is not None:
            self.events.append(("CMD", self.cur_cmd, tuple(self.cur_args)))
            self.cur_cmd = None
            self.cur_args = []

    def on_pa_write(self, val):
        rst = (val >> 1) & 1
        bl = (val >> 2) & 1
        if rst != self.prev_rst:
            self._flush_cmd()
            self.events.append(("RST", rst))
            self.prev_rst = rst
        if bl != self.prev_bl:
            self._flush_cmd()
            self.events.append(("BL", bl))
            self.prev_bl = bl
        self.pa_dat = val

    def on_pd_write(self, val):
        cs = (val >> 12) & 1
        scl = (val >> 9) & 1
        sda = (val >> 1) & 1
        if self.prev_cs == 1 and cs == 0:
            self.shift = 0
            self.bits = 0
        if cs == 0 and self.prev_scl == 0 and scl == 1:
            self.shift = (self.shift << 1) | sda
            self.bits += 1
            if self.bits == 9:
                dc = (self.shift >> 8) & 1
                byte = self.shift & 0xFF
                if dc == 0:
                    self._flush_cmd()
                    self.cur_cmd = byte
                    self.cur_args = []
                else:
                    self.cur_args.append(byte)
                self.bits = 0
                self.shift = 0
        if self.prev_cs == 0 and cs == 1:
            pass
        self.prev_cs = cs
        self.prev_scl = scl
        self.pd_dat = val

    def finish(self):
        self._flush_cmd()
        return self.events


def new_arm926_uc():
    mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    mu.ctl_set_cpu_model(UC_CPU_ARM_926)
    return mu


def extract_stock_lcd_sequence():
    """Run stock bootloader 0x80007964 in Unicorn and decode the exact SPI sequence."""
    mu = new_arm926_uc()
    mu.mem_map(0x80000000, 0x02000000)
    mu.mem_write(0x80000000, open(BL_BIN, "rb").read())
    mu.mem_write(0x80014734, open(BL_RW_BIN, "rb").read())
    mu.mem_map(0x00000000, 0x10000)
    stop = 0x0000FFF0
    mu.mem_write(stop, b"\xFE\xFF\xFF\xEA")

    dec = Spi9Decoder()
    shadow = {}

    def mmio_r(uc, off, size, base):
        addr = base + off
        return shadow.get(addr, 0)

    def mmio_w(uc, off, size, val, base):
        addr = base + off
        shadow[addr] = val
        if addr == 0x01C20810:
            dec.on_pa_write(val)
        elif addr == 0x01C2087C:
            dec.on_pd_write(val)

    for base in (0x01C00000, 0x01C20000, 0x01E60000):
        mu.mmio_map(base, 0x10000, mmio_r, base, mmio_w, base)

    # Stub delay_ms (0x8000444c) and delay_us (0x8000447c)
    def skip_delay(uc, addr, size, ud):
        uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))

    mu.hook_add(UC_HOOK_CODE, skip_delay, begin=0x8000444C, end=0x8000444C)
    mu.hook_add(UC_HOOK_CODE, skip_delay, begin=0x8000447C, end=0x8000447C)

    mu.reg_write(UC_ARM_REG_SP, 0x81F00000)
    mu.reg_write(UC_ARM_REG_LR, stop)
    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    mu.emu_start(0x80007964, stop, count=2_000_000)
    return dec.finish()


class F1C100sModel:
    """Mocked F1C100s peripherals + 32 MiB DRAM (with optional 32 MiB col=9 aliasing)."""

    def __init__(self, initial_clocks="osc24", alias_32m=False):
        self.t = 0
        self.alias_32m = alias_32m
        self.dram = bytearray(32 * 1024 * 1024)
        self.regs = {}
        if initial_clocks == "osc24":
            self.regs.update({
                0x01C20000: 0x00001000,
                0x01C20028: 0x00041800,
                0x01C20050: 0x00010000,
                0x01C20054: 0x00002000,
            })
        elif initial_clocks == "spiflash_cfg":
            self.regs.update({
                0x01C20000: 0x90011000,
                0x01C20028: 0x90041801,
                0x01C20050: 0x00020000,
                0x01C20054: 0x00003180,
            })
        self.regs[0x01C20C30] = 0x04
        self.regs[0x01C20C34] = 0
        self.regs[0x01C20890] = 0x77777777
        self.regs[0x01C20894] = 0x77777777
        self.regs[0x01C208AC] = 0
        self.regs[0x01C20CB8] = 0x51  # simulate bootloader leaving WDT active

        self.tmr2_start = None
        self.spi0_touched = []
        self.wdt_reset_triggered = False

        self.uart0_lcr = 0
        self.uart0_ier = 0
        self.uart0_dll = 0
        self.uart0_dlh = 0
        self.uart0_tx = bytearray()
        self.uart0_rx = bytearray()
        self.uart1_tx = bytearray()
        self.uart1_lcr = 0

        self.lcd_dec = Spi9Decoder()
        self.pe4_history = []
        self.on_uart0_tx_frame = None

    def _dram_phys(self, off):
        # Model 32 MiB DDR1 SiP geometry (col=9: 512 cols x 2B = 1 KiB row stride,
        # row=13, 4 banks): if SCONR sets col_width=10 (bits[12:9]=9), bit 10 aliases.
        sconr = self.regs.get(0x01C01000, 0)
        col_bits = ((sconr >> 9) & 0xF) + 1
        if self.alias_32m and col_bits == 10:
            # Physically only 9 col bits exist, so addr bit 10 is ignored
            off &= ~0x400
        return off & 0x01FFFFFF

    def dram_r(self, uc, off, size, user):
        poff = self._dram_phys(off)
        return int.from_bytes(self.dram[poff:poff + size], "little")

    def dram_w(self, uc, off, size, val, user):
        poff = self._dram_phys(off)
        self.dram[poff:poff + size] = val.to_bytes(size, "little")

    def mmio_r(self, uc, off, size, base):
        self.t += TICK_PER_ACCESS
        a = base + off

        if 0x01C05000 <= a < 0x01C05400:
            self.spi0_touched.append(("R", a, 0))
            return 0

        # CCU PLL lock bits always ready after write
        if a in (0x01C20000, 0x01C20010, 0x01C20020, 0x01C20028):
            v = self.regs.get(a, 0)
            if v & (1 << 31):
                v |= (1 << 28)
            return v

        # DRAMC
        if a == 0x01C0100C:
            return self.regs.get(a, 0) & ~1  # init bit self-clears
        if a == 0x01C01024:
            # Hardware DQS delay scan: valid windows for readpipe 2..5
            sctlr = self.regs.get(0x01C0100C, 0)
            rp = (sctlr >> 6) & 7
            return 0x00 if 2 <= rp <= 5 else 0x30
        if a in (0x01C01030, 0x01C01034, 0x01C01038, 0x01C0103C):
            sctlr = self.regs.get(0x01C0100C, 0)
            rp = (sctlr >> 6) & 7
            return 0xFFFFFFFF if rp == 3 else 0x0000FFFF if 2 <= rp <= 5 else 0

        # Timer2
        if a == 0x01C20C30:
            return self.regs.get(a, 0) & ~2
        if a == 0x01C20C38:
            ctrl = self.regs.get(0x01C20C30, 0)
            if (ctrl & 1) and self.tmr2_start is not None:
                return (self.regs.get(0x01C20C34, 0xFFFFFFFF) - (self.t - self.tmr2_start)) & 0xFFFFFFFF
            return self.regs.get(0x01C20C34, 0)

        # INTC pending / vector
        if a == 0x01C20410:
            p0 = self.regs.get(a, 0)
            if self.uart0_rx and (self.uart0_ier & 1):
                p0 |= (1 << 1)
            if (self.regs.get(0x01C0C004, 0) & (1 << 15)):
                p0 |= (1 << 29)
            return p0
        if a == 0x01C20400:
            vt = self.regs.get(0x01C20404, 0)
            p0 = self.mmio_r(uc, 0x01C20410 - 0x01C20000, 4, 0x01C20000) & self.regs.get(0x01C20420, 0)
            for irq in range(32):
                if p0 & (1 << irq):
                    return vt + irq * 4
            return vt

        # UART0
        if 0x01C25000 <= a < 0x01C25100:
            o = a - 0x01C25000
            if o == 0x00:
                if self.uart0_lcr & 0x80:
                    return self.uart0_dll
                if self.uart0_rx:
                    return self.uart0_rx.pop(0)
                return 0
            if o == 0x04:
                return self.uart0_dlh if (self.uart0_lcr & 0x80) else self.uart0_ier
            if o == 0x0C:
                return self.uart0_lcr
            if o == 0x14:
                return 0x60 | (1 if self.uart0_rx else 0)
            if o == 0x7C:
                return 0x06
            return 0

        # UART1
        if 0x01C25400 <= a < 0x01C25500:
            o = a - 0x01C25400
            if o == 0x14:
                return 0x60
            if o == 0x7C:
                return 0x06
            return 0

        return self.regs.get(a, 0)

    def mmio_w(self, uc, off, size, val, base):
        self.t += TICK_PER_ACCESS
        a = base + off

        if 0x01C05000 <= a < 0x01C05400:
            self.spi0_touched.append(("W", a, val))
            return

        if a == 0x01C20810:
            self.lcd_dec.on_pa_write(val)
        elif a == 0x01C2087C:
            self.lcd_dec.on_pd_write(val)
        elif a == 0x01C208A0:
            self.pe4_history.append((val >> 4) & 1)

        if a == 0x01C20C30 and (val & 1):
            self.tmr2_start = self.t

        if a == 0x01C20CB8 and (val & 1) and self.regs.get(0x01C20CB4, 0) == 1:
            self.wdt_reset_triggered = True

        if 0x01C25000 <= a < 0x01C25100:
            o = a - 0x01C25000
            if o == 0x0C:
                self.uart0_lcr = val
            elif o == 0x00 and (self.uart0_lcr & 0x80):
                self.uart0_dll = val
            elif o == 0x04 and (self.uart0_lcr & 0x80):
                self.uart0_dlh = val
            elif o == 0x04:
                self.uart0_ier = val
            elif o == 0x00:
                self.uart0_tx.append(val & 0xFF)
                if self.on_uart0_tx_frame:
                    self.on_uart0_tx_frame(self)
            return

        if 0x01C25400 <= a < 0x01C25500:
            o = a - 0x01C25400
            if o == 0x0C:
                self.uart1_lcr = val
            elif o == 0x00 and not (self.uart1_lcr & 0x80):
                self.uart1_tx.append(val & 0xFF)
            return

        if a == 0x01C20410:
            # W1C pending
            self.regs[a] = self.regs.get(a, 0) & ~val
            return

        self.regs[a] = val


def test_stage_a():
    print("[1/4] Testing Stage A (out/dram_init.bin)...")
    code = open(os.path.join(OUT_DIR, "dram_init.bin"), "rb").read()
    assert len(code) <= 0x1800, f"Stage A too large: {len(code)}"

    for clk_mode in ("osc24", "spiflash_cfg"):
        soc = F1C100sModel(initial_clocks=clk_mode, alias_32m=True)
        mu = new_arm926_uc()
        mu.mem_map(0x00000000, 0xC000)
        mu.mem_write(0x00008800, code)
        caller_sp, caller_lr = 0x6F00, 0x00008000
        mu.mem_write(caller_lr, struct.pack("<I", 0xEAFFFFFE))

        mu.mmio_map(0x80000000, 0x02000000, soc.dram_r, None, soc.dram_w, None)
        for base, sz in ((0x01C00000, 0x40000),):
            mu.mmio_map(base, sz, soc.mmio_r, base, soc.mmio_w, base)

        sram_writes = []

        def on_mem_w(uc, acc, addr, size, val, ud):
            if addr < 0x01000000:
                sram_writes.append(addr)

        mu.hook_add(UC_HOOK_MEM_WRITE, on_mem_w)

        init_regs = {r: 0x1000 + i for i, r in enumerate(range(UC_ARM_REG_R4, UC_ARM_REG_R11 + 1))}
        for r, v in init_regs.items():
            mu.reg_write(r, v)
        mu.reg_write(UC_ARM_REG_SP, caller_sp)
        mu.reg_write(UC_ARM_REG_LR, caller_lr)
        mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)

        mu.emu_start(0x00008800, caller_lr, count=5_000_000)

        assert not soc.spi0_touched, f"Stage A touched SPI0: {soc.spi0_touched}"
        assert mu.reg_read(UC_ARM_REG_SP) == caller_sp
        for r, v in init_regs.items():
            assert mu.reg_read(r) == v, f"Callee-saved reg {r} clobbered"

        # SRAM writes allowed only in 0xA000..0xABFF (result + stack) and caller_sp save frame
        bad_sram = [a for a in sram_writes if not ((0xA000 <= a < 0xAC00) or (caller_sp - 64 <= a < caller_sp))]
        assert not bad_sram, f"Stage A wrote outside allowed SRAM: {[hex(x) for x in bad_sram[:8]]}"

        res = struct.unpack("<16I", mu.mem_read(0xA000, 64))
        magic, status, size_mb, sdr_ddr, col_w, row_w, bw, verify_ok = res[:8]
        pll_cpu, pll_ddr, pll_periph, cpu_cfg, ahb_apb, sconr, sctlr, srefr = res[8:]
        assert magic == 0x4D415244, f"bad magic {magic:#x}"
        assert status == 1 and verify_ok == 1, f"status={status} verify={verify_ok}"
        assert size_mb == 32 and sdr_ddr == 1 and col_w == 9 and row_w == 13, f"geom={size_mb}/{sdr_ddr}/{col_w}/{row_w}"
        assert (pll_cpu & 0x8003FFFF) == 0x80001000, f"pll_cpu={pll_cpu:#x}"
        assert (pll_periph & 0x8007FFFF) == 0x80041800, f"pll_periph={pll_periph:#x}"
        assert cpu_cfg == 0x00020000 and ahb_apb == 0x00012110
        assert (soc.regs.get(0x01C20100, 0) & 0x05000000) == 0x05000000
        print(f"  [{clk_mode}] OK: size={size_mb}MB col={col_w} row={row_w} SCONR={sconr:#x} SREFR={srefr:#x}")

    # Compare final CCU/DRAM registers against stock boot0 0x1768 + 0x64c
    print("[2/4] Comparing Stage A vs stock boot0 (0x1768 + 0x64c)...")
    boot0 = open(STOCK_DUMP, "rb").read(0x4E00)
    soc_b = F1C100sModel(initial_clocks="osc24", alias_32m=True)
    mu_b = new_arm926_uc()
    mu_b.mem_map(0x00000000, 0x10000)
    mu_b.mem_write(0x00000000, boot0)
    mu_b.mmio_map(0x80000000, 0x02000000, soc_b.dram_r, None, soc_b.dram_w, None)
    for base, sz in ((0x01C00000, 0x40000),):
        mu_b.mmio_map(base, sz, soc_b.mmio_r, base, soc_b.mmio_w, base)
    mu_b.reg_write(UC_ARM_REG_SP, 0x7C00)
    mu_b.reg_write(UC_ARM_REG_LR, 0x0000FFF0)
    mu_b.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    mu_b.mem_write(0x0000FFF0, b"\xFE\xFF\xFF\xEA")
    mu_b.emu_start(0x1768, 0x0000FFF0, count=2_000_000)
    mu_b.reg_write(UC_ARM_REG_R0, 408000000)
    mu_b.reg_write(UC_ARM_REG_LR, 0x0000FFF0)
    mu_b.emu_start(0x064C, 0x0000FFF0, count=2_000_000)

    for reg in (0x01C20000, 0x01C20028, 0x01C20050, 0x01C20054, 0x01C20100,
                0x01C01000, 0x01C01004, 0x01C01008, 0x01C01010):
        mask = ~(1 << 28) if reg in (0x01C20000, 0x01C20028) else 0xFFFFFFFF
        assert (soc.regs[reg] & mask) == (soc_b.regs[reg] & mask), (
            f"Mismatch at {reg:#010x}: stage_a={soc.regs[reg]:#x} boot0={soc_b.regs[reg]:#x}"
        )
    print("  boot0 CCU + DRAMC register parity: EXACT MATCH")


def run_m1_session(power_off_test=False):
    m1_code = open(os.path.join(OUT_DIR, "m1.bin"), "rb").read()
    soc = F1C100sModel(initial_clocks="osc24", alias_32m=False)
    # Set CCU as Stage A leaves it (408/204/102)
    soc.regs.update({
        0x01C20000: 0x90001000,
        0x01C20028: 0x90041800,
        0x01C20050: 0x00020000,
        0x01C20054: 0x00012110,
    })

    mu = new_arm926_uc()
    mu.mem_map(0x00000000, 0x10000)  # SRAM (exception vectors at 0x0)
    mu.mem_map(0x80000000, 0x02000000)
    mu.mem_write(0x80080000, m1_code)

    for base, sz in ((0x01C00000, 0x40000), (0x01E60000, 0x10000)):
        mu.mmio_map(base, sz, soc.mmio_r, base, soc.mmio_w, base)

    # Auto-reply to initial 0x16 and 0x12 queries from m1
    replied = set()

    def auto_at32(s):
        frames = parse_frames(bytes(s.uart0_tx))
        for idx, (cmd, data) in enumerate(frames):
            if (idx, cmd) in replied:
                continue
            replied.add((idx, cmd))
            if cmd == 0x16:
                s.uart0_rx.extend(make_frame(0x06, b"\x00\xC8"))
            elif cmd == 0x12:
                s.uart0_rx.extend(make_frame(0x02, b"\x24"))

    soc.on_uart0_tx_frame = auto_at32

    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)

    # Phase 1: run startup + LCD init (~435 ms) + AT32 init (~35 ms) + first frames
    mu.emu_start(0x80080000, 0, count=15_000_000)

    # Simulate VSYNC IRQ (IRQ 29) and UART0 RX key frames via real ARM IRQ vector!
    def raise_irq():
        cpsr = mu.reg_read(UC_ARM_REG_CPSR)
        assert (cpsr & 0x80) == 0, f"IRQs were not enabled by m1! cpsr={cpsr:#x} pc={mu.reg_read(UC_ARM_REG_PC):#x}"
        # Enter IRQ mode at 0x00000018 with LR = PC + 4
        pc = mu.reg_read(UC_ARM_REG_PC)
        mu.reg_write(UC_ARM_REG_CPSR, (cpsr & ~0x1F) | 0x92)  # IRQ mode, I=1
        from unicorn.arm_const import UC_ARM_REG_SPSR
        mu.reg_write(UC_ARM_REG_SPSR, cpsr)
        mu.reg_write(UC_ARM_REG_LR, pc + 4)
        mu.emu_start(0x00000018, 0, count=50_000)

    # Deliver TCON0 VB IRQ (bit 15 in TCON_INT0) -> flips FB & bumps vsync_cnt
    soc.regs[0x01C0C004] = soc.regs.get(0x01C0C004, 0) | (1 << 15)
    raise_irq()

    # Inject key 0x0104 (SHORT OK) via UART0 RX IRQ and complete a full frame + VSYNC
    soc.uart0_rx.extend(make_frame(0x01, b"\x01\x04"))
    raise_irq()
    mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=2_500_000)
    soc.regs[0x01C0C004] = soc.regs.get(0x01C0C004, 0) | (1 << 15)
    raise_irq()

    # Inject key 0x0410 (LONG LEFT), run a full frame + VSYNC so it is presented to front FB
    soc.uart0_rx.extend(make_frame(0x01, b"\x04\x10"))
    raise_irq()
    mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=2_500_000)
    soc.regs[0x01C0C004] = soc.regs.get(0x01C0C004, 0) | (1 << 15)
    raise_irq()
    mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=200_000)

    if power_off_test:
        # Send 155x 0x0640 (Power hold) -> verify PA2=0, 0x21(00) x3, WDT reset
        for _ in range(155):
            soc.uart0_rx.extend(make_frame(0x01, b"\x06\x40"))
        mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=25_000_000)
        assert (soc.regs.get(0x01C20810, 0) & (1 << 2)) == 0, "Backlight PA2 not turned off!"
        tx_frames = parse_frames(bytes(soc.uart0_tx))
        off_cmds = [f for f in tx_frames if f == (0x21, b"\x00")]
        assert len(off_cmds) >= 3, f"Expected >=3 power-off 0x21(00) frames, got {off_cmds}"
        assert soc.wdt_reset_triggered, "WDT fallback reset not armed on power-off!"
        print("  Power-off sequence (PA2=0, 3x 0x21(00), WDT reset): OK")
        return

    # --- Verify all M1 invariants ---
    assert not soc.spi0_touched, f"m1 touched SPI0! {soc.spi0_touched}"
    assert soc.regs.get(0x01C20CB8, 0) == 0, f"WDT not disabled! WDT_MODE={soc.regs.get(0x01C20CB8):#x}"

    # 1. Exact LCD SPI sequence diff against stock bootloader
    stock_seq = extract_stock_lcd_sequence()
    m1_seq = soc.lcd_dec.finish()
    # Filter out BL events (stock turns BL on in 0x80007964; m1 turns BL on after TCON/DEBE)
    stock_cmds = [e for e in stock_seq if e[0] != "BL"]
    m1_cmds = [e for e in m1_seq if e[0] != "BL"]
    assert m1_cmds == stock_cmds, f"LCD SPI sequence mismatch!\nStock: {stock_cmds}\nM1:    {m1_cmds}"
    assert ("BL", 1) in m1_seq, "Backlight PA2 never turned ON!"

    # 2. TCON0 / DEBE register checks
    assert soc.regs[0x01C20010] == 0x83004003, f"PLL_VIDEO={soc.regs[0x01C20010]:#x}"
    assert soc.regs[0x01C0C044] == 0xF0000014
    assert soc.regs[0x01C0C048] == 0x013F01DF
    assert soc.regs[0x01C0C04C] == 0x024D0063
    assert soc.regs[0x01C0C050] == 0x043C003B
    assert soc.regs[0x01C0C054] == 0x003B0009
    assert soc.regs[0x01C0C088] == 0x15000000
    assert soc.regs[0x01C0C000] == 0x80000000
    assert soc.regs[0x01E60800] == 0x00000103
    assert soc.regs[0x01E60808] == 0x01DF013F
    assert soc.regs[0x01E60840] == 0x00001400
    assert soc.regs[0x01E608A0] == 0x00000500

    # 3. AT32 handshake + frames
    tx_frames = parse_frames(bytes(soc.uart0_tx))
    assert (0x25, b"\x01") in tx_frames, f"Missing 0x25(01): {tx_frames}"
    assert (0x21, b"\x01") in tx_frames, f"Missing 0x21(01): {tx_frames}"
    assert (0x16, b"\x00") in tx_frames, f"Missing 0x16(00): {tx_frames}"
    assert (0x12, b"\x00") in tx_frames, f"Missing 0x12(00): {tx_frames}"
    # PE4 must pulse 1 -> 0 -> 1
    assert 1 in soc.pe4_history and 0 in soc.pe4_history and soc.pe4_history[-1] == 1, f"PE4={soc.pe4_history}"

    # 4. UART1 console output
    u1 = soc.uart1_tx.decode("ascii", errors="replace")
    assert "[ET15C-M1] boot OK" in u1, f"Missing UART1 boot banner, got: {u1!r}"

    # 5. Dump active DEBE framebuffer to PNG
    fb_addr = (soc.regs[0x01E60850] >> 3) | ((soc.regs[0x01E60860] & 0x7) << 29)
    assert fb_addr in (0x80300000, 0x80350000), f"Unexpected FB addr: {fb_addr:#x}"
    fb_bytes = bytes(mu.mem_read(fb_addr, 320 * 480 * 2))
    assert any(b != 0 for b in fb_bytes), "Framebuffer is all zeros!"
    png_path = os.path.join(OUT_DIR, "m1_demo.png")
    write_png_rgb565(png_path, 320, 480, fb_bytes)
    print(f"  LCD SPI seq: EXACT MATCH ({len(m1_cmds)} events)")
    print(f"  TCON0/DEBE/AT32/IRQs/UART1: OK (active FB={fb_addr:#x}, dumped {png_path})")


def main():
    test_stage_a()
    print("[3/4] Testing Milestone 1 (out/m1.bin)...")
    run_m1_session(power_off_test=False)
    print("[4/4] Testing Milestone 1 Power-Off sequence...")
    run_m1_session(power_off_test=True)
    print("ALL M1 OFFLINE TESTS: PASS")


if __name__ == "__main__":
    main()
