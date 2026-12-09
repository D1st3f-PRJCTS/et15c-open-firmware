#!/usr/bin/env python3
"""
Offline Unicorn test of the FEL SD writer (out/sdw.bin, fw/sdw/): init + read + write + verify
against a simple SMHC0 + SD card model, plus the FEL return contract and the "never touched" list.

SMHC model (register layout of Linux sunxi-mmc.c / u-boot sunxi_mmc.c, cross-checked with the
stock app's SD driver, see fw/sdw/sdw.c header): GCTL 0x00 (bits 2:0 self-clear), CKCR 0x04,
TMOR 0x08, BWDR 0x0C, BKSR 0x10, BYCR 0x14, CMDR 0x18 (bit31 START, bit21 UPCLK_ONLY,
bit15 INIT_SEQ, bit13 WAIT_PRE, bit12 AUTO_STOP, bit10 WRITE, bit9 DATA, bit8 CRC, bit7 LONG,
bit6 RESP, [5:0] index), CAGR 0x1C, RESP0..3 0x20.., RISR 0x38 (w1c), STAR 0x3C (bit2 FIFO empty,
bit3 FIFO full, bit9 card busy), FIFO 0x200. The model is strict where the real controller is:
a command needs the card clock on; data commands need GCTL bit31 (FIFO by AHB), BLKSZ 512 and
BYCR = n*512; R3 (ACMD41) with CRC check flagged gets a response-CRC error; R2 returns RESP3 as
bits 127:96.

Checks per run: returns to the caller exactly (PC/SP/r4-r12/CPSR control byte, like fw/dbg), only the 40-byte BROM-stack push
is written below 0x10000, Timer2 restored, no access to SPI0 (0x01C05000-0x01C05FFF), USB OTG
(0x01C13000..), INTC (0x01C20400..), simulated runtime < 8 s, PF0-PF5 = function 2 + pull-up.
"""
import os
import random
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m2 as M                                       # noqa: E402

from unicorn import UC_HOOK_MEM_WRITE                    # noqa: E402
from unicorn.arm_const import (UC_ARM_REG_R4, UC_ARM_REG_R11, UC_ARM_REG_R12, UC_ARM_REG_SP,   # noqa: E402
                               UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR)

OUT = M.OUT_DIR
HZ = 24_000_000
SD = 0x01C0F000
PARAM, STATUS, BUF_A, BUF_B = 0x80140000, 0x80141000, 0x80200000, 0x80300000
OK_STAGES = 14                                           # stages up to clk-up


class SparseDisk:
    """a card of `total` bytes whose first bytes come from `base` and whose rest is zero until written (a 64 GiB card without 64 GiB of RAM)"""
    def __init__(self, total, base=b""):
        self.total = total
        self.base = bytearray(base)
        self.over = {}

    def __len__(self):
        return self.total

    def _read(self, a, b):
        out = bytearray(self.base[a:min(b, len(self.base))])
        pos = max(a, len(self.base))
        while pos < b:
            sec = pos // 512
            chunk = self.over.get(sec, bytes(512))
            lo = pos - sec * 512
            take = min(512 - lo, b - pos)
            out += chunk[lo:lo + take]
            pos += take
        return bytes(out)

    def __getitem__(self, k):
        if isinstance(k, slice):
            a, b, _ = k.indices(self.total)
            return self._read(a, b)
        return self._read(k, k + 1)[0]

    def __setitem__(self, k, v):
        assert isinstance(k, slice)
        a, b, _ = k.indices(self.total)
        v = bytes(v)
        assert len(v) == b - a
        nb = len(self.base)
        if a < nb:
            n = min(b, nb) - a
            self.base[a:a + n] = v[:n]
            a, v = a + n, v[n:]
        pos = a
        while pos < b:
            sec = pos // 512
            cur = bytearray(self.over.get(sec, bytes(512)))
            lo = pos - sec * 512
            take = min(512 - lo, b - pos)
            cur[lo:lo + take] = v[pos - a:pos - a + take]
            self.over[sec] = bytes(cur)
            pos += take


class Smhc(M.F1C100sModel):
    def __init__(self, blocks=16384, ccs=1, card=True, corrupt_write=False, stale_timer=0, alias_32m=False,
                 initial_clocks="osc24"):
        super().__init__(initial_clocks=initial_clocks, alias_32m=alias_32m)
        self.stale_timer = stale_timer      # Timer2 CUR reads that return a stale low value after enable
        rnd = random.Random(7)
        self.disk = bytearray(rnd.getrandbits(8) for _ in range(blocks * 512))
        self.ccs, self.card, self.corrupt = ccs, card, corrupt_write
        self.sd = {}
        self.fifo_in = bytearray()           # card -> host
        self.fifo_out = bytearray()          # host -> card
        self.expect = 0
        self.wr_lba = None
        self.rd_over = 0
        self.busy = 0
        self.prg = 0
        self.acmd = False
        self.acmd41_polls = 0
        self.rca = 0x1234
        self.state = "idle"
        self.cmds = []
        self.clk_writes = []
        self.forbidden = []
        self.star_reads = 0
        self.violations = []
        self.csd_c_size = blocks // 1024 - 1
        self.csd_v1 = False                  # CSD version 1 (SDSC, byte addressing): capacity from csd_blocks
        self.csd_blocks = 0
        self.fail_cmd9 = False               # CMD9 gets no answer
        self.fail_select = 0                 # the next n "select card" CMD7 get no answer
        self.write_log = []                  # (lba, blocks) of every committed write
        self.write_hook = None               # hook(lba, data) -> (ok, data', stop): fail / tear a write, or stop the emulation right after it
        self.cid = (0x03534453, 0x4D554C41, 0x00100001, 0x12345678)
        # 4-bit / high speed / IDMAC (the OS's sd_speed_up)
        self.width = 1                       # the card's bus width (ACMD6)
        self.hs = False                      # the card switched to high speed (CMD6 function 1)
        self.cmd6_ok = True                  # SD >= 1.10: CMD6 understood (False = an SD 1.0 card: no answer)
        self.hs_capable = True               # function 1 of group 1 supported
        self.dat4_broken = False             # DAT1..3 not connected: 4-bit transfers fail the CRC
        self.hs_broken = False               # 50 MHz unusable on this board / card: CRC errors
        self.dma_broken = False              # the IDMAC never finishes
        self.fail_next = 0                   # the next n data transfers fail with a CRC error (transient)
        self.ccu = 0x80500001                # SMHC0 clock (CCU 0x088) as the SPL left it: 12 MHz
        self.clock = lambda: self.t          # time base (the M3 harness points it at its own)
        self.dma_log = []                    # (write, lba, blocks, [(buf, size), ...]) of every IDMAC transfer
        self.pend_bits = 0                   # RISR / IDST bits that appear at pend_at (modelled transfer time)
        self.pend_idst = 0
        self.pend_at = 0
        self.mu = None

    def v(self, msg):
        self.violations.append(msg)

    # ---- helpers
    def rint_set(self, bits):
        self.sd[0x38] = self.sd.get(0x38, 0) | bits

    def resp(self, words, long=False):
        if long:
            for i, w in enumerate(words):                  # words[0] = bits 127:96 -> RESP3
                self.sd[0x2C - 4 * i] = w
        else:
            self.sd[0x20] = words[0]

    def mmio_r(self, uc, off, size, base):
        a = base + off
        if 0x01C13000 <= a < 0x01C14000 or 0x01C20400 <= a < 0x01C20500:
            self.forbidden.append(("R", a))
        if SD <= a < SD + 0x1000:
            self.t += M.TICK_PER_ACCESS
            return self.smhc_r(a - SD)
        if a == 0x01C20C38 and self.stale_timer and (self.regs.get(0x01C20C30, 0) & 1):
            self.stale_timer -= 1
            self.t += M.TICK_PER_ACCESS
            return 0xFFF00000                  # CUR not yet reloaded (device: elapsed 178927 ms bug)
        return super().mmio_r(uc, off, size, base)

    def mmio_w(self, uc, off, size, val, base):
        a = base + off
        if 0x01C13000 <= a < 0x01C14000 or 0x01C20400 <= a < 0x01C20500:
            self.forbidden.append(("W", a))
        if SD <= a < SD + 0x1000:
            self.t += M.TICK_PER_ACCESS
            return self.smhc_w(a - SD, val)
        if a == 0x01C20088:
            self.clk_writes.append(val)
            self.ccu = val
        return super().mmio_w(uc, off, size, val, base)

    def ccu_write(self, val):
        self.clk_writes.append(val)
        self.ccu = val

    def bus_hz(self):
        return {0x8002000E: 400_000, 0x80500001: 12_000_000, 0x8140030B: 50_000_000}.get(self.ccu, 12_000_000)

    def link_bad(self):
        """the data lines as the host drives them now would fail the CRC"""
        host4 = (self.sd.get(0x0C, 0) & 3) == 1
        if host4 != (self.width == 4):
            return True
        if host4 and self.dat4_broken:
            return True
        if self.bus_hz() > 25_000_000 and (not self.hs or self.hs_broken):
            return True
        return False

    def _pend_due(self):
        if self.pend_at and self.clock() >= self.pend_at:
            self.rint_set(self.pend_bits)
            self.sd[0x88] = self.sd.get(0x88, 0) | self.pend_idst
            self.pend_bits = self.pend_idst = 0
            self.pend_at = 0

    def smhc_r(self, o):
        if o in (0x38, 0x88, 0x4C):
            self._pend_due()
        if o == 0x3C:                                       # STAR
            self.star_reads += 1
            v = 0
            if not self.fifo_in:
                v |= 4
            if len(self.fifo_out) >= 128 and self.star_reads % 3 == 0:
                v |= 8                                       # FIFO full now and then
            if self.busy:
                self.busy -= 1
                v |= 1 << 9
            return v | (1 << 8)
        if o == 0x38:                                       # RISR
            if self.rd_over and not self.fifo_in:
                self.rint_set(self.rd_over)
                self.rd_over = 0
            return self.sd.get(0x38, 0)
        if o == 0x200:                                      # FIFO read
            if len(self.fifo_in) < 4:
                self.v("FIFO read while empty")
                return 0
            w = struct.unpack("<I", self.fifo_in[:4])[0]
            del self.fifo_in[:4]
            return w
        if o == 0x00:
            return self.sd.get(0, 0) & ~7 | self.sd.get(0x1000, 0)
        return self.sd.get(o, 0)

    def smhc_w(self, o, val):
        if o == 0x00:                                       # GCTL: bits 2:0 self-clear
            self.sd[0] = val & ~7
            if val & 2:
                self.fifo_in.clear()
                self.fifo_out.clear()
            return
        if o == 0x38:                                       # RISR w1c
            self.sd[0x38] = self.sd.get(0x38, 0) & ~val
            return
        if o == 0x88:                                       # IDST w1c
            self.sd[0x88] = self.sd.get(0x88, 0) & ~val
            return
        if o == 0x80 and val & 1:                           # IDMAC soft reset
            self.sd[0x80] = val & ~1
            return
        if o == 0x200:                                      # FIFO write
            if not (self.sd.get(0, 0) >> 31) & 1:
                self.v("FIFO write without GCTL AHB access")
            self.fifo_out += struct.pack("<I", val)
            if self.expect and len(self.fifo_out) >= self.expect:
                self.commit_write()
            return
        if o == 0x18:
            self.sd[0x18] = val & 0x7FFFFFFF
            if val & (1 << 31):
                self.command(val)
            return
        self.sd[o] = val

    # ---- the card
    def command(self, val):
        idx = val & 0x3F
        arg = self.sd.get(0x1C, 0)
        if val & (1 << 21):                                 # update clock only (allowed with the clock off)
            return
        if not (self.sd.get(0x04, 0) >> 16) & 1:
            self.v("command %d with card clock off" % idx)
        acmd, self.acmd = self.acmd, False
        self.cmds.append((idx, arg, val, acmd))
        long = bool(val & (1 << 7))
        crc = bool(val & (1 << 8))
        has = bool(val & (1 << 6))
        if not self.card and idx != 0:
            self.rint_set((1 << 1) | (1 << 8))              # response timeout
            return
        done = 1 << 2
        r = None
        if idx == 0:
            self.state = "idle"
            self.width = 1                                  # GO_IDLE: back to the 1-bit bus and default speed
            self.hs = False
            if not (val & (1 << 15)) and len(self.cmds) == 1:
                self.v("first CMD0 without the init clock sequence")
        elif idx == 8:
            r = [arg & 0xFFF]
        elif idx == 55:
            self.acmd = True
            r = [0x120]
        elif idx == 6 and acmd:                             # ACMD6 SET_BUS_WIDTH
            if self.state not in ("tran", "idle"):              # ("idle": the M3 harness starts with the card the SPL selected)
                self.v("ACMD6 outside the transfer state")
            self.width = 4 if (arg & 3) == 2 else 1
            r = [0x920]
        elif idx == 6:                                      # CMD6 SWITCH_FUNC: 64-byte status block on the data lines
            if not self.cmd6_ok:
                self.rint_set((1 << 1) | (1 << 8))          # SD 1.0: illegal command, no answer
                return
            if self.sd.get(0x10, 0) != 64 or self.sd.get(0x14, 0) != 64:
                self.v("CMD6 without BKSR/BYCR 64")
            st = bytearray(64)
            st[0], st[1] = 0x00, 0x64                       # 100 mA
            st[13] = 0x03 if self.hs_capable else 0x01      # group 1 support: function 0 (+1 = high speed)
            want = arg & 0xF
            sel = 1 if (want == 1 and self.hs_capable) else (0 if want in (0, 0xF) else 0xF)
            st[16] = sel
            if arg >> 31 and sel == 1:
                self.hs = True
            data = bytes(st)
            if self.link_bad():
                data = bytes(b ^ 0x5A for b in data)
                self.fifo_in = bytearray(data)
                self.rd_over = (1 << 3) | (1 << 7)
            else:
                self.fifo_in = bytearray(data)
                self.rd_over = 1 << 3
            r = [0x900]
        elif idx == 41 and acmd:
            if crc:
                self.rint_set((1 << 1) | (1 << 6))          # R3 has no CRC: controller flags it
                return
            self.acmd41_polls += 1
            ready = self.acmd41_polls >= 3
            if not arg & (1 << 30) or (arg & 0x00FF8000) != 0x00FF8000:
                self.v("ACMD41 arg %#x" % arg)
            r = [(0x00FF8000 | ((1 << 31) if ready else 0) | ((1 << 30) if self.ccs else 0))]
        elif idx == 2:
            if not (long and has and crc):
                self.v("CMD2 flags")
            self.resp(self.cid, long=True)
            self.rint_set(done)
            return
        elif idx == 3:
            self.state = "stby"
            r = [(self.rca << 16) | 0x0500]
        elif idx == 9:
            if arg >> 16 != self.rca or not long:
                self.v("CMD9 arg/flags")
            if self.fail_cmd9:
                self.rint_set((1 << 1) | (1 << 8))
                return
            if self.csd_v1:
                c = self.csd_blocks // 512 - 1                 # READ_BL_LEN 9, C_SIZE_MULT 7: blocks = (C_SIZE + 1) * 512
                w = [0, (9 << 16) | (c >> 2), ((c & 3) << 30) | (7 << 15), 0]
            else:
                c = self.csd_c_size
                w = [0x40000000, c >> 16, (c & 0xFFFF) << 16, 0]
            self.resp(w, long=True)
            self.rint_set(done)
            return
        elif idx == 7:
            if arg >> 16 == 0 and not has:                  # deselect (no response)
                self.state = "stby"
            else:
                if arg >> 16 != self.rca:
                    self.v("CMD7 rca")
                if self.fail_select > 0:
                    self.fail_select -= 1
                    self.rint_set((1 << 1) | (1 << 8))
                    return
                self.state = "tran"
                self.busy = 2
                r = [0x700]
        elif idx == 16:
            if arg != 512:
                self.v("CMD16 arg")
            r = [0x900]
        elif idx == 12:
            r = [0x900]
            self.busy = 1
        elif idx == 13:
            st = 7 if self.prg > 0 else (3 if self.state == "stby" else 4)
            if self.prg > 0:
                self.prg -= 1
            r = [(st << 9) | (0 if st == 7 else (1 << 8))]
        elif idx in (17, 18, 24, 25):
            self.data_cmd(idx, arg, val)
            r = [0x900]
        else:
            self.rint_set((1 << 1) | (1 << 8))
            return
        if r is not None:
            self.resp(r)
        self.rint_set(done)

    def data_cmd(self, idx, arg, val):
        n = self.sd.get(0x14, 0)
        dma = bool(self.sd.get(0, 0) & (1 << 5)) and bool(self.sd.get(0x80, 0) & (1 << 7))
        if self.state not in ("tran", "idle"):
            self.v("data command while the card is deselected")
        if self.sd.get(0x10, 0) != 512 or n % 512 or n == 0:
            self.v("BKSR/BYCR %d/%d" % (self.sd.get(0x10, 0), n))
        if dma:
            if (self.sd.get(0, 0) >> 31) & 1:
                self.v("IDMAC transfer with GCTL bit31 (AHB access) set")
        elif not (self.sd.get(0, 0) >> 31) & 1:
            self.v("data command without GCTL bit31")
        if (val & 0x2200) != 0x2200:
            self.v("data command without WAIT_PRE|DATA flags")
        multi = idx in (18, 25)
        if multi != bool(val & (1 << 12)) or (multi != (n > 512)):
            self.v("auto-stop flag vs block count")
        if bool(val & (1 << 10)) != (idx in (24, 25)):
            self.v("write flag")
        lba = arg if self.ccs else arg // 512
        if not self.ccs and arg % 512:
            self.v("byte address not block aligned")
        if (lba + n // 512) * 512 > len(self.disk):
            self.v("access beyond the card")
            self.rint_set((1 << 1) | (1 << 9))
            return
        auto = (1 << 14) if multi else 0
        bad = self.link_bad() or self.fail_next > 0
        if self.fail_next > 0:
            self.fail_next -= 1
        if dma:
            self.dma_xfer(idx in (24, 25), lba, n, auto, bad)
            return
        if idx in (17, 18):
            data = bytes(self.disk[lba * 512:lba * 512 + n])
            if bad:
                data = bytes(b ^ 0x5A for b in data)
            self.fifo_in = bytearray(data)
            self.rd_over = (1 << 3) | auto | ((1 << 7) if bad else 0)
        else:
            self.wr_bad = bad
            self.fifo_out = bytearray()
            self.expect = n
            self.wr_lba = lba
            self.wr_auto = auto

    def descriptors(self, n):
        """the IDMAC chain at DLBA: [(buf, size)], checked like the hardware needs it"""
        out, a, total, first = [], self.sd.get(0x84, 0), 0, True
        for _ in range(4096):
            cfg, size, buf, nxt = struct.unpack("<4I", bytes(self.mu.mem_read(a, 16)))
            if not cfg & (1 << 31):
                self.v("IDMAC descriptor without OWN")
            if bool(cfg & (1 << 3)) != first:
                self.v("IDMAC FD flag")
            if buf & 3:
                self.v("IDMAC buffer not word aligned: %#x" % buf)
            if size == 0 or size > 8192:
                self.v("IDMAC descriptor size %d (13-bit sun4i field)" % size)
            out.append((buf, size))
            total += size
            first = False
            if cfg & (1 << 2):
                break
            if not cfg & (1 << 4) or not nxt:
                self.v("IDMAC chain broken")
                break
            a = nxt
        if total != n:
            self.v("IDMAC sizes %d != BYCR %d" % (total, n))
        return out

    def dma_xfer(self, write, lba, n, auto, bad):
        des = self.descriptors(n)
        self.dma_log.append((write, lba, n // 512, des))
        rate = self.bus_hz() * (4 if (self.sd.get(0x0C, 0) & 3) == 1 else 1) / 8.0
        dur = int((n / rate + 20e-6) * 24_000_000)
        if self.dma_broken:
            return                                          # nothing ever completes: the driver must time out and fall back
        if not write:
            data = bytes(self.disk[lba * 512:lba * 512 + n])
            if bad:
                data = bytes(b ^ 0x5A for b in data)
            o = 0
            for buf, size in des:
                self.mu.mem_write(buf, data[o:o + size])
                o += size
            self.sd[0x4C] = n
            self.pend_bits = (1 << 3) | auto | ((1 << 7) if bad else 0)
            self.pend_idst = 2
        else:
            data = b"".join(bytes(self.mu.mem_read(buf, size)) for buf, size in des)
            self.wr_lba, self.wr_auto, self.expect = lba, auto, n
            self.fifo_out = bytearray(data)
            self.wr_bad = bad
            self.commit_write()
            got = self.sd.get(0x38, 0)
            self.sd[0x38] = got & ~((1 << 3) | (1 << 14) | (1 << 1) | (1 << 9) | (1 << 7))
            self.pend_bits = got & ((1 << 3) | (1 << 14) | (1 << 1) | (1 << 9) | (1 << 7))
            self.pend_idst = 1
        self.pend_at = self.clock() + max(1, dur)

    def commit_write(self):
        data = bytes(self.fifo_out[:self.expect])
        if getattr(self, "wr_bad", False):                  # the CRC of the data failed on the lines: the card refuses it
            self.wr_bad = False
            self.fifo_out = bytearray()
            self.expect = 0
            self.rint_set((1 << 1) | (1 << 7))
            return
        if self.corrupt:
            data = bytes([data[0] ^ 0xFF]) + data[1:]
        stop = False
        dropped = False
        if self.write_hook:
            ok, data, stop = self.write_hook(self.wr_lba, data)
            if ok is None:                                     # the power is gone: the write is accepted by the host's view but never reaches the card
                dropped = True
            elif not ok:                                       # the card refuses this write (data CRC error)
                self.fifo_out = bytearray()
                self.expect = 0
                self.rint_set((1 << 1) | (1 << 9))
                return
        if not dropped:
            self.write_log.append((self.wr_lba, len(data) // 512))
            self.disk[self.wr_lba * 512:self.wr_lba * 512 + len(data)] = data
        self._stop_after = stop
        self.fifo_out = bytearray()
        self.expect = 0
        self.rint_set((1 << 3) | self.wr_auto)
        self.busy = 4
        self.prg = 2
        if stop and getattr(self, "mu", None):
            self.mu.emu_stop()


def run_payload(soc, params, data_a=None, max_instr=60_000_000):
    mu = M.new_arm926_uc()
    mu.mem_map(0x00000000, 0x10000)
    mu.mem_map(0x80000000, 0x02000000)
    mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)
    code = open(os.path.join(OUT, "sdw.bin"), "rb").read()
    mu.mem_write(0x80100000, code)
    mu.mem_write(PARAM, struct.pack("<9I", *params))
    if data_a is not None:
        mu.mem_write(BUF_A, data_a)
    sram_writes = []

    def on_w(uc, acc, addr, size, val, ud):
        if addr < 0x10000:
            sram_writes.append(addr)
    mu.hook_add(UC_HOOK_MEM_WRITE, on_w)

    rnd = random.Random(3)
    regs = {r: rnd.getrandbits(32) for r in range(UC_ARM_REG_R4, UC_ARM_REG_R12 + 1)}
    for r, v in regs.items():
        mu.reg_write(r, v)
    sp, lr, cpsr = 0x6F00, 0x00008000, 0x60000013            # SVC, IRQ+FIQ enabled, NZCV junk
    mu.mem_write(lr, struct.pack("<I", 0xEAFFFFFE))
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.reg_write(UC_ARM_REG_LR, lr)
    mu.reg_write(UC_ARM_REG_CPSR, cpsr)
    soc.regs[0x01C20C30] = 0x0                              # Timer2 initially stopped
    soc.regs[0x01C20C34] = 0x1234
    mu.emu_start(0x80100000, lr, count=max_instr)
    assert mu.reg_read(UC_ARM_REG_PC) == lr, "did not return to the caller"
    assert mu.reg_read(UC_ARM_REG_SP) == sp
    assert mu.reg_read(UC_ARM_REG_CPSR) & 0xFF == cpsr & 0xFF, "caller CPSR control byte not restored: %#x" % mu.reg_read(UC_ARM_REG_CPSR)
    for r, v in regs.items():
        assert mu.reg_read(r) == v, "r%d clobbered" % (r - UC_ARM_REG_R4 + 4)
    bad = [a for a in sram_writes if not (sp - 64 <= a < sp)]
    assert not bad, "SRAM writes outside the BROM-stack push: %s" % [hex(a) for a in bad[:4]]
    assert not soc.spi0_touched, "SPI0 touched: %s" % soc.spi0_touched[:3]
    assert not soc.forbidden, "USB/INTC touched: %s" % soc.forbidden[:3]
    assert not soc.violations, "SMHC protocol violations: %s" % soc.violations
    assert soc.regs.get(0x01C20C30, 0) == 0 and soc.regs.get(0x01C20C34, 0) == 0x1234, "Timer2 not restored"
    assert soc.t / HZ < 8.0, "run took %.2f s of simulated time" % (soc.t / HZ)
    st = struct.unpack("<116I", bytes(mu.mem_read(STATUS, 116 * 4)))
    return mu, st


def P(op, lba=0, n=0, a=BUF_A, b=BUF_B, budget=0, flags=0, confirm=0):
    return (0x50574453, op, lba, n, a, b, budget, flags, confirm)


def stat(st):
    return dict(magic=st[0], result=st[2], stage=st[3], ocr=st[8], rca=st[9], ccs=st[10], cid=st[11:15],
                csd=st[15:19], cap=st[19], mism=st[20], first=st[21], done=st[22], elapsed=st[7],
                done_magic=st[26], step=st[27:51])


def t_info():
    soc = Smhc()
    mu, st = run_payload(soc, P(0))
    s = stat(st)
    assert s["magic"] == 0x53574453 and s["done_magic"] == 0x53574453 and s["result"] == 0, s
    assert s["ccs"] == 1 and s["ocr"] & 0xC0000000 == 0xC0000000 and s["rca"] == 0x1234
    assert tuple(s["cid"]) == soc.cid and s["cap"] == 16384, (s["cap"], s["csd"])
    assert all(v == 0 for v in s["step"][:OK_STAGES]), [hex(v) for v in s["step"]]
    # init order and clock sequence
    order = [c[0] for c in soc.cmds if not (c[0] in (55, 41))]
    assert order == [0, 8, 2, 3, 9, 7, 16], order
    assert soc.clk_writes[0] == 0x8002000E and soc.clk_writes[-1] == 0x80500001, [hex(x) for x in soc.clk_writes]
    pf_cfg, pf_pull = soc.regs[0x01C208B4], soc.regs[0x01C208D0]
    assert pf_cfg & 0xFFFFFF == 0x222222 and pf_pull & 0xFFF == 0x555, (hex(pf_cfg), hex(pf_pull))
    assert soc.regs[0x01C20060] & (1 << 8) and soc.regs[0x01C202C0] & (1 << 8)
    print("  info: OCR %#x CID/CSD/RCA ok, capacity %d blocks, clock 400 kHz -> 12 MHz, PF0-5 func2+pullup, %.0f ms"
          % (s["ocr"], s["cap"], soc.t / HZ * 1000))


def t_timer():
    """regression: stale Timer2 CUR right after enable must not wrap the elapsed time"""
    for stale in (1, 3, 9):
        soc = Smhc(stale_timer=stale)
        mu, st = run_payload(soc, P(0))
        s = stat(st)
        assert s["result"] == 0 and s["elapsed"] < 2_000_000, (stale, s["result"], s["elapsed"])
    print("  timer: stale CUR after enable (1/3/9 reads) -> no wrap, init OK, elapsed %.1f ms" % (s["elapsed"] / 1000.0))


def t_read():
    soc = Smhc()
    mu, st = run_payload(soc, P(1, 16, 16))
    s = stat(st)
    assert s["result"] == 0 and s["done"] == 16, s
    assert bytes(mu.mem_read(BUF_A, 8192)) == bytes(soc.disk[16 * 512:32 * 512]), "multi-block read data"
    assert [c[0] for c in soc.cmds][-1] == 18
    soc = Smhc()
    mu, st = run_payload(soc, P(1, 777, 1))
    assert stat(st)["result"] == 0 and [c[0] for c in soc.cmds][-1] == 17
    assert bytes(mu.mem_read(BUF_A, 512)) == bytes(soc.disk[777 * 512:778 * 512])
    print("  read: CMD18 x16 blocks and CMD17 x1 block data match")


def t_write():
    img = bytes((i * 7 + 3) & 0xFF for i in range(8192))
    soc = Smhc()
    before = bytes(soc.disk)
    mu, st = run_payload(soc, P(2, 16, 16, confirm=0xA5C3E1F0), data_a=img)
    s = stat(st)
    assert s["result"] == 0 and s["mism"] == 0, s
    assert bytes(soc.disk[16 * 512:32 * 512]) == img, "disk content"
    assert bytes(soc.disk[:16 * 512]) == before[:16 * 512] and bytes(soc.disk[32 * 512:]) == before[32 * 512:], \
        "write touched other blocks"
    assert [c[0] for c in soc.cmds if c[0] in (17, 18, 24, 25, 13)][:2] == [25, 13]
    assert bytes(mu.mem_read(BUF_B, 8192)) == img, "read-back buffer"
    # no confirm word -> refused, disk untouched
    soc = Smhc()
    mu, st = run_payload(soc, P(2, 16, 16), data_a=img)
    assert stat(st)["result"] == 9 and not soc.cmds and bytes(soc.disk) == before
    # corrupted write must be caught by the read-back compare
    soc = Smhc(corrupt_write=True)
    mu, st = run_payload(soc, P(2, 16, 16, confirm=0xA5C3E1F0), data_a=img)
    s = stat(st)
    assert s["result"] != 0 and (s["result"] >> 24) == 18 and s["mism"] >= 1 and s["first"] == 0, s
    # single block write, SDSC byte addressing
    soc = Smhc(ccs=0)
    before = bytes(soc.disk)
    mu, st = run_payload(soc, P(2, 100, 1, confirm=0xA5C3E1F0), data_a=img[:512])
    s = stat(st)
    assert s["result"] == 0 and s["ccs"] == 0 and bytes(soc.disk[100 * 512:101 * 512]) == img[:512]
    assert [c[0] for c in soc.cmds if c[0] in (24, 25)] == [24]
    print("  write: CMD25 x16 + CMD13 busy wait + read-back compare OK; no confirm refused; corrupt write detected; "
          "SDSC byte addressing OK")


def t_nocard():
    soc = Smhc(card=False)
    mu, st = run_payload(soc, P(0))
    s = stat(st)
    assert s["done_magic"] == 0x53574453 and s["result"] != 0 and (s["result"] >> 24) == 7, s   # stage acmd41
    assert soc.t / HZ < 8.0
    print("  no card: fails at stage acmd41 after %.1f s, returns cleanly" % (soc.t / HZ))


def main():
    assert os.path.exists(os.path.join(OUT, "sdw.bin"))
    print("[SDW] SD writer payload against the SMHC0 + SD card model")
    t_info()
    t_timer()
    t_read()
    t_write()
    t_nocard()
    print("ALL SDW OFFLINE TESTS: PASS")


if __name__ == "__main__":
    main()
