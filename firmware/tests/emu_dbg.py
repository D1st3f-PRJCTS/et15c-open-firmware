#!/usr/bin/env python3
"""
Offline Unicorn (ARM926EJ-S) tests for the FEL debug monitor (out/dbg.bin, fw/dbg/).

Every run simulates a BROM FEL `exe 0x80100000`: SVC caller with known r4-r12 / SP / LR /
CPSR on an SRAM stack, return trap at LR. After each run the harness asserts:
  * returned to the caller's LR with r4-r12, SP and the CPSR control byte intact;
  * zero accesses to SPI0 (0x01C05000-0x01C05FFF), INTC and USB-OTG;
  * SRAM written only in the 40-byte push window below the caller SP;
  * DRAM written only in log / bss / stack (code and the parameter block untouched);
  * CCU written only in BUS_GATE2 / BUS_SOFT_RST2 and only bits 16 (TWI0) / 20 (UART0);
  * TWI0 / UART0 registers never touched while their gate is off or reset asserted;
  * Timer2 CTRL/INTV restored; PE5 never configured as an output unless a pinset asked;
  * the log decodes (dbg.py decode_log/format_log) without errors.

The peripheral model below is NOT hardware truth. Register semantics it relies on are the
ones cited in fw/dbg/mon.h / dbg_i2c.c (Linux pinctrl-suniv-f1c100s, i2c-mv64xxx,
ccu-suniv-f1c100s, xboot i2c-f1c100s, F1C200s manual via fw/AUDIT_TWI.md). The electrical
behaviour of the lines (pull-ups, clamps, rise times, the module) is a set of scenarios,
chosen to cover the hypotheses the monitor must tell apart.
"""
import importlib.util
import os
import re
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ
from unicorn.arm_const import (
    UC_CPU_ARM_926, UC_ARM_REG_R4, UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR,
    UC_ARM_REG_PC, UC_ARM_REG_CPSR,
)

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.abspath(os.path.join(HERE, ".."))
OUT_DIR = os.path.join(FW_DIR, "out")
DBG_DIR = os.path.join(FW_DIR, "dbg")


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


dbg = load_module("dbg_host", os.path.join(DBG_DIR, "dbg.py"))
emu_m2 = load_module("emu_m2", os.path.join(HERE, "emu_m2.py"))
XcoreSensorMock = emu_m2.XcoreSensorMock
make_frame = emu_m2.make_frame
parse_frames = emu_m2.parse_frames

US = 24                      # timer ticks per microsecond
BASE_STEP = 6                # 0.25 us per MMIO access while the CPU is "busy"
MAX_STEP = 24000             # fast-forward cap: 1 ms per access while spinning

PE = 0x01C20800 + 4 * 0x24
PE_CFG0, PE_CFG1, PE_DAT, PE_PULL0 = PE, PE + 4, PE + 0x10, PE + 0x1C
GATE2, RST2 = 0x01C20068, 0x01C202D0
TWI = 0x01C27000
UART0 = 0x01C25000


class Scenario:
    """Electrical / module behaviour.
    lines: 'pullup' (external pull-ups, rise_us), 'float' (no external pull-up), 'low'
           (held low externally), 'weak' (high only without the internal pull-down)
    module: 'on', 'off', or ('after_21', delay_ms) = powers up delay after 0x21(01)+PE4 pulse
    """

    def __init__(self, lines='pullup', module='on', rise_us=2.0, at32='normal',
                 iflg='w0', pe5_hz=25.0, status_byte=0x24, boot_reason=0x1998,
                 stretch_us=0.0, unplug_at_ms=None, key_at_ms=None, reason_usb=0x0108):
        self.lines, self.module, self.rise_us = lines, module, rise_us
        self.at32, self.iflg, self.pe5_hz = at32, iflg, pe5_hz
        self.status_byte, self.boot_reason, self.stretch_us = status_byte, boot_reason, stretch_us
        # USB model: while plugged (t < unplug_at_ms) S has bit 0x20 set and the boot reason
        # is reason_usb; module=('after_21_unplugged', ms) powers up only if unplugged at 0x21
        self.unplug_at_ms, self.key_at_ms, self.reason_usb = unplug_at_ms, key_at_ms, reason_usb


class I2CSlave:
    """Bit-level open-drain slave at 0x70 driven by bus edges (bit-bang path)."""

    def __init__(self, soc):
        self.soc = soc
        self.state = 'idle'
        self.sda_drive_low = False
        self.scl, self.sda = 1, 1
        self.bits = 0
        self.shift = 0
        self.rw = 0
        self.wbuf = bytearray()
        self.rbuf = bytearray()
        self.cur = 0
        self.acks = 0

    def on_bus(self, scl, sda):
        if not self.soc.module_on():
            self.state = 'idle'
            self.sda_drive_low = False
            self.scl, self.sda = scl, sda
            return
        pscl, psda = self.scl, self.sda
        self.scl, self.sda = scl, sda
        if pscl and scl and psda and not sda:          # START
            self.state, self.bits, self.shift = 'addr', 0, 0
            self.wbuf = bytearray()
            self.sda_drive_low = False
            return
        if pscl and scl and not psda and sda:          # STOP
            if self.state != 'idle' and self.rw == 0 and self.wbuf:
                reply = self.soc.sensor.handle_i2c_write(bytes(self.wbuf))
                if reply:
                    self.soc.sensor_rx = bytearray(reply)
            self.state = 'idle'
            self.sda_drive_low = False
            return
        if not pscl and scl:                           # rising edge: sample
            if self.state in ('addr', 'wdata'):
                self.shift = ((self.shift << 1) | sda) & 0xFF
                self.bits += 1
            elif self.state == 'rack':
                self.master_ack = (sda == 0)
        elif pscl and not scl:                         # falling edge: drive
            if self.state == 'addr' and self.bits == 8:
                if (self.shift >> 1) == 0x70:
                    self.rw = self.shift & 1
                    self.sda_drive_low = True
                    self.state = 'aack'
                    self.acks += 1
                else:
                    self.state = 'idle'
            elif self.state == 'aack':
                self.sda_drive_low = False
                if self.rw:
                    self.rbuf = self.soc.sensor_rx
                    self.load_byte()
                else:
                    self.state, self.bits, self.shift = 'wdata', 0, 0
            elif self.state == 'wdata' and self.bits == 8:
                self.wbuf.append(self.shift)
                self.sda_drive_low = True
                self.state = 'wack'
            elif self.state == 'wack':
                self.sda_drive_low = False
                self.state, self.bits, self.shift = 'wdata', 0, 0
            elif self.state == 'rdata':
                self.bits += 1
                if self.bits < 8:
                    self.sda_drive_low = not ((self.cur >> (7 - self.bits)) & 1)
                else:
                    self.sda_drive_low = False
                    self.state = 'rack'
            elif self.state == 'rack':
                if getattr(self, 'master_ack', False):
                    self.load_byte()
                else:
                    self.state = 'idle'
                    self.sda_drive_low = False

    def load_byte(self):
        self.cur = self.rbuf.pop(0) if self.rbuf else 0xFF
        self.bits = 0
        self.state = 'rdata'
        self.sda_drive_low = not ((self.cur >> 7) & 1)


class SoC:
    def __init__(self, sc):
        self.sc = sc
        self.t = 0
        self.step = BASE_STEP
        self.idle = 0
        self.violations = []
        self.spi0 = []
        self.regs = {
            0x01C20000: 0x90001000, 0x01C20028: 0x90041800, 0x01C20050: 0x00020000,
            0x01C20054: 0x00012110, GATE2: 0, RST2: 0,
            0x01C20C30: 0x5A5A0004, 0x01C20C34: 0x12345678,   # Timer2 left by "BROM"
        }
        for port in range(6):
            base = 0x01C20800 + port * 0x24
            for k in range(4):
                self.regs[base + 4 * k] = 0x77777777
        self.ccu_writes = []
        self.pe_cfg_writes = []
        self.tmr_start = None
        self.latch = {p: 0 for p in range(6)}
        self.t_release = {}
        self.pe4_hist = []
        # UART0 / AT32
        self.lcr = 0
        self.ier = 0
        self.tx = bytearray()
        self.rx = []             # (ready_tick, byte)
        self.replied = 0
        self.power_t = None      # tick at which the module powers up
        # TWI0
        self.sensor = XcoreSensorMock()
        self.sensor_rx = bytearray()
        self.slave = I2CSlave(self)
        self.tw = dict(cntr=0, stat=0xF8, data=0, ccr=0, efr=0, lcr=0x0A, pend=None,
                       intr=False, sta=False, stp=False, txn=None, wbuf=bytearray())
        self.twi_accesses = 0
        self.last_bus = (1, 1)

    # ---------------------------------------------------------------- time
    def tick(self, write):
        if write:
            self.idle = 0
            self.step = BASE_STEP
        else:
            self.idle += 1
            if self.idle > 16 and self.idle % 8 == 0:
                self.step = min(self.step * 2, MAX_STEP)
        self.t += self.step

    def module_on(self):
        m = self.sc.module
        if m == 'on':
            return True
        if m == 'off':
            return False
        return self.power_t is not None and self.t >= self.power_t

    # ---------------------------------------------------------------- pins
    def cfg(self, port, pin):
        base = 0x01C20800 + port * 0x24
        return (self.regs[base + (pin >> 3) * 4] >> ((pin & 7) * 4)) & 0xF

    def pull(self, port, pin):
        base = 0x01C20800 + port * 0x24
        return (self.regs.get(base + 0x1C + (pin >> 4) * 4, 0) >> ((pin & 15) * 2)) & 3

    def soc_drives_low(self, pin):
        c = self.cfg(4, pin)
        if c == 1:
            return not ((self.latch[4] >> pin) & 1)
        if c == 3 and pin in (11, 12):
            l = self.tw['lcr']
            if pin == 11 and (l & 4) and not (l & 8):
                return True
            if pin == 12 and (l & 1) and not (l & 2):
                return True
        return False

    def bus_line(self, pin):
        """Settled level of an I2C line (11 SCL / 12 SDA) seen by everyone."""
        if self.sc.lines == 'low':
            return 0
        if self.soc_drives_low(pin):
            return 0
        if pin == 12 and self.slave.sda_drive_low and self.module_on():
            return 0
        if self.sc.lines == 'float' and self.pull(4, pin) != 1:
            return 0
        if self.sc.lines == 'weak' and self.pull(4, pin) == 2:
            return 0
        return 1

    def pad(self, pin):
        """Level the PE_DAT register returns for one PE pin."""
        c = self.cfg(4, pin)
        if c == 1:
            return (self.latch[4] >> pin) & 1
        if c not in (0, 3):
            return 0
        if pin in (11, 12):
            lvl = self.bus_line(pin)
            if lvl and self.sc.lines == 'pullup':
                rel = self.t_release.get(pin)
                if rel is not None and self.t - rel < self.sc.rise_us * US:
                    return 0
            if lvl and self.sc.lines == 'float' and self.pull(4, pin) == 1:
                rel = self.t_release.get(pin)
                if rel is not None and self.t - rel < 30 * US:      # internal pull: slow
                    return 0
            return lvl
        if pin == 5:
            if self.module_on() and self.sc.pe5_hz:
                half = int(24e6 / self.sc.pe5_hz / 2)
                return (self.t // half) & 1
            return 0
        return {1: 1, 2: 0}.get(self.pull(4, pin), 0)

    def pe_dat(self):
        v = 0
        for p in range(13):
            v |= self.pad(p) << p
        return v

    def bus_changed(self):
        scl, sda = self.bus_line(11), self.bus_line(12)
        if (scl, sda) != self.last_bus:
            # SCL first so a simultaneous change is seen as a clock edge, not START/STOP
            if scl != self.last_bus[0]:
                self.slave.on_bus(scl, self.last_bus[1])
            self.slave.on_bus(scl, sda)
            # the slave may have changed SDA itself (on an SCL falling edge): that is not a
            # master edge, so fold it into the reference state right away
            sda2 = self.bus_line(12)
            self.slave.sda = sda2
            self.last_bus = (scl, sda2)

    def pe_write(self, a, val):
        old_low = {p: self.soc_drives_low(p) for p in (11, 12)}
        if a == PE_DAT:
            self.latch[4] = val
            if (val >> 4) & 1 != (self.pe4_hist[-1][1] if self.pe4_hist else None) and \
                    self.cfg(4, 4) == 1:
                self.pe4_hist.append((self.t, (val >> 4) & 1, self.pull(4, 4)))
        else:
            self.regs[a] = val
            if a in (PE_CFG0, PE_CFG1):
                self.pe_cfg_writes.append((a, val))
                if a == PE_CFG0 and ((val >> 16) & 0xF) == 1:
                    self.pe4_hist.append((self.t, (self.latch[4] >> 4) & 1, self.pull(4, 4)))
        for p in (11, 12):
            if old_low[p] and not self.soc_drives_low(p):
                self.t_release[p] = self.t
        self.bus_changed()
        self.check_power_trigger()

    def usb_plugged(self):
        u = self.sc.unplug_at_ms
        return u is not None and self.t < u * 24000

    def check_power_trigger(self):
        m = self.sc.module
        if isinstance(m, tuple) and m[0] == 'after_21_unplugged' and self.usb_plugged():
            return
        if isinstance(m, tuple) and self.power_t is None:
            frames = parse_frames(bytes(self.tx))
            if (0x21, b"\x01") in frames and len(self.pe4_hist) >= 2 and \
                    self.pe4_hist[-1][1] == 1 and any(h[1] == 0 for h in self.pe4_hist):
                self.power_t = self.t + m[1] * 24000

    # ---------------------------------------------------------------- UART0 / AT32
    def at32_rx(self):
        if self.sc.at32 == 'silent':
            return
        frames = parse_frames(bytes(self.tx))
        for cmd, data in frames[self.replied:]:
            self.replied += 1
            delay = 2 * 24000
            if cmd == 0x16:
                rep = make_frame(0x06, b"\x00\xC8")
            elif cmd == 0x12:
                S = self.sc.status_byte | (0x20 if self.usb_plugged() else 0)
                if self.sc.unplug_at_ms is not None and not self.usb_plugged():
                    S &= ~0x20
                rep = make_frame(0x02, bytes([S]))
            elif cmd == 0x14:
                rep = make_frame(0x04, bytes(range(0xA0, 0xAC)))
            elif cmd == 0x26:
                rep = make_frame(0x26, bytes(range(0x30, 0x40)))
                rep += make_frame(0x23, struct.pack(">H", self.sc.reason_usb
                                                    if self.usb_plugged() else self.sc.boot_reason))
            else:
                continue
            self.at32_emit(rep, self.t + delay)

    def at32_emit(self, frame, not_before):
        """The AT32 has one UART TX: frames never interleave (115200 baud: 2083 ticks/byte)."""
        base = max(getattr(self, "tx_tail", 0), not_before)
        for i, b in enumerate(frame):
            self.rx.append((base + i * 2083, b))
        self.tx_tail = base + len(frame) * 2083

    def at32_keys(self):
        k = self.sc.key_at_ms
        if k is None:
            return
        if not hasattr(self, "key_next"):
            self.key_next, self.keys_left = k * 24000, 300   # Power held: 0x0640 every 10 ms
        while self.keys_left and self.key_next <= self.t:
            self.at32_emit(make_frame(0x01, b"\x06\x40"), self.key_next)
            self.key_next += 240000
            self.keys_left -= 1

    def uart_r(self, o):
        self.at32_keys()
        ready = [r for r in self.rx if r[0] <= self.t]
        if o == 0x00:
            if self.lcr & 0x80:
                return 0
            if ready:
                first = min(ready, key=lambda r: r[0])
                self.rx.remove(first)
                self.idle, self.step = 0, BASE_STEP     # consuming data is not spinning
                return first[1]
            return 0
        if o == 0x14:
            return 0x60 | (1 if ready else 0)
        if o == 0x7C:
            return 0x06
        if o == 0x0C:
            return self.lcr
        return 0

    def uart_w(self, o, v):
        if o == 0x0C:
            self.lcr = v
        elif o == 0x00 and not (self.lcr & 0x80):
            self.tx.append(v & 0xFF)
            self.at32_rx()
            self.check_power_trigger()

    # ---------------------------------------------------------------- TWI0
    def twi_bus_free(self):
        if self.cfg(4, 11) != 3 or self.cfg(4, 12) != 3:
            return False
        return self.bus_line(11) == 1 and self.bus_line(12) == 1

    def twi_update(self):
        tw = self.tw
        if tw['pend'] and self.t >= tw['pend'][1]:
            kind = tw['pend'][0]
            tw['pend'] = None
            if kind == 'start':
                tw['sta'] = False
                tw['stat'] = 0x10 if tw['txn'] else 0x08
                tw['txn'] = 'start'
                tw['intr'] = True
            elif kind == 'stop':
                tw['stp'] = False
                if tw['txn'] == 'w' and tw['wbuf']:
                    reply = self.sensor.handle_i2c_write(bytes(tw['wbuf']))
                    if reply:
                        self.sensor_rx = bytearray(reply)
                tw['txn'] = None
                tw['wbuf'] = bytearray()
                tw['stat'] = 0xF8
            elif kind == 'advance':
                self.twi_advance()

    def twi_advance(self):
        tw = self.tw
        st = tw['stat']
        on = self.module_on()
        if st in (0x08, 0x10):
            addr, rw = tw['data'] >> 1, tw['data'] & 1
            ack = on and addr == 0x70
            tw['txn'] = 'r' if rw else 'w'
            tw['wbuf'] = bytearray()
            tw['stat'] = (0x40 if ack else 0x48) if rw else (0x18 if ack else 0x20)
        elif st in (0x18, 0x28):
            tw['wbuf'].append(tw['data'])
            tw['stat'] = 0x28
        elif st in (0x40, 0x50):
            tw['data'] = self.sensor_rx.pop(0) if self.sensor_rx else 0xFF
            tw['stat'] = 0x50 if (tw['cntr'] & 4) else 0x58
        else:
            return
        tw['intr'] = True

    def twi_r(self, o):
        tw = self.tw
        self.twi_update()
        if o == 0x08:
            return tw['data']
        if o == 0x0C:
            return (tw['cntr'] & ~0x38) | (0x08 if tw['intr'] else 0) | \
                (0x10 if tw['stp'] else 0) | (0x20 if tw['sta'] else 0)
        if o == 0x10:
            return tw['stat']
        if o == 0x14:
            return tw['ccr']
        if o == 0x18:
            return 0
        if o == 0x1C:
            return tw['efr']
        if o == 0x20:
            scl = self.bus_line(11) if self.cfg(4, 11) == 3 else 0
            sda = self.bus_line(12) if self.cfg(4, 12) == 3 else 0
            return (tw['lcr'] & 0xF) | (sda << 4) | (scl << 5)
        return 0

    def twi_w(self, o, v):
        tw = self.tw
        self.twi_update()
        if o == 0x08:
            tw['data'] = v & 0xFF
        elif o == 0x14:
            tw['ccr'] = v
        elif o == 0x1C:
            tw['efr'] = v
        elif o == 0x18:
            if v & 1:
                tw.update(cntr=0, stat=0xF8, pend=None, intr=False, sta=False, stp=False,
                          txn=None, wbuf=bytearray())
        elif o == 0x20:
            tw['lcr'] = v & 0xF
            self.bus_changed()
        elif o == 0x0C:
            clear = (not (v & 8)) if self.sc.iflg == 'w0' else bool(v & 8)
            tw['cntr'] = v & ~0x38
            if v & 0x20 and not tw['sta']:
                tw['sta'] = True
                if self.twi_bus_free():
                    tw['pend'] = ('start', self.t + 5 * US)
            if v & 0x10 and not tw['stp']:
                tw['stp'] = True
                if tw['sta'] and not self.twi_bus_free():
                    pass                                    # queued behind a stuck START
                else:
                    tw['pend'] = ('stop', self.t + 5 * US)
                    tw['intr'] = False
            if tw['intr'] and clear and not (v & 0x30):
                tw['intr'] = False
                tw['pend'] = ('advance', self.t + 25 * US)

    # ---------------------------------------------------------------- dispatch
    def gated(self, bit):
        return not ((self.regs[GATE2] >> bit) & 1 and (self.regs[RST2] >> bit) & 1)

    def mmio_r(self, uc, off, size, base):
        a = base + off
        self.tick(False)
        if 0x01C05000 <= a < 0x01C06000:
            self.spi0.append(("R", a))
            return 0
        if a == 0x01C20C38:
            if self.tmr_start is None:
                return self.regs.get(0x01C20C34, 0)
            return (self.regs[0x01C20C34] - (self.t - self.tmr_start)) & 0xFFFFFFFF
        if a == 0x01C20C30:
            return self.regs.get(a, 0) & ~2
        if a in (0x01C20000, 0x01C20010, 0x01C20020, 0x01C20028):
            return self.regs.get(a, 0) | (1 << 28)                 # PLL LOCK
        if a == PE_DAT:
            return self.pe_dat()
        if 0x01C20800 <= a < 0x01C208D8 and (a - 0x01C20800) % 0x24 == 0x10:
            return self.latch[(a - 0x01C20800) // 0x24]
        if UART0 <= a < UART0 + 0x400:
            if self.gated(20):
                self.violations.append("UART0 read while gated @%08x" % a)
            return self.uart_r(a - UART0)
        if TWI <= a < TWI + 0x400:
            self.twi_accesses += 1
            if self.gated(16):
                self.violations.append("TWI0 read while gated @%08x" % a)
            return self.twi_r(a - TWI)
        if 0x01C20400 <= a < 0x01C20800 or 0x01C13000 <= a < 0x01C14000:
            self.violations.append("INTC/USB read @%08x" % a)
        return self.regs.get(a, 0)

    def mmio_w(self, uc, off, size, val, base):
        a = base + off
        self.tick(True)
        if 0x01C05000 <= a < 0x01C06000:
            self.spi0.append(("W", a))
            return
        if 0x01C20400 <= a < 0x01C20800 or 0x01C13000 <= a < 0x01C14000:
            self.violations.append("INTC/USB write @%08x" % a)
        if 0x01C20000 <= a < 0x01C20400:
            old = self.regs.get(a, 0)
            if a not in (GATE2, RST2) or ((old ^ val) & ~((1 << 16) | (1 << 20))):
                self.violations.append("CCU write @%08x %08x->%08x" % (a, old, val))
            self.ccu_writes.append((a, val))
            self.regs[a] = val
            return
        if a == 0x01C20C30:
            if val & 1:
                self.tmr_start = self.t
            elif self.tmr_start is not None:
                self.tmr_start = None
            self.regs[a] = val
            return
        if PE <= a < PE + 0x24:
            self.pe_write(a, val)
            return
        if 0x01C20800 <= a < 0x01C208D8 and (a - 0x01C20800) % 0x24 == 0x10:
            self.latch[(a - 0x01C20800) // 0x24] = val
            return
        if UART0 <= a < UART0 + 0x400:
            if self.gated(20) and (a - UART0) not in ():
                self.violations.append("UART0 write while gated @%08x" % a)
            self.uart_w(a - UART0, val)
            return
        if TWI <= a < TWI + 0x400:
            self.twi_accesses += 1
            if self.gated(16):
                self.violations.append("TWI0 write while gated @%08x" % a)
            self.twi_w(a - TWI, val)
            return
        self.regs[a] = val


# ==================================================================== harness
CALLER_SP = 0x6F00
CALLER_LR = 0x7000
CALLER_REGS = {r: 0xC0DE0000 + i for i, r in enumerate(range(UC_ARM_REG_R4, UC_ARM_REG_R12 + 1))}


def bss_range():
    nm = {}
    lst = os.path.join(OUT_DIR, "dbg.elf")
    import subprocess
    tc = "/home/d1st3f/et15c/dev/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin/"
    out = subprocess.run([tc + "arm-none-eabi-nm", lst], stdout=subprocess.PIPE).stdout.decode()
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3:
            nm[p[2]] = int(p[0], 16)
    return nm["__bss_start"], nm["__bss_end"]


BSS = None
IMAGE = None


SEEN_TYPES = set()       # record types seen in any run_payload log (host-side coverage test)


def run_payload(sc, params_bytes, cpsr=0x000001D3, soc=None, max_insns=400_000_000,
                sp=CALLER_SP, lr=CALLER_LR, log_max=None, mu=None):
    """One simulated `sunxi-fel exe 0x80100000`. Returns (soc, log_bytes, decoded Log, ...).
    sp / lr: caller SP and LR (entry variations); log_max: the log_max the host asked for
    (writes at or beyond LOG+log_max are illegal); mu: reuse an existing emulator instance
    (same DRAM image, no re-upload; the previous run's bss / stack / log are left in place)."""
    global BSS, IMAGE
    if IMAGE is None:
        IMAGE = open(os.path.join(OUT_DIR, "dbg.bin"), "rb").read()
        BSS = bss_range()
    soc = soc or SoC(sc)
    fresh = mu is None
    if fresh:
        mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        mu.ctl_set_cpu_model(UC_CPU_ARM_926)
        mu.mem_map(0x00000000, 0x10000)
        mu.mem_map(0x80000000, 0x02000000)
        mu.mmio_map(0x01C00000, 0x40000,
                    lambda uc, off, size, b: uc._soc.mmio_r(uc, off, size, b), 0x01C00000,
                    lambda uc, off, size, val, b: uc._soc.mmio_w(uc, off, size, val, b),
                    0x01C00000)
        mu.mem_write(dbg.DBG_CODE_BASE, IMAGE)
        mu.mem_write(dbg.DBG_LOG_ADDR, b"\xEE" * 0x40)
    mu._soc = soc            # MMIO callbacks dispatch through this, so a reused mu can get a new SoC
    mu.mem_write(lr, struct.pack("<I", 0xEAFFFFFE))
    mu.mem_write(dbg.DBG_PARAM_ADDR, params_bytes)
    soc.mu = mu
    lim = dbg.DBG_LOG_MAX if not log_max or log_max < 0x1000 or log_max > dbg.DBG_LOG_MAX \
        else log_max
    bad = []

    def on_w(uc, acc, addr, size, val, ud):
        if addr < 0x10000:
            if not (sp - 40 <= addr < sp):
                bad.append("SRAM write @%08x" % addr)
        elif 0x80000000 <= addr < 0x82000000:
            ok = (dbg.DBG_LOG_ADDR <= addr < dbg.DBG_LOG_ADDR + lim) or \
                 (BSS[0] <= addr < BSS[1]) or \
                 (dbg.DBG_STACK_TOP - 0x10000 <= addr < dbg.DBG_STACK_TOP)
            if not ok:
                bad.append("DRAM write @%08x" % addr)
    hk = mu.hook_add(UC_HOOK_MEM_WRITE, on_w)
    for r, v in CALLER_REGS.items():
        mu.reg_write(r, v)
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.reg_write(UC_ARM_REG_LR, lr)
    mu.reg_write(UC_ARM_REG_CPSR, cpsr)
    tmr_before = (soc.regs[0x01C20C30], soc.regs[0x01C20C34])
    mu.emu_start(dbg.DBG_CODE_BASE, lr, count=max_insns)
    mu.hook_del(hk)

    pc = mu.reg_read(UC_ARM_REG_PC)
    assert pc == lr, "did not return to the caller (pc=%08x)" % pc
    for r, v in CALLER_REGS.items():
        assert mu.reg_read(r) == v, "callee-saved register %d clobbered" % r
    assert mu.reg_read(UC_ARM_REG_SP) == sp, "SP not restored"
    assert (mu.reg_read(UC_ARM_REG_CPSR) & 0xFF) == (cpsr & 0xFF), \
        "CPSR control byte %02x != %02x" % (mu.reg_read(UC_ARM_REG_CPSR) & 0xFF, cpsr & 0xFF)
    assert not soc.spi0, "SPI0 accessed: %s" % soc.spi0[:4]
    assert not bad, "illegal writes: %s" % bad[:4]
    assert not soc.violations, "violations: %s" % soc.violations[:4]
    assert (soc.regs[0x01C20C30], soc.regs[0x01C20C34]) == tmr_before, "Timer2 not restored"
    assert bytes(mu.mem_read(dbg.DBG_CODE_BASE, len(IMAGE))) == IMAGE
    assert bytes(mu.mem_read(dbg.DBG_PARAM_ADDR, len(params_bytes))) == params_bytes
    hdr = struct.unpack("<16I", mu.mem_read(dbg.DBG_LOG_ADDR, 64))
    used = hdr[4]
    assert 0x40 <= used <= lim, "log used %#x beyond log_max %#x" % (used, lim)
    raw = bytes(mu.mem_read(dbg.DBG_LOG_ADDR, used))
    log = dbg.decode_log(raw)
    assert not log.errors, log.errors
    assert log.hdr["entry_sp"] == sp and log.hdr["entry_lr"] == lr
    SEEN_TYPES.update(r.type for r in log.recs)
    assert log.hdr["entry_cpsr"] & 0xFF == cpsr & 0xFF
    text, facts = dbg.format_log(log, "emu")
    return soc, raw, log, text, facts


def P(*ops, budget=5000, tl=True):
    p = dbg.Params(seq=7, budget_ms=budget, tl_auto=tl)
    for o in ops:
        if callable(o):
            o(p)
        else:
            p.op(*o)
    return p.pack()


def recs(log, typ):
    return [r for r in log.recs if r.type == typ]


def op_results(log):
    return [struct.unpack_from("<i", r.data, 8)[0] for r in recs(log, dbg.R_OP_END)]


# ==================================================================== tests
def test_constants():
    h = open(os.path.join(DBG_DIR, "dbg.h")).read()
    defs = {m.group(1): int(m.group(2), 0) for m in
            re.finditer(r"#define\s+(\w+)\s+\(?(0x[0-9A-Fa-f]+|\d+)u?\)?", h)}
    for name in ("DBG_CODE_BASE", "DBG_PARAM_ADDR", "DBG_LOG_ADDR", "DBG_LOG_MAX", "DBG_STACK_TOP",
                 "DBG_PARAM_MAGIC", "DBG_LOG_MAGIC", "DBG_IMAGE_MAGIC", "DBG_VERSION",
                 "DBG_MAX_OPS", "DBG_OP_ARGS", "DBG_DATA_SIZE", "DBG_BUDGET_MAX",
                 "OP_NOP", "OP_SNAPSHOT", "OP_AT32", "OP_LINES", "OP_TWI", "OP_BB", "OP_WATCH",
                 "OP_DELAY", "OP_PINSET", "OP_TWI_RETRY", "OP_UNPLUG", "R_UNPLUG", "R_TL",
                 "R_TLCHG", "R_TWI_TRY",
                 "R_WATCH", "R_XFER", "R_BB_SCAN", "ST_OK", "ST_BAD_PARAMS", "ST_BUDGET",
                 "PF_TL_AUTO"):
        assert getattr(dbg, name) == defs[name], "%s: dbg.py %r != dbg.h %r" % (
            name, getattr(dbg, name), defs[name])
    assert len(dbg.Params().pack()) == dbg.PARAM_LEN == 0x620
    img = open(os.path.join(OUT_DIR, "dbg.bin"), "rb").read()
    assert struct.unpack_from("<I", img, 4)[0] == dbg.DBG_IMAGE_MAGIC
    lst = open(os.path.join(OUT_DIR, "dbg.lst")).read()
    assert not re.search(r"\tmcrr?2?\s", lst), "CP15 write (mcr) in the monitor"
    assert len(re.findall(r"\tmsr\s", lst)) == 2, "unexpected CPSR writes"
    assert "01c050" not in lst.lower()
    print("  constants dbg.h == dbg.py, image magic, no mcr, 2x msr cpsr_c, no SPI0 literal: OK")


def test_ping():
    for cpsr in (0x1D3, 0x153, 0x60000013):
        soc, raw, log, text, f = run_payload(Scenario(), P((dbg.OP_NOP,)), cpsr=cpsr)
        assert log.hdr["status"] == dbg.ST_OK and log.hdr["ops_done"] == 1
        assert log.hdr["flags"] & dbg.HF_TIMER_OK
        assert log.hdr["apb_hz"] == 102000000, log.hdr["apb_hz"]
        assert not soc.ccu_writes and soc.twi_accesses == 0 and not soc.tx
    print("  ping: returns with r4-r12/SP/CPSR intact (3 entry CPSRs), no side effects: OK")


def test_bad_params():
    bad = bytearray(P((dbg.OP_NOP,)))
    bad[0] ^= 0xFF
    soc, raw, log, text, f = run_payload(Scenario(), bytes(bad))
    assert log.hdr["status"] == dbg.ST_BAD_PARAMS and not log.recs
    soc, raw, log, text, f = run_payload(Scenario(), P((0x55,)))
    assert op_results(log) == [-1]
    print("  bad magic -> BAD_PARAMS, unknown op -> BAD_ARGS, both return cleanly: OK")


def test_snapshot():
    soc, raw, log, text, f = run_payload(Scenario(), P((dbg.OP_SNAPSHOT, 0)))
    blocks = {struct.unpack_from("<I", r.data)[0] for r in recs(log, dbg.R_REGBLK)}
    assert 0x01C20800 in blocks and 0x01C20000 in blocks and 0x01C20A00 in blocks
    assert 0x01C27000 not in blocks and soc.twi_accesses == 0
    assert any(struct.unpack_from("<I", r.data)[0] == 0x01C27000 for r in recs(log, dbg.R_SKIP))
    assert "port E" in text and "PE11=off" in text
    print("  snapshot: CCU/PIO/EINT dumped, gated TWI0/UART0 skipped: OK")


def test_at32_stock():
    sc = Scenario()
    soc, raw, log, text, f = run_payload(sc, P((dbg.OP_AT32, *dbg.at32_args(
        **dbg.AT32_PRESETS["stock"])), budget=8000))
    frames = parse_frames(bytes(soc.tx))
    assert frames == [(0x16, b"\x00"), (0x12, b"\x00"), (0x14, b"\x00"),
                      (0x26, bytes(range(1, 16)) + b"\x00"), (0x25, b"\x01"), (0x21, b"\x01")], \
        frames
    assert bytes(soc.tx).find(bytes.fromhex("AA5526100102030405060708090A0B0C0D0E0F0000AE")) >= 0
    assert (0x21, b"\x00") not in frames
    lv = [h[1] for h in soc.pe4_hist]
    assert lv[0] == 1 and lv[-1] == 1 and 0 in lv, soc.pe4_hist
    assert soc.pe4_hist[0][2] == 1, "PE4 must start with pull-up (bl:0x80000CC0)"
    assert soc.pe4_hist[-1][2] == 0, "stock launch removes the PE4 pull-up (bl:0x80000A20)"
    assert f.boot_reason == [0x1998] and f.status_bytes == [0x24]
    assert "CHARGING/USB (S&0x20)=1" in text and "0x1998 = normal" in text
    assert soc.cfg(3, 0) == 1 and (soc.latch[3] & 1) == 1, "PD0 = 1 output"
    assert soc.cfg(4, 3) == 0, "PE3 input"
    print("  AT32 stock: exact frames (0x26 = 01..0F 00, one 0x21(01)), PE4 pull-up -> "
          "no pull pulse, 0x23=0x1998 and S&0x20 decoded, PD0/PE3: OK")


def test_at32_silent():
    sc = Scenario(at32='silent')
    soc, raw, log, text, f = run_payload(sc, P((dbg.OP_AT32, *dbg.at32_args(
        steps=("16", "12"), pe4="none")), budget=3000))
    frames = parse_frames(bytes(soc.tx))
    assert frames.count((0x16, b"\x00")) == 5 and frames.count((0x12, b"\x00")) == 5
    assert sorted(set(f.at32_timeouts)) == [0x12, 0x16]
    assert not soc.pe4_hist
    print("  AT32 silent: 5 tries x 100 ms each, timeouts logged, PE4 untouched: OK")


def test_lines():
    out = {}
    for name in ('pullup', 'float', 'low', 'weak'):
        sc = Scenario(lines=name, module='off')
        p = dbg.Params(seq=1)
        dbg.lines_op(p, ["PE11", "PE12", "PE5"], ["PE11", "PE12"])
        soc, raw, log, text, f = run_payload(sc, p.pack())
        st = {x[1]: x[2:] for x in f.lines}
        rise = {(x[1], x[2]): x for x in f.rise}
        out[name] = (st, rise)
        assert soc.cfg(4, 11) == 7 and soc.cfg(4, 12) == 7, "pins not restored"
        assert all(not (((v >> 20) & 0xF) == 1) for a, v in soc.pe_cfg_writes if a == PE_CFG0), \
            "PE5 driven"
    assert out['pullup'][0]['PE11'] == (1, 1, 1)
    assert out['float'][0]['PE11'] == (0, 1, 0)
    assert out['low'][0]['PE12'] == (0, 0, 0)
    assert out['weak'][0]['PE11'] == (1, 1, 0)
    r = out['pullup'][1][('PE11', 0)]
    assert r[3] == 0 and r[4] is not None and r[4] < 20, r
    assert out['float'][1][('PE11', 0)][4] is None, "floating line must never rise without pull"
    assert out['low'][1][('PE12', 1)][4] is None
    print("  lines: pull-up / floating / held-low / weak-pull-up told apart, rise time, "
          "restore, PE5 never driven: OK")


def test_watch():
    sc = Scenario(module='on', pe5_hz=25.0)
    soc, raw, log, text, f = run_payload(sc, P((dbg.OP_WATCH, 1000, 0, 1 << 5, 0, 64)))
    lab, mask, per, d0, d1 = f.watch[0]
    edges = per[5][1] + per[5][2]
    assert 45 <= edges <= 55, edges
    assert soc.cfg(4, 5) == 0
    soc, raw, log, text, f = run_payload(Scenario(module='off'), P((dbg.OP_WATCH, 300, 0, 1 << 5)))
    assert f.watch[0][2][5][1] == 0
    print("  watch PE5: ~50 edges/s at 25 Hz when running, 0 when off, pin left input: OK")


def twi_op(flags, **kw):
    return (dbg.OP_TWI, flags, kw.get("hz", 100000), 0x70, kw.get("rng", 0), 0, 0,
            dbg.twi_pinarg())


def test_twi_healthy():
    for iflg in ("w0", "w1"):
        sc = Scenario(iflg=iflg)
        fl = dbg.TWI_F_LCR_TEST | dbg.TWI_F_PROBE | dbg.TWI_F_SCAN | \
            (dbg.TWI_F_IFLG_W1 if iflg == "w1" else 0)
        soc, raw, log, text, f = run_payload(sc, P(twi_op(fl)))
        x = [r for r in f.xfers]
        assert x and x[0][4] == 0, x
        scan = recs(log, dbg.R_TWI_SCAN)[0].data
        acked = [0x08 + i for i in range((len(scan) - 4) // 2) if scan[5 + 2 * i] == 0x18]
        assert acked == [0x70], acked
        lcr = {s: v for _, s, v in f.lcr}
        assert (lcr[0x10] >> 4) & 3 == 3 and (lcr[0x11] >> 4) & 3 == 2 and \
            (lcr[0x13] >> 4) & 3 == 1, lcr
        assert soc.cfg(4, 11) == 7, "pins restored"
    print("  TWI healthy: LCR loopback, probe ACK, scan finds only 0x70 (IFLG w0 and w1): OK")


def test_twi_bus_low():
    sc = Scenario(lines='low')
    soc, raw, log, text, f = run_payload(sc, P(twi_op(dbg.TWI_F_LCR_TEST | dbg.TWI_F_PROBE |
                                                      dbg.TWI_F_SCAN)))
    assert f.xfers[0][4] == 5, f.xfers   # START_FAIL
    scan = recs(log, dbg.R_TWI_SCAN)[0].data
    tried = [scan[4 + 2 * i] for i in range((len(scan) - 4) // 2)]
    assert tried[:3] == [0xEE] * 3 and set(tried[3:]) == {0xFF}, tried[:6]
    steps = [struct.unpack_from("<I", r.data)[0] for r in recs(log, dbg.R_TWI_STEP)]
    assert 0x24 in steps, "no soft-reset abort after START timeout"
    lcr = {s: v for _, s, v in f.lcr}
    assert (lcr[0x10] >> 4) & 3 == 0
    assert "lines held low externally" in dbg.diagnose(f)
    print("  TWI bus held low: M_STA stuck -> SRST abort, scan stops after 3, LCR sees 0/0: OK")


def test_bb():
    sc = Scenario()
    soc, raw, log, text, f = run_payload(sc, P((dbg.OP_BB, dbg.BB_F_RECOVER | dbg.BB_F_SCAN,
                                                10, 2000, 0, 0, 0, 0)))
    lab, counts, acks = f.bb_scan[0]
    assert acks == [0x70] and counts.get(1) == 0x77 - 0x08, (counts, acks)
    sc = Scenario(lines='low')
    soc, raw, log, text, f = run_payload(sc, P((dbg.OP_BB, dbg.BB_F_SCAN, 10, 500, 0, 0, 0, 0)))
    lab, counts, acks = f.bb_scan[0]
    assert not acks and sum(counts.values()) == counts.get(3, 0) + counts.get(4, 0), counts
    assert "bus held low" in dbg.diagnose(f) or "SCL held low" in dbg.diagnose(f)
    sc = Scenario(module='off')
    soc, raw, log, text, f = run_payload(sc, P((dbg.OP_BB, dbg.BB_F_SCAN, 10, 500, 0, 0, 0, 0)))
    assert "nobody ACKs" in dbg.diagnose(f)
    print("  bit-bang: only 0x70 ACKs on a healthy bus; held-low bus -> BUS_BUSY/SCL stuck "
          "(no fake ACKs); unpowered module -> all NACK: OK")


def sensor_id(engine):
    sc = Scenario()
    soc = SoC(sc)
    frame = dbg.sensor_frame(0x74, 0x20, 1, b"\x00")
    assert frame.hex() == "aaf005367420010 0cbff".replace(" ", "")

    class A:
        half_us, stretch_us, recover, scan, pull, keep_pins = 10, 2000, False, False, "up", False
        scl, sda = "PE11", "PE12"
        hz, addr, iflg, start, no_stop_init, no_abort, skip_init, func = \
            100000, 0x70, "w0", "rmw", False, False, False, 3
    a = A()
    p = dbg.Params(seq=1)
    dbg.xfer_op(p, engine, [('W', 0x70, frame), ('D', 20), ('W', 0x70, b"\xBB"),
                            ('R', 0x70, 2)], a)
    soc, raw, log, text, f = run_payload(sc, p.pack(), soc=soc)
    rb = dbg.last_read(log)
    n = rb[0] << 8 | rb[1]
    assert n > 4, rb
    p = dbg.Params(seq=2)
    dbg.xfer_op(p, engine, [('W', 0x70, b"\xCC"), ('R', 0x70, n)], a)
    soc, raw, log, text, f = run_payload(sc, p.pack(), soc=soc)
    rb = dbg.last_read(log)
    assert rb[0] == 0xF0 and b"IRAY-MINI256-M2" in rb, rb
    assert soc.sensor.cmd_log[0][:3] == (0x74, 0x20, 1)
    return rb


def test_sensor_id():
    for eng in ("bb", "twi"):
        rb = sensor_id(eng)
    print("  74/20 R over bit-bang and hardware TWI: AA-frame, BB length, CC read -> ID: OK")


def test_stock_then_retry():
    sc = Scenario(lines='pullup', module=('after_21', 1500))
    soc = SoC(sc)
    p = P((dbg.OP_AT32, *dbg.at32_args(**dbg.AT32_PRESETS["stock"])), budget=8000)
    soc, raw, log, text, f = run_payload(sc, p, soc=soc)
    assert soc.power_t is not None
    attempts = []
    for k in range(4):
        fl = dbg.TWI_F_KEEP_PINS | (dbg.TWI_F_SKIP_INIT if k else 0)
        p = P((dbg.OP_TWI_RETRY, fl, 100000, 0x70, 500, 8, 0, dbg.twi_pinarg()), budget=6000)
        soc, raw, log, text, f = run_payload(sc, p, soc=soc)
        attempts += f.retry
        if any(r[4] == 0x18 for r in f.retry):
            break
    ok = [r for r in attempts if r[4] == 0x18]
    assert ok and len(attempts) >= 3, attempts
    assert all(r[4] == 0x20 for r in attempts[:-1])
    print("  stock handshake -> module powers up 1.5 s later -> late TWI retry ACKs after "
          "%d attempts: OK" % len(attempts))


def test_budget_and_delay():
    soc, raw, log, text, f = run_payload(Scenario(), P((dbg.OP_DELAY, 9000), budget=1000))
    assert op_results(log) == [-2] and log.hdr["status"] == dbg.ST_BUDGET
    soc, raw, log, text, f = run_payload(Scenario(), P((dbg.OP_DELAY, 200), (dbg.OP_NOP,)))
    # >= requested; the upper bound is loose because the emulated clock fast-forwards in
    # steps of up to 1 ms while the CPU spins (see SoC.tick)
    assert op_results(log) == [0, 0] and 200000 <= log.hdr["elapsed_us"] < 500000, \
        log.hdr["elapsed_us"]
    print("  delay beyond budget refused, 200 ms delay timed by Timer2: OK")


def test_pinset_and_timeline():
    p = dbg.Params(seq=3)
    dbg.pinset_op(p, ["PE11=in,off", "PE12=in,off", "PE5=out0,off"])
    p.op(dbg.OP_DELAY, 50)
    soc, raw, log, text, f = run_payload(Scenario(module='off'), p.pack())
    assert soc.cfg(4, 5) == 1 and not (soc.latch[4] >> 5) & 1
    assert recs(log, dbg.R_TL)
    p = dbg.Params(seq=4)
    p.op(dbg.OP_PINSET, 0, 1)
    p.add_data(bytes([dbg.pin_byte("PC0"), 1, 0, 0]))
    soc, raw, log, text, f = run_payload(Scenario(), p.pack())
    assert op_results(log) == [-1], "PC (SPI0 flash) pins must be refused"
    print("  pinset (explicit PE5 drive only on request), PC pins refused, timeline marks: OK")


def unplug_sum(log):
    r = recs(log, dbg.R_UNPLUG)
    assert r, "no R_UNPLUG record"
    text, f = dbg.format_log(log, "u")
    return f.unplug[0], text


def test_unplug_fel():
    sc = Scenario(module=('after_21_unplugged', 1500), status_byte=0x04, unplug_at_ms=3000)
    p = P((dbg.OP_UNPLUG, *dbg.unplug_args(wait_s=10, settle_ms=1000, tries=10)), budget=8000)
    soc, raw, log, text, f = run_payload(sc, p)
    u, text = unplug_sum(log)
    assert u["trigger"] == 1 and u["s_first"] == 0x24 and u["s_last"] == 0x04, u
    assert u["r_first"] == 0x0108 or u["r_first"] == -1, u
    assert u["flags"] & 4 and u["flags"] & 8 and u["flags"] & 16, u
    assert b"IRAY-MINI256-M2" in bytes(u["id"]), u["id"]
    assert u["pe5_edges"] > 2
    frames = parse_frames(bytes(soc.tx))
    assert frames.count((0x21, b"\x01")) == 1 and (0x21, b"\x00") not in frames
    assert ">>> AT32" in text.splitlines()[0]
    sc = Scenario(module=('after_21_unplugged', 1500), status_byte=0x04, unplug_at_ms=None)
    sc.unplug_at_ms = 10 ** 9                       # never unplugged
    p = P((dbg.OP_UNPLUG, *dbg.unplug_args(wait_s=2, flags=dbg.UF_ABORT_TMO)), budget=8000)
    soc, raw, log, text, f = run_payload(sc, p)
    u, _ = unplug_sum(log)
    assert u["trigger"] == 3 and not (u["flags"] & 4), u
    assert "USB/CHARGING (S&0x20)=1" in text
    print("  OP_UNPLUG: waits for S&0x20 to clear, stock launch, module ACK + ID + PE5; "
          "timeout without launch when asked: OK")


def test_keylaunch():
    sc = Scenario(module='off', key_at_ms=500)
    fl = dbg.UF_KEY | dbg.UF_NO_UNPLUG | dbg.UF_STOP_AFTER_LAUNCH | dbg.UF_APP_PINS
    p = P((dbg.OP_UNPLUG, *dbg.unplug_args(wait_s=3, flags=fl)), budget=8000)
    soc, raw, log, text, f = run_payload(sc, p)
    u, _ = unplug_sum(log)
    assert u["trigger"] == 2 and u["flags"] & 4 and log.hdr["elapsed_us"] < 5000000, \
        (u, log.hdr["elapsed_us"])
    assert parse_frames(bytes(soc.tx)).count((0x21, b"\x01")) == 1
    print("  OP_UNPLUG key variant: Power hold -> stock launch, returns in %.1f s (FEL-safe): OK"
          % (log.hdr["elapsed_us"] / 1e6))


def test_lcd_build():
    img = open(os.path.join(OUT_DIR, "dbg_lcd.bin"), "rb").read()
    assert struct.unpack_from("<I", img, 4)[0] == 0x4C424445
    lst = open(os.path.join(OUT_DIR, "dbg_lcd.lst")).read()
    assert "01c050" not in lst.lower() and not re.search(r"\tmcrr?2?\s", lst)
    sc = Scenario(module=('after_21_unplugged', 1500), status_byte=0x04, unplug_at_ms=2000)
    soc = SoC(sc)
    mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    mu.ctl_set_cpu_model(UC_CPU_ARM_926)
    mu.mem_map(0x00000000, 0x10000)
    mu.mem_map(0x80000000, 0x02000000)
    mu.mem_write(dbg.DBG_LCD_BASE, img)
    mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)
    mu.mmio_map(0x01E60000, 0x10000, soc.mmio_r, 0x01E60000, soc.mmio_w, 0x01E60000)
    sram_w = []

    def on_w(uc, acc, addr, size, val, ud):
        if addr < 0x10000:
            sram_w.append(addr)
        if addr == dbg.DBG_LOG_ADDR + 0x18 and val == 1:     # header.ops_done = 1
            uc.emu_stop()
    mu.hook_add(UC_HOOK_MEM_WRITE, on_w)
    soc.violations_ok = True
    mu.reg_write(UC_ARM_REG_SP, CALLER_SP)
    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    mu.emu_start(dbg.DBG_LCD_BASE, 0, count=2_000_000_000)
    assert not soc.spi0 and not sram_w
    assert not [v for v in soc.violations if "INTC" in v or "USB" in v], soc.violations[:3]
    hdr = struct.unpack("<16I", mu.mem_read(dbg.DBG_LOG_ADDR, 64))
    log = dbg.decode_log(bytes(mu.mem_read(dbg.DBG_LOG_ADDR, hdr[4])))
    assert not log.errors, log.errors
    u, text = unplug_sum(log)
    assert u["trigger"] == 1 and u["flags"] & 16, u
    assert soc.regs.get(0x01E60800) == 0x303, "DEBE not started"
    assert (soc.latch[0] >> 2) & 1, "backlight PA2 off"
    print("  LCD build: lcd/fb init without IRQ/MMU, unplug sequence runs standalone, "
          "R_UNPLUG in RAM log, no SPI0/SRAM/INTC/USB access: OK")


def main():
    print("=== FEL debug monitor (out/dbg.bin) offline tests ===")
    for t in (test_constants, test_ping, test_bad_params, test_snapshot, test_at32_stock,
              test_at32_silent, test_lines, test_watch, test_twi_healthy, test_twi_bus_low,
              test_bb, test_sensor_id, test_stock_then_retry, test_budget_and_delay,
              test_pinset_and_timeline, test_unplug_fel, test_keylaunch, test_lcd_build):
        t()
    print("ALL DBG MONITOR OFFLINE TESTS: PASS")


if __name__ == "__main__":
    main()
