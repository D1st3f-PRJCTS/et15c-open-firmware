#!/usr/bin/env python3
"""
Offline Unicorn (ARM926EJ-S) verification harness for ET15C Milestone 2:
  1. Stage A (out/dram_init.bin): SRAM 0x8800..0x9FFF, returns cleanly to FEL,
     zero SPI0 touches, 32 MiB DDR, 408/204/102 MHz clocks.
  2. Stock boot0 comparison: CCU/DRAMC parity with stock boot0 (0x1768 + 0x64c).
  3. Milestone 2 (out/m2.bin): DRAM 0x80080000, MMU + caches, WDT off,
     LCD SPI matches stock bootloader, TCON0 + 2-layer DEBE (0x303),
     AT32 handshake + keys, TWI0 (0x70) 19-step sensor init, PE5 EINT IRQ 39,
     SPI1 PIO TX + NDMA ch1 RX (0x31600 B synthetic frame), center/min/max
     temperature decode, DEFE BT.601 YUV422->ARGB8888 hardware scaler,
     2-layer DEBE PNG export -> out/m2_demo.png, and key actions
     (RIGHT palette, UP range, DOWN hold LED toggle).
  4. Power-off test: holding Power key (0x0640) turns off PA2 backlight,
     sends 0x21(0x00) x3, and triggers WDT reset.
"""
import math
import os
import struct
import zlib

from unicorn import (
    Uc, UC_ARCH_ARM, UC_MODE_ARM,
    UC_HOOK_MEM_WRITE, UC_HOOK_CODE,
)
from unicorn.arm_const import (
    UC_CPU_ARM_926,
    UC_ARM_REG_R0, UC_ARM_REG_R4, UC_ARM_REG_R11,
    UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC,
    UC_ARM_REG_CPSR, UC_ARM_REG_SPSR,
)

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.abspath(os.path.join(HERE, ".."))
OUT_DIR = os.environ.get("ET15C_OUT") or os.path.join(FW_DIR, "out")      # ET15C_OUT: a snapshot of out/ so a rebuild does not disturb a running test
STOCK_DUMP = "/home/d1st3f/et15c/et15c-stock-SVer119.bin"
BL_BIN = "/home/d1st3f/et15c/analysis/perf/bl.bin"
BL_RW_BIN = "/home/d1st3f/et15c/analysis/perf/bl_rw.bin"

TICK_PER_ACCESS = 48  # 2 us at 24 MHz per MMIO read/write
SENSOR_FRAME_SZ = 0x31600


def write_png_rgb888(path, width, height, rgb_bytes):
    """Write packed RGB888 buffer to PNG using stdlib zlib."""
    rows = bytearray()
    stride = width * 3
    for y in range(height):
        rows.append(0)
        rows.extend(rgb_bytes[y * stride:(y + 1) * stride])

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
        return shadow.get(base + off, 0)

    def mmio_w(uc, off, size, val, base):
        addr = base + off
        shadow[addr] = val
        if addr == 0x01C20810:
            dec.on_pa_write(val)
        elif addr == 0x01C2087C:
            dec.on_pd_write(val)

    for base in (0x01C00000, 0x01C20000, 0x01E60000):
        mu.mmio_map(base, 0x10000, mmio_r, base, mmio_w, base)

    def skip_delay(uc, addr, size, ud):
        uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))

    mu.hook_add(UC_HOOK_CODE, skip_delay, begin=0x8000444C, end=0x8000444C)
    mu.hook_add(UC_HOOK_CODE, skip_delay, begin=0x8000447C, end=0x8000447C)

    mu.reg_write(UC_ARM_REG_SP, 0x81F00000)
    mu.reg_write(UC_ARM_REG_LR, stop)
    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    mu.emu_start(0x80007964, stop, count=2_000_000)
    return dec.finish()


class XcoreSensorMock:
    """Mocks the 0x70 I2C command tunnel (AA/BB/CC) + SPI1 0x31600-byte thermal frames."""

    def __init__(self):
        self.regs = {
            (0x74, 0x20): b"IRAY-MINI256-M2",
            (0x74, 0x03): b"FW2.1",
            (0x74, 0x04): b"HW1.0",
            (0x74, 0x05): b"SN001",
            (0x74, 0x06): b"CAL01",
            (0x7D, 0x01): b"\x01",
            (0x7D, 0x16): b"\x08",
            (0x70, 0x11): b"\x00",
            (0x7D, 0x18): b"\x01",
        }
        self.cmd_log = []
        self.resp_frame = b""
        self.palette = 9
        self.range_code = 4
        self.emissivity = 95
        self.frame_seq = 0

    def _build_resp(self, cls, sub, rw, payload):
        body = bytes([0x36, cls, sub, rw]) + payload
        L = len(body)
        chk = sum(body) & 0xFF
        return bytes([0xF0, L]) + body + bytes([chk, 0xFF])

    def handle_i2c_write(self, buf):
        if not buf:
            return b""
        tag = buf[0]
        if tag == 0xAA:
            # AA F0 L 36 CLS SUB RW DATA... CHK FF
            assert len(buf) >= 9 and buf[1] == 0xF0 and buf[-1] == 0xFF, f"Malformed AA frame: {buf.hex()}"
            L = buf[2]
            assert L + 5 == len(buf), f"Bad AA length {L} vs {len(buf)}"
            body = buf[3:3 + L]
            chk = buf[3 + L]
            assert (sum(body) & 0xFF) == chk, f"Bad AA checksum"
            assert body[0] == 0x36
            cls, sub, rw = body[1], body[2], body[3]
            data = bytes(body[4:])
            self.cmd_log.append((cls, sub, rw, data))
            if rw == 1:
                payload = self.regs.get((cls, sub), b"\x00")
            else:
                self.regs[(cls, sub)] = data
                if (cls, sub) == (0x78, 0x20) and data:
                    self.palette = data[0]
                elif (cls, sub) == (0x7D, 0x05) and data:
                    self.range_code = data[0]
                elif (cls, sub) == (0x7D, 0x08) and data:
                    self.emissivity = data[0]
                payload = b"\x00"
            self.resp_frame = self._build_resp(cls, sub, rw, payload)
            return b""
        if tag == 0xBB:
            return struct.pack(">H", len(self.resp_frame))
        if tag == 0xCC:
            return self.resp_frame
        return b""

    def build_thermal_frame(self):
        """Generate a deterministic 0x31600-byte thermal frame matching sec_sensor.md."""
        self.frame_seq += 1
        buf = bytearray(SENSOR_FRAME_SZ)

        # Header telemetry at +0x0470..+0x048B
        t_min = 18.4
        t_max = 62.5 + (0.5 if self.palette != 9 else 0.0)
        stamp = getattr(self, "stamp", False)            # H2 test: every frame carries its number in the header AND in the plane
        if stamp:
            t_max = 62.5 + (self.frame_seq % 10) * 0.1
        struct.pack_into("<ffIIII", buf, 0x0470, t_min, t_max, 0, 760, 280, 200)
        # Wait: exact offsets from sensor.c:
        # 0x0470 = f32 t_min, 0x0474 = f32 t_max
        # 0x047C = xb (max X 0..1000), 0x0480 = yb (max Y 0..1000)
        # 0x0484 = xa (min X 0..1000), 0x0488 = ya (min Y 0..1000)
        struct.pack_into("<ff", buf, 0x0470, t_min, t_max)
        struct.pack_into("<IIII", buf, 0x047C, 760, 280, 210, 760)

        # Center 2x2 temperature samples (+0x1600 + 0xBF40/BF42/C0C0/C0C2)
        # T = (raw - 3200) / 64 -> 4800 gives exactly 25.0C
        for off in (0xBF40, 0xBF42, 0xC0C0, 0xC0C2):
            struct.pack_into("<H", buf, 0x1600 + off, 4800)

        # YUV422 interleaved image at +0x19600: 192x256x2 = 98304 bytes (YUYV macro-pixels)
        # Draw thermal ironbow/fire gradient background + bright hot spot around (76%, 28%)
        # and cold spot around (21%, 76%) so DEFE output looks unmistakably like a thermal image.
        hx, hy = 0.76 * 192.0, 0.28 * 256.0
        cx, cy = 0.21 * 192.0, 0.76 * 256.0
        img_off = 0x19600
        for y in range(256):
            row = img_off + y * 384
            for x2 in range(0, 192, 2):
                # Normalized heat value in [0..1]
                dxh, dyh = (x2 - hx), (y - hy)
                dxc, dyc = (x2 - cx), (y - cy)
                hot = math.exp(-(dxh * dxh + dyh * dyh) / 1400.0)
                cold = math.exp(-(dxc * dxc + dyc * dyc) / 1600.0)
                base = 0.22 + 0.20 * (x2 / 192.0) * (1.0 - y / 256.0)
                val = max(0.0, min(1.0, base + 0.75 * hot - 0.18 * cold))
                if self.palette == 9:
                    # Ironbow-like RGB -> BT.601 Y, U, V
                    r = int(255 * max(0.0, min(1.0, 1.8 * val - 0.1)))
                    g = int(255 * max(0.0, min(1.0, 2.2 * (val - 0.45))))
                    b = int(255 * max(0.0, min(1.0, (0.5 - abs(val - 0.25)) * 2.2)))
                else:
                    # Rainbow-ish shift when palette changes
                    r = int(255 * val)
                    g = int(255 * (1.0 - abs(val - 0.5) * 2.0))
                    b = int(255 * (1.0 - val))
                Y = max(16, min(235, int(16 + (65.738 * r + 129.057 * g + 25.064 * b) / 256.0)))
                U = max(16, min(240, int(128 + (-37.945 * r - 74.494 * g + 112.439 * b) / 256.0)))
                V = max(16, min(240, int(128 + (112.439 * r - 94.154 * g - 18.285 * b) / 256.0)))
                # VYUY bytes for pixel pair (x2, x2+1): the order the DEFE is configured for (input format 0x112 = packed YUV422,
                # pixel sequence 2 = V0 Y0 U0 Y1, Linux sun4i_frontend / A10 manual), which shows correct colours on the device
                buf[row + x2 * 2 + 0] = V
                buf[row + x2 * 2 + 1] = Y
                buf[row + x2 * 2 + 2] = U
                buf[row + x2 * 2 + 3] = Y
                pv = 3200 + int(val * 6400)                    # raw temperature plane follows the picture (palette learning test)
                struct.pack_into("<HH", buf, 0x1600 + (y * 192 + x2) * 2, pv, pv)
        for off in (0xBF40, 0xBF42, 0xC0C0, 0xC0C2):
            struct.pack_into("<H", buf, 0x1600 + off, 4800)
        if stamp:                                        # after the plane-follows-picture loop: pixel 0 carries the frame number
            struct.pack_into("<H", buf, 0x1600, 3200 + self.frame_seq)
        return bytes(buf)


DEFE_SEQ = {0: (0, 1, 2, 3), 1: (1, 0, 3, 2), 2: (2, 1, 0, 3), 3: (3, 0, 1, 2)}      # pixel sequence -> offsets of U, Y0, V, Y1


def run_defe_scale(uc, src_yuv_addr, dst_argb_addr, in_w, in_h, out_w, out_h, seq=2):
    """BT.601 YUV422->ARGB8888 scaler model reading/writing Unicorn RAM; `seq` = the pixel sequence of the input format register
    (bits 1:0 of DEFE 0x4C: 0 UYVY, 1 YUYV, 2 VYUY, 3 YVYU)"""
    ou, oy0, ov, oy1 = DEFE_SEQ[seq & 3]
    yuv = bytes(uc.mem_read(src_yuv_addr, in_w * in_h * 2))
    out = bytearray(out_w * out_h * 4)
    for oy in range(out_h):
        iy = min(in_h - 1, (oy * in_h) // out_h)
        row_off = iy * in_w * 2
        dst_row = oy * out_w * 4
        for ox in range(out_w):
            ix = min(in_w - 1, (ox * in_w) // out_w)
            pair = (ix & ~1) * 2
            y_val = yuv[row_off + pair + (oy1 if ix & 1 else oy0)]
            v_val = yuv[row_off + pair + ov]
            u_val = yuv[row_off + pair + ou]
            c = y_val - 16
            d = u_val - 128
            e = v_val - 128
            r = (298 * c + 409 * e + 128) >> 8
            g = (298 * c - 100 * d - 208 * e + 128) >> 8
            b = (298 * c + 516 * d + 128) >> 8
            r = 0 if r < 0 else (255 if r > 255 else r)
            g = 0 if g < 0 else (255 if g > 255 else g)
            b = 0 if b < 0 else (255 if b > 255 else b)
            struct.pack_into("<I", out, dst_row + ox * 4, 0xFF000000 | (r << 16) | (g << 8) | b)
    uc.mem_write(dst_argb_addr, bytes(out))


class F1C100sModel:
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
        self.regs[0x01C20CB8] = 0x51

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

        # TWI0 + Xcore sensor
        self.sensor = XcoreSensorMock()
        self.twi_stat = 0xF8
        self.twi_cntr = 0
        self.twi_data = 0
        self.twi_data_written = False
        self.twi_tx = bytearray()
        self.twi_rx = bytearray()
        self.twi_addr_mode = None

        # SPI1 + NDMA ch1
        self.spi1_tx_fifo = bytearray()
        self.spi1_rx_fifo = bytearray()
        self.spi1_tx_cmds = []
        self.spi1_dma_frames = 0
        self.defe_runs = 0

    def _dram_phys(self, off):
        sconr = self.regs.get(0x01C01000, 0)
        col_bits = ((sconr >> 9) & 0xF) + 1
        if self.alias_32m and col_bits == 10:
            off &= ~0x400
        return off & 0x01FFFFFF

    def dram_r(self, uc, off, size, user):
        poff = self._dram_phys(off)
        return int.from_bytes(self.dram[poff:poff + size], "little")

    def dram_w(self, uc, off, size, val, user):
        poff = self._dram_phys(off)
        self.dram[poff:poff + size] = val.to_bytes(size, "little")

    def _intc_pend0(self):
        p0 = self.regs.get(0x01C20410, 0)
        if self.uart0_rx and (self.uart0_ier & 1):
            p0 |= (1 << 1)
        if self.regs.get(0x01C0C004, 0) & (1 << 15):
            p0 |= (1 << 29)
        return p0

    def _intc_pend1(self):
        p1 = self.regs.get(0x01C20414, 0)
        pe_sta = self.regs.get(0x01C20A34, 0)
        pe_ctl = self.regs.get(0x01C20A30, 0)
        if pe_sta & pe_ctl:
            p1 |= (1 << (39 - 32))
        return p1

    def mmio_r(self, uc, off, size, base):
        self.t += TICK_PER_ACCESS
        a = base + off

        if 0x01C05000 <= a < 0x01C05400:
            self.spi0_touched.append(("R", a, 0))
            return 0

        if a in (0x01C20000, 0x01C20010, 0x01C20020, 0x01C20028):
            v = self.regs.get(a, 0)
            if v & (1 << 31):
                v |= (1 << 28)
            return v

        if a == 0x01C0100C:
            return self.regs.get(a, 0) & ~1
        if a == 0x01C01024:
            rp = (self.regs.get(0x01C0100C, 0) >> 6) & 7
            return 0x00 if 2 <= rp <= 5 else 0x30
        if a in (0x01C01030, 0x01C01034, 0x01C01038, 0x01C0103C):
            rp = (self.regs.get(0x01C0100C, 0) >> 6) & 7
            return 0xFFFFFFFF if rp == 3 else 0x0000FFFF if 2 <= rp <= 5 else 0

        if a == 0x01C20C30:
            return self.regs.get(a, 0) & ~2
        if a == 0x01C20C38:
            ctrl = self.regs.get(0x01C20C30, 0)
            if (ctrl & 1) and self.tmr2_start is not None:
                return (self.regs.get(0x01C20C34, 0xFFFFFFFF) - (self.t - self.tmr2_start)) & 0xFFFFFFFF
            return self.regs.get(0x01C20C34, 0)

        if a == 0x01C20410:
            return self._intc_pend0()
        if a == 0x01C20414:
            return self._intc_pend1()
        if a == 0x01C20400:
            vt = self.regs.get(0x01C20404, 0)
            p0 = self._intc_pend0() & self.regs.get(0x01C20420, 0)
            for irq in range(32):
                if p0 & (1 << irq):
                    return vt + irq * 4
            p1 = self._intc_pend1() & self.regs.get(0x01C20424, 0)
            for irq in range(32):
                if p1 & (1 << irq):
                    return vt + (32 + irq) * 4
            return vt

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

        if 0x01C25400 <= a < 0x01C25500:
            o = a - 0x01C25400
            if o == 0x14:
                return 0x60
            if o == 0x7C:
                return 0x06
            return 0

        # TWI0
        if a == 0x01C27008:
            return self.twi_data
        if a == 0x01C2700C:
            return self.twi_cntr
        if a == 0x01C27010:
            return self.twi_stat
        if a == 0x01C27018:
            return 0

        # SPI1
        if a == 0x01C0601C:  # SPI1_FSR
            return (len(self.spi1_rx_fifo) & 0xFF) | ((len(self.spi1_tx_fifo) & 0xFF) << 16)
        if a == 0x01C06300:  # SPI1_RXD
            return self.spi1_rx_fifo.pop(0) if self.spi1_rx_fifo else 0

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

        if a == 0x01C20410 or a == 0x01C20414:
            self.regs[a] = self.regs.get(a, 0) & ~val
            return

        if a == 0x01C20A34:  # PIO_PE_EINT_STA W1C
            self.regs[a] = self.regs.get(a, 0) & ~val
            return

        # TWI0
        if a == 0x01C27018:  # TWI_SRST
            self.twi_stat = 0xF8
            self.twi_cntr &= ~0x38
            self.twi_data_written = False
            self.regs[a] = 0
            return
        if a == 0x01C27008:  # TWI_DATA
            self.twi_data = val & 0xFF
            self.twi_data_written = True
            return
        if a == 0x01C2700C:  # TWI_CNTR
            # Update ACK/EN bits, handle STA/STP/INT clearing (single or 2-step)
            if val & (1 << 5):  # STA
                self.twi_stat = 0x08
                self.twi_cntr = (val & ~0x20) | (1 << 3)
                self.twi_data_written = False
                self.twi_tx.clear()
                self.twi_addr_mode = None
            elif val & (1 << 4):  # STP
                if self.twi_addr_mode == "W" and self.twi_tx:
                    reply = self.sensor.handle_i2c_write(bytes(self.twi_tx))
                    if reply:
                        self.twi_rx = bytearray(reply)
                self.twi_stat = 0xF8
                self.twi_cntr = val & ~0x18
                self.twi_data_written = False
                self.twi_addr_mode = None
            elif not (val & (1 << 3)):  # Host cleared INT flag -> advance state machine
                if self.twi_stat == 0x08:
                    if not self.twi_data_written:
                        return  # redundant ~INT right after STA before TWI_DATA write
                    self.twi_data_written = False
                    addr7 = self.twi_data >> 1
                    rw = self.twi_data & 1
                    assert addr7 == 0x70, f"Unexpected I2C addr {addr7:#x}"
                    if rw == 0:
                        self.twi_addr_mode = "W"
                        self.twi_stat = 0x18
                    else:
                        self.twi_addr_mode = "R"
                        self.twi_stat = 0x40
                    self.twi_cntr = val | (1 << 3)
                elif self.twi_stat in (0x18, 0x28):
                    self.twi_data_written = False
                    self.twi_tx.append(self.twi_data & 0xFF)
                    self.twi_stat = 0x28
                    self.twi_cntr = val | (1 << 3)
                elif self.twi_stat in (0x40, 0x50):
                    self.twi_data = self.twi_rx.pop(0) if self.twi_rx else 0
                    self.twi_stat = 0x50 if (val & (1 << 2)) else 0x58
                    self.twi_cntr = val | (1 << 3)
                else:
                    self.twi_cntr = val
            else:
                self.twi_cntr = val
            return

        if a == 0x01C02004:  # DMA_IRQ_PEND W1C
            self.regs[a] = self.regs.get(a, 0) & ~val
            return

        # SPI1
        if a == 0x01C06004:  # SPI1_GCR (bit 31 self-clears)
            self.regs[a] = val & ~(1 << 31)
            return
        if a == 0x01C06018:  # SPI1_FCR
            if val & (1 << 31):
                self.spi1_tx_fifo.clear()
            if val & (1 << 15):
                self.spi1_rx_fifo.clear()
            self.regs[a] = val & ~0x80008000
            return
        if a == 0x01C06200:  # SPI1_TXD
            self.spi1_tx_fifo.append(val & 0xFF)
            return
        if a == 0x01C06008:  # SPI1_TCR
            if val & (1 << 31):
                mtc = self.regs.get(0x01C06034, 0)
                mbc = self.regs.get(0x01C06030, 0)
                fcr = self.regs.get(0x01C06018, 0)
                ndma_cfg = self.regs.get(0x01C02120, 0)
                if mtc > 0:
                    self.spi1_tx_cmds.append(bytes(self.spi1_tx_fifo[:mtc]))
                    self.spi1_tx_fifo.clear()
                    self.spi1_rx_fifo = bytearray(mbc)
                elif (fcr & (1 << 8)) and not (fcr & (1 << 24)) and (ndma_cfg & (1 << 31)):   # RX DMA request = bit 8 (stock 0x800DF134)
                    assert ndma_cfg == 0x80910025, f"Expected NDMA_CFG=0x80910025, got {ndma_cfg:#x}"
                    assert self.regs.get(0x01C02124) == 0x01C06300, "NDMA1 SRC != SPI1_RXD"
                    assert mbc == SENSOR_FRAME_SZ and self.regs.get(0x01C0212C) == SENSOR_FRAME_SZ
                    dst = self.regs[0x01C02128]
                    frame = self.sensor.build_thermal_frame()
                    uc.mem_write(dst, frame)
                    self.regs[0x01C02120] = ndma_cfg & ~(1 << 31)
                    self.regs[0x01C02004] = self.regs.get(0x01C02004, 0) | (1 << 3)
                    self.spi1_dma_frames += 1
                self.regs[a] = val & ~(1 << 31)
                return
            self.regs[a] = val
            return

        # DEFE
        if a == 0x01E00004:
            if val & 0x00010000:
                src = self.regs.get(0x01E00020, 0)
                dst = self.regs.get(0x01E00050, 0)
                in_sz = self.regs.get(0x01E00100, 0)
                out_sz = self.regs.get(0x01E00104, 0)
                in_w = (in_sz & 0xFFFF) + 1
                in_h = ((in_sz >> 16) & 0xFFFF) + 1
                out_w = (out_sz & 0xFFFF) + 1
                out_h = ((out_sz >> 16) & 0xFFFF) + 1
                run_defe_scale(uc, src, dst, in_w, in_h, out_w, out_h, self.regs.get(0x01E0004C, 0x112) & 3)
                self.defe_runs += 1
                self.regs[a] = val & ~0x00010000
                return
            self.regs[a] = val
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
        mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)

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
            assert mu.reg_read(r) == v
        bad_sram = [a for a in sram_writes if not ((0xA000 <= a < 0xAC00) or (caller_sp - 64 <= a < caller_sp))]
        assert not bad_sram
        res = struct.unpack("<16I", mu.mem_read(0xA000, 64))
        assert res[0] == 0x4D415244 and res[1] == 1 and res[7] == 1
        assert res[2] == 32 and res[3] == 1 and res[4] == 9 and res[5] == 13
        print(f"  [{clk_mode}] OK: 32MB DDR col=9 row=13 SCONR={res[13]:#x}")

    print("[2/4] Comparing Stage A vs stock boot0...")
    boot0 = open(STOCK_DUMP, "rb").read(0x4E00)
    soc_b = F1C100sModel(initial_clocks="osc24", alias_32m=True)
    mu_b = new_arm926_uc()
    mu_b.mem_map(0x00000000, 0x10000)
    mu_b.mem_write(0x00000000, boot0)
    mu_b.mmio_map(0x80000000, 0x02000000, soc_b.dram_r, None, soc_b.dram_w, None)
    mu_b.mmio_map(0x01C00000, 0x40000, soc_b.mmio_r, 0x01C00000, soc_b.mmio_w, 0x01C00000)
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
        assert (soc.regs[reg] & mask) == (soc_b.regs[reg] & mask)
    print("  boot0 CCU + DRAMC register parity: EXACT MATCH")


def composite_debe_2layer(mu, regs):
    mode = regs.get(0x01E60800, 0)
    assert mode == 0x00000303, f"Expected DEBE_MODE=0x303, got {mode:#x}"
    fb0 = (regs[0x01E60850] >> 3) | ((regs.get(0x01E60860, 0) & 0x7) << 29)
    fb1 = (regs[0x01E60854] >> 3) | ((regs.get(0x01E60864, 0) & 0x7) << 29)
    assert fb0 in (0x80300000, 0x80390000, 0x81A00000, 0x81A90000), f"Bad DEBE_LAY0_FB: {fb0:#x}"   # camera, video player
    assert fb1 in (0x80420000, 0x804C0000), f"Bad DEBE_LAY1_FB: {fb1:#x}"

    therm = bytes(mu.mem_read(fb0, 320 * 427 * 4))
    ui = bytes(mu.mem_read(fb1, 320 * 480 * 4))
    rgb = bytearray(320 * 480 * 3)

    for y in range(480):
        for x in range(320):
            if 1 <= y < 428:
                tp = struct.unpack_from("<I", therm, ((y - 1) * 320 + x) * 4)[0]
                br, bg, bb = (tp >> 16) & 0xFF, (tp >> 8) & 0xFF, tp & 0xFF
            else:
                br, bg, bb = 0, 0, 0
            up = struct.unpack_from("<I", ui, (y * 320 + x) * 4)[0]
            a = (up >> 24) & 0xFF
            if a == 255:
                r, g, b = (up >> 16) & 0xFF, (up >> 8) & 0xFF, up & 0xFF
            elif a == 0:
                r, g, b = br, bg, bb
            else:
                inv = 255 - a
                r = (((up >> 16) & 0xFF) * a + br * inv) // 255
                g = (((up >> 8) & 0xFF) * a + bg * inv) // 255
                b = ((up & 0xFF) * a + bb * inv) // 255
            o = (y * 320 + x) * 3
            rgb[o] = r
            rgb[o + 1] = g
            rgb[o + 2] = b
    return fb0, fb1, bytes(rgb)


def run_m2_session(power_off_test=False):
    m2_code = open(os.path.join(OUT_DIR, "m2.bin"), "rb").read()
    soc = F1C100sModel(initial_clocks="osc24", alias_32m=False)
    soc.regs.update({
        0x01C20000: 0x90001000,
        0x01C20028: 0x90041800,
        0x01C20050: 0x00020000,
        0x01C20054: 0x00012110,
    })

    mu = new_arm926_uc()
    mu.mem_map(0x00000000, 0x10000)
    mu.mem_map(0x80000000, 0x02000000)
    mu.mem_write(0x80080000, m2_code)

    for base, sz in ((0x01C00000, 0x40000), (0x01E00000, 0x10000), (0x01E60000, 0x10000)):
        mu.mmio_map(base, sz, soc.mmio_r, base, soc.mmio_w, base)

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

    # Boot + LCD + AT32 + 19-step sensor init over TWI0 (takes ~3s simulated -> run until main loop)
    mu.emu_start(0x80080000, 0, count=75_000_000)

    def raise_irq():
        cpsr = mu.reg_read(UC_ARM_REG_CPSR)
        for _ in range(400):    # the timer reads mask IRQs for a few instructions: step out of that window
            if (cpsr & 0x80) == 0:
                break
            mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=20000 if (cpsr & 0x1F) == 0x12 else 1)
            cpsr = mu.reg_read(UC_ARM_REG_CPSR)
        assert (cpsr & 0x80) == 0, f"IRQs disabled! cpsr={cpsr:#x} pc={mu.reg_read(UC_ARM_REG_PC):#x}"
        pc = mu.reg_read(UC_ARM_REG_PC)
        mu.reg_write(UC_ARM_REG_CPSR, (cpsr & ~0x1F) | 0x92)
        mu.reg_write(UC_ARM_REG_SPSR, cpsr)
        mu.reg_write(UC_ARM_REG_LR, pc + 4)
        mu.emu_start(0x00000018, 0, count=80_000)

    def trigger_vsync():
        soc.regs[0x01C0C004] = soc.regs.get(0x01C0C004, 0) | (1 << 15)
        raise_irq()

    def trigger_pe5():
        soc.regs[0x01C20A34] = soc.regs.get(0x01C20A34, 0) | (1 << 5)
        raise_irq()

    def step_main(instrs=2_500_000):
        mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=instrs)

    # Frame 1: PE5 thermal VSYNC -> SPI1/NDMA -> DEFE -> main draws HUD + waits for TCON VSYNC
    trigger_pe5()
    step_main(2_000_000)
    trigger_vsync()
    step_main(500_000)

    # Button interaction: RIGHT (0x0120) -> palette 9->10; UP (0x0101) -> range 0->1; DOWN hold (0x0602) -> LED ON
    soc.uart0_rx.extend(make_frame(0x01, b"\x01\x20"))
    raise_irq()
    step_main(1_500_000)

    soc.uart0_rx.extend(make_frame(0x01, b"\x01\x01"))
    raise_irq()
    step_main(1_500_000)

    soc.uart0_rx.extend(make_frame(0x01, b"\x06\x02"))
    raise_irq()
    step_main(1_500_000)

    # Frame 2 after key changes, then VSYNC flip
    trigger_pe5()
    step_main(2_000_000)
    trigger_vsync()
    step_main(500_000)

    if power_off_test:
        for _ in range(300):                                 # a 3 s Power hold (time based: 2.0 s of continuous hold frames)
            soc.uart0_rx.extend(make_frame(0x01, b"\x06\x40"))
            soc.t += 240_000                                 # 10 ms of model time between frames
            mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=80_000)
        mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=25_000_000)
        assert (soc.regs.get(0x01C20810, 0) & (1 << 2)) == 0, "PA2 backlight not turned off!"
        tx_frames = parse_frames(bytes(soc.uart0_tx))
        off_cmds = [f for f in tx_frames if f == (0x21, b"\x00")]
        assert len(off_cmds) >= 3, f"Expected >=3 power-off 0x21(00), got {off_cmds}"
        assert soc.wdt_reset_triggered, "WDT reset not triggered!"
        print("  Power-off sequence (PA2=0, 3x 0x21(00), WDT reset): OK")
        return

    # --- Invariants ---
    assert not soc.spi0_touched, f"m2 touched SPI0! {soc.spi0_touched}"
    assert soc.regs.get(0x01C20CB8, 0) == 0, f"WDT not disabled! WDT_MODE={soc.regs.get(0x01C20CB8):#x}"

    # 1. Exact LCD SPI sequence parity
    stock_seq = extract_stock_lcd_sequence()
    m2_seq = soc.lcd_dec.finish()
    assert [e for e in m2_seq if e[0] != "BL"] == [e for e in stock_seq if e[0] != "BL"]
    assert ("BL", 1) in m2_seq

    # 2. TWI0 Xcore sensor init + key-triggered palette/range updates
    classes_subs = [(c, s, rw) for (c, s, rw, _) in soc.sensor.cmd_log]
    assert (0x74, 0x20, 1) in classes_subs, "Missing initial 74/20 ID read"
    assert (0x78, 0x1A, 0) in classes_subs, "Missing 19-step cmd 78/1A"
    assert (0x7D, 0x09, 0) in classes_subs, "Missing distance cmd 7D/09"
    assert (0x78, 0x20, 0, b"\x09") in soc.sensor.cmd_log, "Missing initial palette=9"
    assert (0x78, 0x20, 0, b"\x0A") in soc.sensor.cmd_log, "RIGHT key did not advance palette to 10!"
    assert (0x7D, 0x05, 0, b"\x02") in soc.sensor.cmd_log, "UP key did not change range to 100~550C (code 2)!"
    assert soc.sensor.palette == 10
    assert soc.sensor.range_code == 2

    # 3. AT32 frames including LED toggle 0x22(0x64)
    tx_frames = parse_frames(bytes(soc.uart0_tx))
    assert (0x25, b"\x01") in tx_frames
    assert (0x21, b"\x01") in tx_frames
    assert (0x16, b"\x00") in tx_frames
    assert (0x12, b"\x00") in tx_frames
    assert (0x22, b"\x64") in tx_frames, f"DOWN hold did not toggle LED 0x22(0x64)! tx={tx_frames}"
    assert 1 in soc.pe4_history and 0 in soc.pe4_history and soc.pe4_history[-1] == 1

    # 4. SPI1 PIO + NDMA + DEFE + 2-layer DEBE composite
    assert soc.spi1_dma_frames >= 2, f"Expected >=2 SPI1 DMA frames, got {soc.spi1_dma_frames}"
    assert soc.defe_runs >= 2, f"Expected >=2 DEFE runs, got {soc.defe_runs}"
    assert soc.spi1_tx_cmds and soc.spi1_tx_cmds[0][0] == 0xE1 and len(soc.spi1_tx_cmds[0]) == 32
    assert soc.regs[0x01C06024] in (0x1001, 0x1002, 0x1003), f"SPI1_CCR={soc.regs[0x01C06024]:#x}"

    u1 = soc.uart1_tx.decode("ascii", errors="replace")
    assert "[ET15C-M2] boot OK" in u1, f"Missing UART1 banner: {u1!r}"

    fb0, fb1, rgb = composite_debe_2layer(mu, soc.regs)
    png_path = os.path.join(OUT_DIR, "m2_demo.png")
    write_png_rgb888(png_path, 320, 480, rgb)
    print(f"  LCD SPI seq: EXACT MATCH | TWI0 cmds: {len(soc.sensor.cmd_log)} | SPI1/DEFE frames: {soc.spi1_dma_frames}")
    print(f"  Keys (RIGHT->pal=10, UP->range=100~550C, DOWN->LED=ON): OK")
    print(f"  2-layer DEBE (LAY0={fb0:#x}, LAY1={fb1:#x}) -> {png_path}")


def main():
    test_stage_a()
    print("[3/4] Testing Milestone 2 (out/m2.bin + sensor + DEFE + DEBE)...")
    run_m2_session(power_off_test=False)
    print("[4/4] Testing Milestone 2 Power-Off sequence...")
    run_m2_session(power_off_test=True)
    print("ALL M2 OFFLINE TESTS: PASS")


if __name__ == "__main__":
    main()
