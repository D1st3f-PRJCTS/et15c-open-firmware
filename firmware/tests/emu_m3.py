#!/usr/bin/env python3
"""
Offline Unicorn tests for out/m3.bin (the ET15C application started from the SD-boot SPL or over FEL).
Reuses the m2 peripheral model (emu_m2.F1C100sModel / XcoreSensorMock) and adds:

  * a scripted AT32 (0x16/0x12/0x14/0x26, status byte selectable, key frames on demand, hold windows)
  * PE5 frame strobes every 40 ms (25 Hz) starting 1.4 s after the launch, with stall windows (module shutter)
  * a bit-level I2C slave at 0x70 on PE11/PE12 with the device's behaviours (stretches, empty length polls,
    unanswered 7D/02 + stale frame, address NACK window)
  * the harness delivers the PE5 and TCON VBlank interrupts like the INTC would (the application is interrupt driven)

Scenarios: S1 started by the SPL (hand-over block): no second handshake, live frames, background script done;
S2 started over FEL: handshake + launch by the app itself; S3 module stall = calibration state + statistics;
S4 runtime commands queued without blocking the video; S5 module absent: no freeze.
"""
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m2 as M                                       # noqa: E402
import emu_sdw as E                                      # noqa: E402
from emu_m2 import make_frame, parse_frames              # noqa: E402

from unicorn.arm_const import (UC_ARM_REG_PC, UC_ARM_REG_CPSR, UC_ARM_REG_SPSR,   # noqa: E402
                               UC_ARM_REG_LR)

OUT = M.OUT_DIR
TC = "/home/d1st3f/et15c/dev/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin/arm-none-eabi-"
HZ = 24_000_000
ST = dict(AT32=1, HOLD=2, BOOTRSN=3, LAUNCH=4, PE5=5, SETTLE=6, I2C=7, RUN=8, FAIL=9)
ST_NAME = {v: k for k, v in ST.items()}
ID36 = b"ET15C-TEST-MODULE-ABCDEFGHIJ-0123456"
assert len(ID36) == 36                                    # -> 4 + 36 + 4 = 44-byte CC read
UI_YELLOW = 0xFFFFDC28


def sym(elf, name):
    out = subprocess.check_output([TC + "nm", elf], text=True)
    for ln in out.splitlines():
        p = ln.split()
        if len(p) == 3 and p[2] == name:
            return int(p[0], 16)
    raise KeyError(name)


STALE = bytes([0xF0, 0x04, 0x36, 0x7D, 0x03, 0x00, 0xB6, 0xFF])      # device: late 7D/03 frame


class M3Sensor(M.XcoreSensorMock):
    """Module behaviour measured on the device: 7D/03 answers only after 3 empty length polls,
    7D/02 gets NO answer and the next command's poll first returns a stale 7D/03 frame."""

    def __init__(self):
        super().__init__()
        self.regs[(0x74, 0x20)] = ID36
        self.last_tag = None
        self.zero_polls = 0
        self.stale_pending = False
        self.real_next = None
        self.bb_polls = 0
        self.stale_served = 0
        self.cmd_t = []
        self.noresp = set()
        self.clock = lambda: 0

    def handle_i2c_write(self, buf):
        tag = buf[0] if buf else None
        self.last_tag = tag
        if tag == 0xAA:
            r = super().handle_i2c_write(buf)
            self.cmd_t.append(self.clock())
            real = self.resp_frame
            cls, sub = buf[4], buf[5]
            self.zero_polls = 3 if (cls, sub) == (0x7D, 0x03) else 0
            if (cls, sub) == (0x7D, 0x02) or (cls, sub) in self.noresp:
                self.resp_frame = b""                   # no answer at all
                self.stale_pending = True
            elif self.stale_pending:
                self.stale_pending = False
                self.real_next = real
                self.resp_frame = STALE
            return r
        if tag == 0xBB:
            self.bb_polls += 1
            if self.zero_polls > 0:
                self.zero_polls -= 1
                return struct.pack(">H", 0)
            return super().handle_i2c_write(buf)
        if tag == 0xCC:
            r = super().handle_i2c_write(buf)
            if self.resp_frame is STALE or self.resp_frame == STALE:
                self.stale_served += 1
                self.resp_frame = self.real_next or b""
                self.real_next = None
            return r
        return super().handle_i2c_write(buf)


class M3Soc(M.F1C100sModel):
    def __init__(self, status=0x04, hold_windows=(), stuck_cc=0, nack_until=0, pe5_needs_hold=False, card=None, hold_drop=0.0, rtc=b"\x1a\x0c\x06\x04\x2d\x14"):
        self.mu = None                         # set by Run: the DMA model reads the sample buffer from memory
        self.audio_log = []                    # NDMA channel 0 -> codec: dicts per transfer
        self.audio_end = 0
        self.usb = None                        # tests/emu_usb.py: MUSB device model at 0x01C13000
        self.hold_drop = hold_drop             # fraction of Power hold frames lost on the way (polled/blocked UART)
        self.hold_rnd = __import__('random').Random(5)
        self.rtc = rtc                        # AT32 RTC answer to 0x13 (None = no answer)
        super().__init__(initial_clocks="osc24", alias_32m=False)
        self.sdc = None
        if card is not None:                  # SMHC0 + SD card model of the SD writer test, backed by `card`
            self.sdc = E.Smhc(blocks=16)
            self.sdc.disk = card
            self.sdc.csd_c_size = len(card) // 512 // 1024 - 1
        self.regs.update({0x01C20000: 0x90001000, 0x01C20028: 0x90041800,
                          0x01C20050: 0x00020000, 0x01C20054: 0x00012110})
        self.sensor = M3Sensor()
        self.sensor.clock = lambda: self.t
        self.status = status
        self.hold_windows = [(int(a * HZ), int(b * HZ)) for a, b in hold_windows]
        self.hold_idx = 0
        self.hold_next = self.hold_windows[0][0] if self.hold_windows else None
        self.last_hold_t = None
        self.pe5_needs_hold = pe5_needs_hold
        self.stuck_cc = stuck_cc
        self.nack_until = nack_until          # absolute ticks; 0 = never NACK
        self.tx_log = []                      # (t, cmd, data)
        self.nframes = 0
        self.launch_t = None
        self.launches = 0
        self.pe5_seen = 0
        self.stall_windows = []
        self.t_25 = None
        self.cfg1_log = []
        self.cfg0_pin5 = set()
        self.long_reads = 0
        self.idle_pulses = 0                  # SCL clocks seen while no transaction is open
        # I2C slave state
        self.sl = "IDLE"
        self.rx_cnt = 0
        self.rx_shift = 0
        self.rw = 0
        self.wr_buf = bytearray()
        self.rd_buf = bytearray()
        self.tx_cnt = 0
        self.tx_byte = 0
        self.s_sda_low = False
        self.stretch_until = 0
        self.p_scl = 1
        self.p_sda = 1
        self.on_uart0_tx_frame = self._on_tx

    # ---- scripted AT32
    def _on_tx(self, s):
        frames = parse_frames(bytes(self.uart0_tx))
        while self.nframes < len(frames):
            cmd, data = frames[self.nframes]
            self.nframes += 1
            self.tx_log.append((self.t, cmd, data))
            if cmd == 0x16:
                self.uart0_rx.extend(make_frame(0x06, b"\x00\xC8"))
            elif cmd == 0x12:
                self.uart0_rx.extend(make_frame(0x02, bytes([self.status])))
            elif cmd == 0x14:
                self.uart0_rx.extend(make_frame(0x04, bytes(range(0xF0, 0xFC))))
            elif cmd == 0x26:
                self.uart0_rx.extend(make_frame(0x07, bytes(range(16))))
            elif cmd == 0x13 and self.rtc is not None:
                self.uart0_rx.extend(make_frame(0x03, self.rtc))
            elif cmd == 0x24:
                self.rtc = bytes(data)
            elif cmd == 0x25:
                self.t_25 = self.t
            elif cmd == 0x21 and data == b"\x01":
                self.launches += 1
                held = self.last_hold_t is not None and self.t - self.last_hold_t < int(0.2 * HZ)
                if self.launch_t is None and (held or not self.pe5_needs_hold):
                    self.launch_t = self.t

    def _inject(self):
        step = int(0.006 * HZ)
        while self.hold_next is not None and self.hold_next <= self.t:
            t0, t1 = self.hold_windows[self.hold_idx]
            if self.hold_next < t1:
                if not (self.hold_drop and self.hold_rnd.random() < self.hold_drop):
                    self.uart0_rx.extend(make_frame(0x01, b"\x06\x40"))
                self.last_hold_t = self.hold_next
                self.hold_next += step
            else:
                self.uart0_rx.extend(make_frame(0x01, b"\x10\x40"))
                self.hold_idx += 1
                self.hold_next = (self.hold_windows[self.hold_idx][0]
                                  if self.hold_idx < len(self.hold_windows) else None)

    def pe5_rises(self):
        """strobes so far: one every 40 ms (25 Hz), starting 1.4 s after the launch, none inside the stall
        windows (module shutter / NUC)"""
        if self.launch_t is None:
            return 0
        start = self.launch_t + int(1.4 * HZ)
        per = int(0.040 * HZ)
        dt = self.t - start
        if dt < 0:
            return 0
        K = dt // per
        removed = 0
        for w0, w1 in self.stall_windows:
            klo = max(0, -(-(w0 - start) // per))
            khi = min(K, -(-(w1 - start) // per) - 1)
            if khi >= klo:
                removed += khi - klo + 1
        return K + 1 - removed

    # ---- open-drain lines PE11 (SCL) / PE12 (SDA) + bit-level I2C slave
    def _drives_low(self, pin):
        reg = 0x01C20890 + (pin >> 3) * 4
        field = (self.regs.get(reg, 0) >> ((pin & 7) * 4)) & 0xF
        dat = self.regs.get(0x01C208A0, 0)
        return field == 1 and not (dat >> pin) & 1

    def _lines(self):
        scl = 0 if (self._drives_low(11) or self.t < self.stretch_until) else 1
        sda = 0 if (self._drives_low(12) or self.s_sda_low) else 1
        return scl, sda

    def _lines_update(self):
        scl, sda = self._lines()
        if scl != self.p_scl:
            self.p_scl = scl
            self._on_scl(scl)
        elif sda != self.p_sda and scl == 1:
            self.p_sda = sda
            if sda == 0:
                self._on_start()
            else:
                self._on_stop()
        scl, sda = self._lines()
        self.p_scl, self.p_sda = scl, sda

    def _on_start(self):
        self.sl = "ADDR"
        self.rx_cnt = 0
        self.rx_shift = 0
        self.s_sda_low = False
        self.wr_buf = bytearray()

    def _on_stop(self):
        if self.sl == "WDATA" and self.wr_buf:
            reply = self.sensor.handle_i2c_write(bytes(self.wr_buf))
            if reply:
                self.rd_buf = bytearray(reply)
        self.sl = "IDLE"
        self.s_sda_low = False

    def _out_bit(self):
        self.s_sda_low = not ((self.tx_byte >> (7 - self.tx_cnt)) & 1)

    def _next_byte(self):
        self.tx_byte = self.rd_buf.pop(0) if self.rd_buf else 0
        self.tx_cnt = 0
        self._out_bit()

    def _on_scl(self, scl):
        sda_in = 0 if self._drives_low(12) else 1
        if scl == 1:                                   # rising
            if self.sl == "IDLE":
                self.idle_pulses += 1
            elif self.sl in ("ADDR", "WDATA") and self.rx_cnt < 8:
                self.rx_shift = ((self.rx_shift << 1) | sda_in) & 0xFF
                self.rx_cnt += 1
            return
        # falling
        if self.sl in ("ADDR", "WDATA"):
            if self.rx_cnt == 8:
                if self.sl == "ADDR":
                    ready = not (self.nack_until and self.t < self.nack_until)
                    ack = (self.rx_shift >> 1) == 0x70 and ready
                    self.rw = self.rx_shift & 1
                    if not ack:
                        self.sl = "NACKED"
                else:
                    self.wr_buf.append(self.rx_shift)
                    ack = True
                self.s_sda_low = ack
                self.rx_cnt = 9
            elif self.rx_cnt == 9:
                self.s_sda_low = False
                self.rx_cnt = 0
                self.rx_shift = 0
                if self.sl == "ADDR":
                    self.sl = "RDATA" if self.rw else "WDATA"
                    if self.rw:
                        self._start_read()
        elif self.sl == "RDATA":
            self.tx_cnt += 1
            if self.tx_cnt < 8:
                self._out_bit()
            elif self.tx_cnt == 8:
                self.s_sda_low = False                  # release for the master's ACK
            else:
                if sda_in == 0:                          # master ACK -> next byte
                    self._next_byte()
                else:
                    self.s_sda_low = False
                    self.sl = "NACKED"

    def _start_read(self):
        tag = self.sensor.last_tag
        if tag == 0xCC:
            if len(self.sensor.resp_frame) == 44:
                self.long_reads += 1
            if self.stuck_cc > 0:
                self.stuck_cc -= 1
                self.stretch_until = self.t + int(0.3 * HZ)    # > the master 100 ms stretch tolerance
            else:
                self.stretch_until = self.t + int(0.022 * HZ)
        elif tag == 0xBB:
            self.stretch_until = self.t + int(0.0015 * HZ)
        self._next_byte()

    # ---- registers
    def mmio_r(self, uc, off, size, base):
        a = base + off
        if self.sdc is not None and 0x01C0F000 <= a < 0x01C10000:
            self.t += M.TICK_PER_ACCESS
            return self.sdc.smhc_r(a - 0x01C0F000)
        if self.usb is not None and 0x01C13000 <= a < 0x01C13800:
            self.t += M.TICK_PER_ACCESS
            return self.usb.rd(a - 0x01C13000, size)
        if 0x01C25000 <= a < 0x01C25100:
            self._inject()
        if a == 0x01C208A0:
            self._lines_update()
        if a == 0x01C20A34:                               # PE EINT pending: latch new strobes
            n = self.pe5_rises()
            if n > self.pe5_seen:
                self.pe5_seen = n
                self.regs[a] = self.regs.get(a, 0) | (1 << 5)
        if a == 0x01C20008:                               # PLL_AUDIO: locked as soon as enabled
            v = self.regs.get(a, 0)
            return v | ((1 << 28) if v & (1 << 31) else 0)
        if a == 0x01C02100 and self.audio_end:            # NDMA ch0: the transfer finishes after bc / (2 * 16 kHz)
            if self.t >= self.audio_end:
                self.regs[a] = self.regs.get(a, 0) & ~(1 << 31)
                self.audio_end = 0
        v = super().mmio_r(uc, off, size, base)
        if a == 0x01C208A0:                               # PE DAT
            scl, sda = self._lines()
            v = (v & ~((1 << 5) | (1 << 11) | (1 << 12))) | (scl << 11) | (sda << 12)    # PE5 level always 0
        return v

    def mmio_w(self, uc, off, size, val, base):
        a = base + off
        if self.sdc is not None and 0x01C0F000 <= a < 0x01C10000:
            self.t += M.TICK_PER_ACCESS
            return self.sdc.smhc_w(a - 0x01C0F000, val)
        if self.usb is not None and 0x01C13000 <= a < 0x01C13800:
            self.t += M.TICK_PER_ACCESS
            return self.usb.wr(a - 0x01C13000, size, val)
        if a == 0x01C20088 and self.sdc is not None:        # SMHC0 clock: the card model needs it (4-bit / 50 MHz checks)
            self.sdc.ccu_write(val)
        if a in (0x01C20894, 0x01C208A0, 0x01C20890):
            self._lines_update()
        if a == 0x01C02100 and (val >> 31) & 1:           # NDMA ch0 start (audio)
            src, dst, bc = self.regs.get(0x01C02104, 0), self.regs.get(0x01C02108, 0), self.regs.get(0x01C0210C, 0)
            pcm = bytes(self.mu.mem_read(src, bc)) if self.mu is not None else b""
            self.audio_log.append(dict(t=self.t, cfg=val, src=src, dst=dst, bc=bc, pcm=pcm,
                                       fifoc=self.regs.get(0x01C23C04, 0), actl=self.regs.get(0x01C23C20, 0),
                                       pll=self.regs.get(0x01C20008, 0), pd=self.regs.get(0x01C2087C, 0) & 1))
            self.audio_end = self.t + int(bc / 2 / 16000.0 * HZ)
        if a == 0x01C02100 and not (val >> 31) & 1:
            self.audio_end = 0
        if a == 0x01C20894:
            self.cfg1_log.append(val)
        elif a == 0x01C20890:
            self.cfg0_pin5.add((val >> 20) & 0xF)
        super().mmio_w(uc, off, size, val, base)
        if a in (0x01C20894, 0x01C208A0, 0x01C20890):
            self._lines_update()



# ---- cam struct offsets (checked by _Static_asserts in src/cam.c) ----
CAM = dict(frames=0x00, strobes=0x04, captured=0x08, skipped=0x0C, dma_err=0x10, bad_frames=0x14, calib_count=0x18,
           script_done=0x1C, cmds_done=0x20, cmds_fail=0x24, state=0x28, gap_ms=0x2C, qn=0x30, i2c_recov=0x34,
           last_strobe_ms=0x38)
CAM_OFF = {}      # filled from the compiler's layout (see load_layout)
CAM_NO_SIGNAL, CAM_WARMUP, CAM_LIVE, CAM_CALIBRATING = 0, 1, 2, 3
UI_ACCENT = 0xFFFFB224


class Run:
    def __init__(self, name, spl=True, **kw):
        self.name = name
        ocr = kw.pop("ocr", 0xC0FF8000)                       # OCR the SPL left (bit 30 = block addressing; 0x80FF8000 = SDSC byte addressing)
        reason = kw.pop("reason", 0x1998)                   # AT32 boot reason handed over by the SPL (0x1998 = button, 0x0108 = charger / USB, 0 = none)
        self.bmp = kw.pop("bmp", False)                     # photo format BMP (the default is the radiometric JPEG)
        spl_res = kw.pop("spl_res", {})                     # further SPL results-block words {offset: value} (boot reason first/post/count, key frames)
        self.soc = M3Soc(**kw)
        self.mu = M.new_arm926_uc()
        self.soc.mu = self.mu
        if self.soc.sdc is not None:                           # the IDMAC model reads / writes the descriptors and buffers in DRAM
            self.soc.sdc.mu = self.mu
            self.soc.sdc.clock = lambda: self.soc.t
        self.mu.mem_map(0x00000000, 0x10000)
        self.mu.mem_map(0x80000000, 0x02000000)
        self.elf = os.path.join(OUT, "m3.elf")
        self.mu.mem_write(0x80080000, open(os.path.join(OUT, "m3.bin"), "rb").read())
        for base, sz in ((0x01C00000, 0x40000), (0x01E00000, 0x10000), (0x01E60000, 0x10000)):
            self.mu.mmio_map(base, sz, self.soc.mmio_r, base, self.soc.mmio_w, base)
        self.mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
        if spl:
            # what fw/spl/spl.c leaves at SRAM 0xAC00 after handshake + launch + app load
            blk = bytearray(0x880)
            for off, val in ((0x00, 0x31424453), (0x0C, (1 << 9) | (1 << 15)), (0xB4, reason), (0xD4, self.soc.status),
                             (0xD8, 0xC8), (0x120, 0x314C5053), (0x124, 11), (0x128, 0), (0x148, ocr), (0x14C, 0x1234), (0x158, 106000),
                             (0x15C, 472000)):
                struct.pack_into("<I", blk, off, val)
            for off, val in spl_res.items():
                struct.pack_into("<I", blk, off, val)
            self.mu.mem_write(0xAC00, bytes(blk))
            self.soc.launch_t = -int(0.5 * HZ)               # the module was started by the SPL's launch
        self.gsa = sym(self.elf, "g_set") + 34 if self.bmp else 0       # settings.photo_fmt: 1 = BMP
        self.cam_addr = sym(self.elf, "cam")
        lay = struct.unpack("<4I", bytes(self.mu.mem_read(sym(self.elf, "cam_layout"), 16)))
        CAM_OFF.update(dict(zip(("calib_stall_last_ms", "calib_interval_last_ms", "calib_avg10_ms", "marks"), lay)))
        self.pc = 0x80080000
        self.next_vbl = int(0.015 * HZ)
        self.delivered_pe5 = 0
        self.log = []                                          # (t, state)
        self.states = set()

    # ---- probes
    def probe(self, name):
        return struct.unpack("<I", bytes(self.mu.mem_read(self.cam_addr + CAM[name], 4)))[0]

    def off(self, name):
        return CAM_OFF[name]

    def mark_off(self):
        return CAM_OFF["marks"]

    def cam_u32(self, off):
        return struct.unpack("<I", bytes(self.mu.mem_read(self.cam_addr + off, 4)))[0]

    # ---- interrupts like the INTC would raise them
    def raise_irq(self):
        mu = self.mu
        cpsr = mu.reg_read(UC_ARM_REG_CPSR)
        for _ in range(400):                    # finish a previous ISR / leave a short IRQ-masked critical section
            if (cpsr & 0x80) == 0:
                break
            mu.emu_start(mu.reg_read(UC_ARM_REG_PC), 0, count=20000 if (cpsr & 0x1F) == 0x12 else 1)
            cpsr = mu.reg_read(UC_ARM_REG_CPSR)
        if cpsr & 0x80:                         # still masked: the final power-off spin (irq_global_disable) - nothing to deliver
            return
        pc = mu.reg_read(UC_ARM_REG_PC)
        mu.reg_write(UC_ARM_REG_CPSR, (cpsr & ~0x1F) | 0x92)
        mu.reg_write(UC_ARM_REG_SPSR, cpsr)
        mu.reg_write(UC_ARM_REG_LR, pc + 4)
        mu.emu_start(0x00000018, 0, count=60_000)

    def deliver(self):
        soc = self.soc
        n = soc.pe5_rises()
        if n > self.delivered_pe5:
            self.delivered_pe5 = n
            soc.pe5_seen = n
            soc.regs[0x01C20A34] = soc.regs.get(0x01C20A34, 0) | (1 << 5)
            if soc.regs.get(0x01C20A30, 0) & (1 << 5):
                self.raise_irq()
        if soc.t >= self.next_vbl:
            self.next_vbl = soc.t + int(0.015 * HZ)
            soc.regs[0x01C0C004] = soc.regs.get(0x01C0C004, 0) | (1 << 15)
            if soc.regs.get(0x01C0C004, 0) & (1 << 31):
                self.raise_irq()

    def run(self, until, cap_s=30, chunk=60_000):
        n = 0
        while self.soc.t < cap_s * HZ:
            if self.gsa:
                self.mu.mem_write(self.gsa, b"\x01")
            try:
                self.mu.emu_start(self.pc, 0, count=chunk)
            except Exception as e:                              # noqa: BLE001
                from unicorn.arm_const import UC_ARM_REG_LR
                raise AssertionError(f"{self.name}: emulation fault {e} at pc={self.mu.reg_read(UC_ARM_REG_PC):#x} "
                                     f"lr={self.mu.reg_read(UC_ARM_REG_LR):#x} t={self.soc.t / HZ:.3f}s "
                                     f"{self.nearest(self.mu.reg_read(UC_ARM_REG_LR))}")
            self.pc = self.mu.reg_read(UC_ARM_REG_PC)
            self.deliver()
            self.pc = self.mu.reg_read(UC_ARM_REG_PC)          # an injected IRQ moved the CPU on
            self.states.add(self.probe("state"))
            if until(self):
                return
        raise AssertionError(f"{self.name}: timeout at t={self.soc.t / HZ:.1f}s frames={self.probe('frames')} "
                             f"strobes={self.probe('strobes')} done={self.probe('script_done')}")

    def nearest(self, addr):
        best = ""
        for ln in subprocess.check_output([TC + "nm", "-n", self.elf], text=True).splitlines():
            p = ln.split()
            if len(p) == 3 and int(p[0], 16) <= addr:
                best = p[2]
        return best

    def run_for(self, seconds, chunk=60_000):
        t_end = self.soc.t + int(seconds * HZ)
        self.run(lambda r: r.soc.t >= t_end, cap_s=(t_end / HZ) + 1, chunk=chunk)

    def key(self, code_hi, code_lo):
        self.soc.uart0_rx.extend(make_frame(0x01, bytes([code_hi, code_lo])))

    def png(self, fname):
        try:
            _, _, rgb = M.composite_debe_2layer(self.mu, self.soc.regs)
            M.write_png_rgb888(os.path.join(OUT, fname), 320, 480, rgb)
        except AssertionError:
            pass

    def ui_has(self, color, x0, y0, x1, y1):
        for fb in (0x80420000, 0x804C0000):
            buf = bytes(self.mu.mem_read(fb + y0 * 320 * 4, (y1 - y0) * 320 * 4))
            for y in range(y1 - y0):
                for x in range(x0, x1):
                    if struct.unpack_from("<I", buf, (y * 320 + x) * 4)[0] == color:
                        return True
        return False


def script_ok(r):
    soc = r.soc
    got = [(c, s_, w, d) for c, s_, w, d in soc.sensor.cmd_log]
    keys = [(c, s_, w) for c, s_, w, _ in got]
    # the stock sequence of dbg.py sensorinit (steps 1..20): identification reads, configuration, format checks, user settings
    want = [(0x74, 0x20, 1), (0x74, 0x03, 1), (0x74, 0x04, 1), (0x74, 0x05, 1), (0x74, 0x06, 1), (0x78, 0x1A, 0),
            (0x7D, 0x03, 0), (0x7D, 0x01, 1), (0x7D, 0x02, 0), (0x7D, 0x0C, 0), (0x7D, 0x08, 0), (0x78, 0x10, 0),
            (0x78, 0x02, 0), (0x78, 0x03, 0), (0x7D, 0x0E, 0), (0x7D, 0x16, 1), (0x70, 0x11, 1), (0x7D, 0x18, 1),
            (0x78, 0x20, 0), (0x7D, 0x05, 0), (0x7D, 0x09, 0)]
    assert keys[:len(want)] == want, keys[:24]
    assert (0x74, 0x10, 0) not in keys, "74/10 save sent although the stream format already matched"
    assert (0x78, 0x20, 0, b"\x09") in got and (0x7D, 0x05, 0, b"\x04") in got and (0x7D, 0x08, 0, b"_") in got
    assert (0x7D, 0x09, 0, b"\x02\x00\x1e") in got


def s1():
    print("[S1] started by the SPL (hand-over block), USB-charging status")
    r = Run("S1", spl=True, status=0x24)
    r.run(lambda r: r.probe("script_done") == 1 and r.probe("frames") >= 20)
    soc = r.soc
    assert not [c for _, c, d in soc.tx_log if c in (0x16, 0x14, 0x26, 0x25, 0x21)], "second handshake / launch"
    assert not soc.spi0_touched
    assert r.probe("cmds_fail") == 0 and r.probe("i2c_recov") == 0, (r.probe("cmds_fail"), r.probe("i2c_recov"))
    script_ok(r)
    # timeline marks are in order and the image is up well before the script ends
    marks = struct.unpack("<%dI" % 11, bytes(r.mu.mem_read(r.cam_addr + r.mark_off(), 44)))
    mk = dict(zip(("app", "at32", "armed", "lcd", "strobe", "capture", "frame", "s_start", "s_done"), marks))
    # device finding: the module's I2C fails while frames are clocked out, so the init script runs first and captures start after it
    assert mk["strobe"] <= mk["s_done"] <= mk["capture"] <= mk["frame"], mk
    print("  first strobe %d ms, first frame %d ms, script done %d ms (sim, after app start); %d frames, "
          "%d strobes, skipped %d" % (mk["strobe"], mk["frame"], mk["s_done"], r.probe("frames"),
                                      r.probe("strobes"), r.probe("skipped")))
    r.png("m3_live.png")
    return r


def s2():
    print("[S2] started over FEL: the application does the handshake and the launch itself")
    r = Run("S2", spl=False, status=0x04)
    r.run(lambda r: r.probe("script_done") == 1 and r.probe("frames") >= 10)
    cmds = [c for _, c, d in r.soc.tx_log][:6]
    assert cmds == [0x16, 0x12, 0x14, 0x26, 0x25, 0x21], cmds
    script_ok(r)
    print("  handshake %s, frames %d" % ([hex(c) for c in cmds], r.probe("frames")))


def s3():
    print("[S3] module stalls (shutter): calibrating state + statistics")
    r = Run("S3", spl=True, status=0x04)
    start = r.soc.launch_t + int(1.4 * HZ)
    r.soc.stall_windows = [(start + int(16.0 * HZ), start + int(17.4 * HZ)), (start + int(26.0 * HZ), start + int(27.2 * HZ)),
                           (start + int(36.0 * HZ), start + int(37.0 * HZ))]
    seen_plate = []

    def pred(r):
        if r.probe("state") == CAM_CALIBRATING and not seen_plate:
            r.run_for(0.1)
            if r.ui_has(UI_ACCENT, 40, 176, 280, 272):
                seen_plate.append(1)
                r.png("m3_calibrating.png")
        return r.soc.t > start + int(39.0 * HZ)
    r.run(pred, cap_s=80)
    assert CAM_CALIBRATING in r.states, r.states
    assert seen_plate, "the 'Calibrating' plate was never drawn"
    assert r.probe("calib_count") == 3, r.probe("calib_count")
    stall_last = r.cam_u32(r.off("calib_stall_last_ms"))
    interval = r.cam_u32(r.off("calib_interval_last_ms"))
    avg = r.cam_u32(r.off("calib_avg10_ms"))
    assert 900 <= stall_last <= 1200, stall_last
    assert 9500 <= interval <= 10500, interval
    assert 9500 <= avg <= 10500, avg
    assert r.probe("state") == CAM_LIVE
    print("  3 stalls detected, last stall %d ms, interval %d ms, avg %d ms; plate drawn" % (stall_last, interval, avg))


def s4():
    print("[S4] runtime commands never block the video")
    r = Run("S4", spl=True, status=0x04)
    r.run(lambda r: r.probe("script_done") == 1 and r.probe("frames") >= 10)
    soc = r.soc
    n0 = len(soc.sensor.cmd_log)
    f0 = r.probe("frames")
    t0 = soc.t
    soc.sensor.noresp.add((0x7D, 0x05))                     # the module never answers the range command
    def tap(code, wait=0.12):
        r.key(0x01, code)
        r.run_for(wait)
    tap(0x08)                                               # SAVE: palette sheet
    r.key(0x01, 0x01)                                       # MARK: previous palette 9 -> 8
    tap(0x01)                                               # 8 -> 7 (coalesced with the first: both keys arrive together)
    tap(0x04)                                               # MENU: done
    tap(0x04)                                               # MENU: settings
    tap(0x02)
    tap(0x02)                                               # row 3 = range
    tap(0x04)                                               # select: choice list
    r.key(0x01, 0x02)                                       # range 0 -> 1
    tap(0x02)                                               # range 1 -> 2 (auto, code 3), coalesced
    r.run_for(2.0)
    new = soc.sensor.cmd_log[n0:]
    assert (0x78, 0x20, 0, b"\x07") in new and (0x78, 0x20, 0, b"\x08") not in new, new
    assert (0x7D, 0x05, 0, b"\x03") in new and (0x7D, 0x05, 0, b"\x02") not in new, new
    times = soc.sensor.cmd_t[-len(new):]
    gaps = [b - a for a, b in zip(times, times[1:])]
    assert all(g >= int(0.05 * HZ) for g in gaps), [g / HZ for g in gaps]
    frames = r.probe("frames") - f0
    assert frames >= 40, "video stalled while commands ran: %d frames in 2 s" % frames
    assert r.probe("cmds_fail") == 0
    print("  palette/range queued and coalesced, %.0f ms apart, %d frames in 2 s while the module ignored one" % (
        min(gaps) / HZ * 1000 if gaps else 0, frames))


def s5():
    print("[S5] module absent: the UI and the AT32 stay alive")
    r = Run("S5", spl=True, status=0x04, nack_until=10 ** 12)
    r.run_for(22.0)                                           # two attempts of the init script, then the picture anyway
    assert r.probe("frames") >= 20 and r.probe("script_done") in (0, 1)
    assert r.probe("cmds_done") == 0 or r.probe("cmds_fail") > 0
    t = r.soc.t
    r.key(0x01, 0x04)                                       # OK short: menu opens, keys are still handled
    r.run_for(0.5)
    assert r.soc.t > t and not r.soc.spi0_touched
    print("  %d commands failed, video %d frames, keys handled" % (r.probe("cmds_fail"), r.probe("frames")))


def zero_cross_hz(pcm):
    n = len(pcm) // 2
    smp = struct.unpack("<%dh" % n, pcm[:n * 2])
    z = sum(1 for a, b in zip(smp, smp[1:]) if a < 0 <= b)
    return z * 16000.0 / n if n else 0.0


def s6():
    print("[S6] sound engine: start chime, key click, alarm loop + mute, sound off; camera NDMA channel untouched")
    r = Run("S6", spl=True, status=0x04)
    soc = r.soc
    r.run(lambda r: len(soc.audio_log) >= 1, cap_s=60)
    a = soc.audio_log[0]
    assert a["cfg"] == 0x80000000 | 0x12C0111 and a["dst"] == 0x01C23C0C, hex(a["cfg"])
    assert a["bc"] == 4800 * 2, a["bc"]                       # 300 ms of 16-bit mono at 16 kHz
    assert a["pll"] == 0x80005514 and (a["fifoc"] >> 29) == 3 and a["fifoc"] & 0x10 and a["fifoc"] & 0x40, hex(a["fifoc"])
    assert (a["fifoc"] >> 24) & 3 == 3 and not a["fifoc"] & 0x20 and a["actl"] & 0x3F == 50, hex(a["actl"])
    assert a["pd"] == 1, "amplifier enable (PD0) not set while playing"
    hz = zero_cross_hz(a["pcm"])
    assert 1100 < hz < 1500, hz                                  # 1047 Hz + 1568 Hz notes -> mean crossing rate
    assert max(struct.unpack("<%dh" % (len(a["pcm"]) // 2), a["pcm"])) > 10000
    n0 = len(soc.audio_log)
    f0 = r.probe("frames")
    r.run_for(0.5)                                               # chime finishes; amplifier is switched off afterwards
    r.key(0x01, 0x04)                                            # MENU press (opens settings) -> click
    r.run_for(0.4)
    clicks = [x for x in soc.audio_log[n0:] if x["bc"] == 640]
    assert clicks, [x["bc"] for x in soc.audio_log[n0:]]
    # sound off: the alarm stays silent
    gs = sym(r.elf, "g_set")
    n1 = len(soc.audio_log)
    r.mu.mem_write(gs + 11, bytes([0]))                          # g_set.sound = 0 (applied on the next settings change)
    r.mu.mem_write(sym(r.elf, "g_set") + 12, bytes([1]))         # alarm_en
    r.mu.mem_write(sym(r.elf, "g_set") + 14, struct.pack("<h", 40))
    r.run_for(1.2)
    assert r.probe("frames") > f0 + 20, "video stalled while audio ran"
    assert not [x for x in soc.audio_log[n1:] if x["bc"] == 16000], "alarm played although sound is off"
    r.mu.mem_write(gs + 11, bytes([1]))
    r.run_for(2.2)
    al = [x for x in soc.audio_log[n1:] if x["bc"] == 16000]
    assert len(al) >= 3, len(al)                                 # 500 ms chunks repeat while the alarm is active
    assert 1500 < zero_cross_hz(al[0]["pcm"][:3200]) < 2500
    nal = len(al)
    ap = sym(r.elf, "AS")
    r.mu.mem_write(ap + 12, bytes([1]))                          # Mute
    r.run_for(1.5)
    al2 = [x for x in soc.audio_log[n1:] if x["bc"] == 16000]
    assert len(al2) <= nal + 1, (nal, len(al2))
    assert all(x["cfg"] & 0x1F0000 == 0xC0000 for x in soc.audio_log), "audio must use the codec DRQ only"
    print("  chime 300 ms @16 kHz (cfg %#x, PLL %#x, FIFOC %#x, vol %d), click 20 ms, alarm 500 ms chunks x%d, muted, %d frames" % (
        a["cfg"], a["pll"], a["fifoc"], a["actl"] & 0x3F, nal, r.probe("frames") - f0))


def sw_armed(r):
    return r.soc.regs.get(0x01C20C00 + 0xB8, 0) & 1


def s7():
    print("[S7] Power button: boot hold ignored, 2.0 s hold (with 40 % of the frames lost) switches off, short press = sleep toggle")
    # a hold that started before the app (0..0.8 s) is exempt; a real hold later runs 3.0 .. 6.5 s with lost frames
    r = Run("S7", spl=True, status=0x04, hold_windows=[(0.0, 0.8), (3.0, 6.5)], hold_drop=0.4)
    r.run(lambda r: len([1 for t, c, d in r.soc.tx_log if c == 0x21 and d == b"\x00"]) >= 5 and sw_armed(r), cap_s=20)
    offs = [t for t, c, d in r.soc.tx_log if c == 0x21 and d == b"\x00"]
    assert len(offs) >= 5, offs                              # 3 x 0x21(00), then 2 more on the release / after 1 s
    first = offs[0] / HZ
    assert 4.9 <= first <= 5.5, first                        # 2.0 s after the hold began at 3.0 s
    print("  boot hold ignored; hold began at 3.0 s, first 0x21(00) at %.2f s, %d frames, WDT armed" % (first, len(offs)))
    # short press toggles the screen state (AS.sleeping is the first word of AS)
    r2 = Run("S7b", spl=True, status=0x04)
    r2.run(lambda r: r.probe("frames") >= 5 or r.soc.t > 30 * HZ, cap_s=60)
    asx = sym(r2.elf, "AS")
    sl = lambda: struct.unpack("<I", bytes(r2.mu.mem_read(asx, 4)))[0]
    assert sl() == 0
    r2.key(0x01, 0x40)
    r2.key(0x01, 0x40)                                      # the AT32 may send the short code twice per press: still one toggle
    r2.run_for(0.2)
    assert sl() == 1, "short Power press did not blank the screen"
    r2.key(0x10, 0x40)                                      # release
    r2.key(0x01, 0x40)                                      # a stray repeat right after the release (inside 400 ms): ignored
    r2.run_for(0.1)
    assert sl() == 1, "a repeated frame toggled the screen again"
    r2.run_for(0.6)                                         # released and 400 ms passed: the next press counts
    r2.key(0x01, 0x40)
    r2.run_for(0.3)
    assert sl() == 0
    r2.key(0x10, 0x40)
    r2.run_for(0.5)
    print("  short Power press: exactly one toggle per physical press (duplicated frames ignored), then on / off")


def s8():
    print("[S8] a single short-press frame arriving while the module init script / I2C waits are running is handled")
    r = Run("S8", spl=True, status=0x04)
    r.run(lambda r: len(r.soc.sensor.cmd_log) >= 3 and r.probe("script_done") == 0, cap_s=60)
    U = sym(r.elf, "U")
    scr = lambda: struct.unpack("<I", bytes(r.mu.mem_read(U, 4)))[0]
    assert scr() == 0                                       # live
    r.key(0x01, 0x04)                                       # MENU, one frame only
    r.run_for(0.4)
    assert r.probe("script_done") == 0, "the key must arrive during the script"
    assert scr() == 2, "short press lost while the script was running (screen %d)" % scr()
    print("  MENU short press during the init script opened the settings immediately")


def main():
    for f in ("m3.bin", "m3.elf"):
        assert os.path.exists(os.path.join(OUT, f)), f
    s1()
    s2()
    s3()
    s4()
    s5()
    s6()
    s7()
    s8()
    print("ALL M3 OFFLINE TESTS: PASS")


if __name__ == "__main__":
    main()
