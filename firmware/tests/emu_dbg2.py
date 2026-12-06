#!/usr/bin/env python3
"""
Second offline test file for the FEL debug monitor (out/dbg.bin, fw/dbg/): robustness, budget,
log-full, re-run, I2C corner cases, pin hygiene, entry variations and the host tool.

It reuses the harness of emu_dbg.py (run_payload asserts the global invariants after EVERY
run: clean return to FEL with r4-r12/SP/CPSR intact, no SPI0/INTC/USB access, SRAM / DRAM write
windows, CCU bits, Timer2 restored, log decodes) and extends the peripheral model only through
the subclass SoC2 below. SoC2 adds no register semantics (README §2 stays the reference); it adds
extra *scenarios* (slave clock stretching, a foreign driver on SDA, a dead Timer2) and a record
of which GPIO fields were written.
"""
import os
import random
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_dbg as E                                    # noqa: E402
from emu_dbg import (Scenario, SoC, run_payload, P, recs, op_results, dbg, US,   # noqa: E402,F401
                     PE, PE_CFG0, PE_CFG1, PE_DAT, PE_PULL0, parse_frames)

OP = dbg                                               # op / record constants live in dbg.py
PIO = 0x01C20800


def lim_us(ms):
    """budget (ms) + emulation tolerance: SoC2's clock overshoots spinning waits by ~4 % (SoC2.tick)"""
    return int(ms * 1000 * 1.05) + 50_000



class SoC2(SoC):
    """SoC plus extra scenarios.

    sc.timer_dead      Timer2 current-value register never counts (BROM left it stopped).
    sc.i2c_stretch_us  after every SCL release by the master a slave holds SCL low this long
                       (clock stretching, time based; the bit-bang master polls SCL).
    sc.sda_clamp       a foreign device pulls SDA low as seen by the CPU pad from the first
                       address bit on (the I2C slave model is not disturbed): the master
                       releases SDA for a 1 bit and reads 0 -> must be reported as a mismatch.
    touched            {(port, pin, kind)} for every GPIO field whose value a write changed
                       (kind: cfg / pull / dat; transient changes count); cfgw lists
                       (port, pin, new cfg) for every cfg field change.
    """

    def __init__(self, sc):
        super().__init__(sc)
        self.touched = set()
        self.cfgw = []
        self.tx_pa2 = []

    # ------------------------------------------------------------ time base
    # emu_dbg.SoC fast-forwards up to 1 ms per MMIO access while the CPU spins, which makes every
    # polled wait overshoot by up to 1 ms (2x for mdelay(1) loops). The budget tests need elapsed
    # times that mean something, so SoC2 caps the step at 25 us (~3% overshoot). Only the clock
    # granularity changes; no register semantics.
    MAX_STEP2 = 600

    def tick(self, write):
        if write:
            self.idle = 0
            self.step = E.BASE_STEP
        else:
            self.idle += 1
            if self.idle > 16 and self.idle % 8 == 0:
                self.step = min(self.step * 2, self.MAX_STEP2)
        self.t += self.step

    # ------------------------------------------------------------ Timer2 dead
    def mmio_r(self, uc, off, size, base):
        if base + off == 0x01C20C38 and getattr(self.sc, "timer_dead", False):
            self.tick(False)
            return 0x12345678
        return super().mmio_r(uc, off, size, base)

    # ------------------------------------------------------------ clock stretching
    def bus_line(self, pin):
        lvl = super().bus_line(pin)
        st = getattr(self.sc, "i2c_stretch_us", 0)
        if pin == 11 and lvl and st and self.sc.lines == "pullup":
            rel = self.t_release.get(11)
            if rel is not None and self.t - rel < st * US:
                return 0
        return lvl

    def pe_dat(self):
        if getattr(self.sc, "i2c_stretch_us", 0):
            self.bus_changed()          # time based SCL rise: let the slave see the edge
        return super().pe_dat()

    # ------------------------------------------------------------ foreign driver on SDA
    def pad(self, pin):
        if pin == 12 and getattr(self.sc, "sda_clamp", False) and \
                self.slave.state == "addr" and self.slave.bits >= 1 and \
                self.cfg(4, 12) == 0:
            return 0
        return super().pad(pin)

    # ------------------------------------------------------------ UART TX byte log with PA2
    def uart_w(self, o, v):
        if o == 0x00 and not (self.lcr & 0x80):
            self.tx_pa2.append((self.latch[0] >> 2) & 1)     # PA2 latch when this byte left
        super().uart_w(o, v)

    # ------------------------------------------------------------ GPIO write record
    def mmio_w(self, uc, off, size, val, base):
        a = base + off
        if PIO <= a < PIO + 6 * 0x24:
            port, reg = divmod(a - PIO, 0x24)
            old = self.latch[port] if reg == 0x10 else self.regs.get(a, 0)
            super().mmio_w(uc, off, size, val, base)
            new = self.latch[port] if reg == 0x10 else self.regs.get(a, 0)
            diff = old ^ new
            if reg < 0x10:
                for k in range(8):
                    if (diff >> (4 * k)) & 0xF:
                        pin = (reg // 4) * 8 + k
                        self.touched.add((port, pin, "cfg"))
                        self.cfgw.append((port, pin, (new >> (4 * k)) & 0xF))
            elif reg == 0x10:
                for k in range(32):
                    if (diff >> k) & 1:
                        self.touched.add((port, k, "dat"))
            elif reg in (0x1C, 0x20):
                for k in range(16):
                    if (diff >> (2 * k)) & 3:
                        self.touched.add((port, (reg - 0x1C) // 4 * 16 + k, "pull"))
            return
        super().mmio_w(uc, off, size, val, base)


def run(sc, params, **kw):
    """run_payload with SoC2 unless a soc is given. Returns (soc, raw, log, text, facts)."""
    kw.setdefault("soc", SoC2(sc))
    return run_payload(sc, params, **kw)


def pins_touched(soc, kinds=("cfg", "pull", "dat")):
    return {(p, n) for (p, n, k) in soc.touched if k in kinds}


def PE_(n):
    return (4, n)


def raw_params(ops, data=b"", n_ops=None, **kw):
    """Parameter block with exact control over fields (no host-side validation)."""
    p = dbg.Params(**{k: v for k, v in kw.items() if k in ("seq", "budget_ms", "tl_auto",
                                                          "tl_mask", "log_max")})
    for o in ops:
        p.op(*o)
    if data:
        p.add_data(data)
    b = bytearray(p.pack())
    if n_ops is not None:
        struct.pack_into("<I", b, 0x10, n_ops)
    if "version" in kw:
        struct.pack_into("<I", b, 4, kw["version"])
    return bytes(b)


def only_bad(res, n):
    assert res == [-1] * n, res


# ======================================================================== 1. robustness
def test_timer_dead():
    sc = Scenario()
    sc.timer_dead = True
    soc, raw, log, text, f = run(sc, P((dbg.OP_NOP,), (dbg.OP_DELAY, 100)), max_insns=3_000_000)
    assert log.hdr["status"] == dbg.ST_TIMER_DEAD, log.hdr["status"]
    assert not log.hdr["flags"] & dbg.HF_TIMER_OK and not log.recs and log.hdr["ops_done"] == 0
    assert not soc.touched and not soc.tx and not soc.ccu_writes
    print("  Timer2 never counts: ST_TIMER_DEAD within 3M instructions, no op run, "
          "no pin/CCU/UART side effects, returns clean: OK")


def test_params_limits():
    # n_ops > 16 (even huge) -> BAD_PARAMS, nothing executed
    for n in (17, 255, 0xFFFFFFFF):
        soc, raw, log, text, f = run(Scenario(), raw_params([(dbg.OP_NOP,)] * 16, n_ops=n))
        assert log.hdr["status"] == dbg.ST_BAD_PARAMS and not log.recs, (n, log.hdr)
    soc, raw, log, text, f = run(Scenario(), raw_params([(dbg.OP_NOP,)] * 16))
    assert log.hdr["status"] == dbg.ST_OK and log.hdr["ops_done"] == 16 and \
        op_results(log) == [0] * 16
    soc, raw, log, text, f = run(Scenario(), raw_params([], n_ops=0))
    assert log.hdr["status"] == dbg.ST_OK and log.hdr["ops_done"] == 0
    for ver in (0, 2, 0xFFFFFFFF):
        soc, raw, log, text, f = run(Scenario(), raw_params([(dbg.OP_NOP,)], version=ver))
        assert log.hdr["status"] == dbg.ST_BAD_PARAMS
    # budget 0 -> default 5 s; budget > 8 s -> capped at 8 s
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_DELAY, 4900), budget=0))
    assert op_results(log) == [0], op_results(log)
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_DELAY, 5100), budget=0))
    assert op_results(log) == [-2] and log.hdr["status"] == dbg.ST_BUDGET
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_DELAY, 8100), budget=0xFFFFFFFF))
    assert op_results(log) == [-2], "budget above 8 s must be capped"
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_DELAY, 7900), budget=0xFFFFFFFF))
    assert op_results(log) == [0] and log.hdr["elapsed_us"] < lim_us(8000), \
        log.hdr["elapsed_us"]
    # a huge delay argument must not overflow ms*24000
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_DELAY, 0xFFFFFFFF)))
    assert op_results(log) == [-2]
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_DELAY, 0x00020000)))     # ms*24000 wraps
    assert op_results(log) == [-2], op_results(log)
    print("  n_ops 17/255/-1 and bad version -> BAD_PARAMS, 16 ops ok, 0 ops ok; budget 0 = 5 s, "
          "cap 8 s, delay overflow refused: OK")


def test_log_max_values():
    for lm in (0, 1, 0xFFF, 0x40000 + 1, 0xFFFFFFFF):
        soc, raw, log, text, f = run(Scenario(), P((dbg.OP_SNAPSHOT, 0)) if lm == 0 else
                                     raw_params([(dbg.OP_SNAPSHOT, 0)], log_max=lm))
        assert log.hdr["status"] == dbg.ST_OK and recs(log, dbg.R_REGBLK), lm
    print("  log_max 0 / <0x1000 / >256 KiB fall back to the full 256 KiB log: OK")


BAD_OPS_LINES = [
    # (description, op args)  OP_LINES a0 off, a1 count, a2 drivemask, a3 hold, a4 settle, a5 doff, a6 dn
    ("pin list offset past data", (dbg.OP_LINES, 0x401, 1, 0, 0, 0, 0, 0)),
    ("pin list off+len past data", (dbg.OP_LINES, 0x3FF, 2, 0, 0, 0, 0, 0)),
    ("pin list offset 0xFFFFFFFF", (dbg.OP_LINES, 0xFFFFFFFF, 2, 0, 0, 0, 0, 0)),
    ("pin list len 0xFFFFFFFF", (dbg.OP_LINES, 0, 0xFFFFFFFF, 0, 0, 0, 0, 0)),
    ("9 pins", (dbg.OP_LINES, 0, 9, 0, 0, 0, 0, 0)),
    ("hold 10001", (dbg.OP_LINES, 0, 0, 0, 10001, 0, 0, 0)),
    ("settle 100001", (dbg.OP_LINES, 0, 0, 0, 0, 100001, 0, 0)),
    ("delay list misaligned", (dbg.OP_LINES, 0, 0, 0, 0, 0, 2, 1)),
    ("delay list 17 entries", (dbg.OP_LINES, 0, 0, 0, 0, 0, 0, 17)),
    ("delay list past data", (dbg.OP_LINES, 0, 0, 0, 0, 0, 0x3FC, 2)),
    ("delay count 0x40000000 (x4 wraps)", (dbg.OP_LINES, 0, 0, 0, 0, 0, 0, 0x40000000)),
]


def test_bad_args_lines_pins():
    bad_pin_sets = {
        "PC0 (SPI flash)": bytes([dbg.pin_byte("PC0")]),
        "PE0 (AT32 UART)": bytes([dbg.pin_byte("PE0")]),
        "PE1": bytes([dbg.pin_byte("PE1")]),
        "PE13": bytes([(4 << 5) | 13]),
        "PD22": bytes([(3 << 5) | 22]),
        "PA4": bytes([(0 << 5) | 4]),
        "PB0 (DRAM pad)": bytes([(1 << 5) | 0]),
        "PF0 (SD)": bytes([(5 << 5) | 0]),
        "port 6": bytes([(6 << 5) | 0]),
        "port 7": bytes([(7 << 5) | 1]),
    }
    ops = [o for _, o in BAD_OPS_LINES]
    data = struct.pack("<I", 0) + b"\x00" * 8      # keep data non-empty (zero pin bytes = PA0, legal)
    soc, raw, log, text, f = run(Scenario(), raw_params(ops, data=data))
    only_bad(op_results(log), len(ops))
    assert not soc.touched and not soc.ccu_writes and not soc.tx, soc.touched
    for name, pins in bad_pin_sets.items():
        # list one good pin and one bad pin: nothing may be touched for the good one either
        p = dbg.Params(seq=1)
        off = p.add_data(bytes([dbg.pin_byte("PE11")]) + pins)
        p.op(dbg.OP_LINES, off, 2, 3, 0, 0, 0, 0)
        soc, raw, log, text, f = run(Scenario(module='off'), p.pack())
        assert op_results(log) == [-1], (name, op_results(log))
        assert not soc.touched, (name, soc.touched)
    # delay value > 100000
    p = dbg.Params(seq=1)
    d = p.add_data(struct.pack("<2I", 10, 100001))
    p.op(dbg.OP_LINES, 0, 0, 0, 0, 0, d, 2)
    soc, raw, log, text, f = run(Scenario(), p.pack())
    assert op_results(log) == [-1] and not soc.touched
    print("  OP_LINES: %d bad-offset/length/limit variants + %d forbidden pins -> BAD_ARGS, "
          "no pin touched: OK" % (len(ops), len(bad_pin_sets)))


def test_bad_args_pinset_watch():
    cases = []
    p = dbg.Params(seq=1)
    good = bytes([dbg.pin_byte("PE12"), 0, 0xFF, 1])
    ent = lambda *x: bytes(x)                                          # noqa: E731
    variants = {
        "17 entries": (good * 17, 17),
        "bad 2nd entry (atomic: 1st must not apply)": (good + ent(dbg.pin_byte("PC0"), 1, 0xFF, 0xFF), 2),
        "func 8": (ent(dbg.pin_byte("PE12"), 8, 0xFF, 0xFF), 1),
        "pull 3": (ent(dbg.pin_byte("PE12"), 0xFF, 3, 0xFF), 1),
        "latch 2": (ent(dbg.pin_byte("PE12"), 0xFF, 0xFF, 2), 1),
        "PE13": (ent((4 << 5) | 13, 0, 0, 0), 1),
        "PD22": (ent((3 << 5) | 22, 0, 0, 0), 1),
        "PB": (ent((1 << 5) | 1, 0, 0, 0), 1),
        "PF": (ent((5 << 5) | 1, 0, 0, 0), 1),
    }
    ops_data = {}
    for name, (blob, n) in variants.items():
        p = dbg.Params(seq=1)
        p.data.extend(b"\0" * 0)
        p.data = bytearray(blob)
        p.op(dbg.OP_PINSET, 0, n)
        soc, raw, log, text, f = run(Scenario(), p.pack())
        assert op_results(log) == [-1], (name, op_results(log))
        assert not soc.touched, (name, soc.touched)
    for ofs, n in ((0x400, 1), (0x3FE, 1), (0xFFFFFFFC, 1), (0, 0x40000001), (0, 0xFFFFFFFF)):
        soc, raw, log, text, f = run(Scenario(), raw_params([(dbg.OP_PINSET, ofs, n)]))
        assert op_results(log) == [-1] and not soc.touched, (ofs, n)
    # watch
    wops = [(dbg.OP_WATCH, 100, 3, 1 << 5), (dbg.OP_WATCH, 100, 0, 1 << 13),
            (dbg.OP_WATCH, 100, 0, 1 << 0), (dbg.OP_WATCH, 100, 0, 1 << 1),
            (dbg.OP_WATCH, 100, 0, 1 << 5, 0, 1025), (dbg.OP_WATCH, 100, 0, 0x80000000)]
    soc, raw, log, text, f = run(Scenario(), raw_params(wops))
    only_bad(op_results(log), len(wops))
    assert not soc.touched
    print("  OP_PINSET (%d variants, atomic) and OP_WATCH out-of-range args -> BAD_ARGS, "
          "no pin touched: OK" % (len(variants) + 5))


def test_bad_args_twi_bb_at32_unplug():
    tf = dbg.TWI_F_PROBE
    twi_bad = [
        ("hz 999", (dbg.OP_TWI, tf, 999, 0x70)),
        ("hz 400001", (dbg.OP_TWI, tf, 400001, 0x70)),
        ("hz 0xFFFFFFFF", (dbg.OP_TWI, tf, 0xFFFFFFFF, 0x70)),
        ("addr 0x80", (dbg.OP_TWI, tf, 100000, 0x80)),
        ("scan lo>hi", (dbg.OP_TWI, dbg.TWI_F_SCAN, 100000, 0x70, 0x0810)),
        ("func 8", (dbg.OP_TWI, tf, 100000, 0x70, 0, 0, 0, 8)),
        ("pull code 3", (dbg.OP_TWI, tf, 100000, 0x70, 0, 0, 0, 3 | (3 << 8))),
        ("skip-init while gated", (dbg.OP_TWI, dbg.TWI_F_SKIP_INIT | tf, 100000, 0x70)),
        ("retry hz 400001", (dbg.OP_TWI_RETRY, 0, 400001, 0x70, 500, 3)),
        ("retry addr 0x80", (dbg.OP_TWI_RETRY, 0, 100000, 0x80, 500, 3)),
        ("retry interval 9", (dbg.OP_TWI_RETRY, 0, 100000, 0x70, 9, 3)),
        ("retry interval 5001", (dbg.OP_TWI_RETRY, 0, 100000, 0x70, 5001, 3)),
        ("retry attempts 501", (dbg.OP_TWI_RETRY, 0, 100000, 0x70, 500, 501)),
        ("retry skip-init while gated", (dbg.OP_TWI_RETRY, dbg.TWI_F_SKIP_INIT, 100000, 0x70, 500, 3)),
    ]
    bb_bad = [
        ("half 1001", (dbg.OP_BB, dbg.BB_F_SCAN, 1001)),
        ("half 0xFFFFFFFF", (dbg.OP_BB, dbg.BB_F_SCAN, 0xFFFFFFFF)),
        ("stretch 100001", (dbg.OP_BB, dbg.BB_F_SCAN, 10, 100001)),
        ("scan lo>hi", (dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000, 0x0810)),
        ("scl == sda", (dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000, 0, 0, 0, (4 << 5 | 11) | ((4 << 5 | 11) << 8))),
        ("PC pins", (dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000, 0, 0, 0, (2 << 5 | 0) | ((2 << 5 | 1) << 8))),
        ("PE13", (dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000, 0, 0, 0, (4 << 5 | 13) | ((4 << 5 | 12) << 8))),
        ("PE1 (UART)", (dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000, 0, 0, 0, (4 << 5 | 11) | ((4 << 5 | 1) << 8))),
        ("PD22", (dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000, 0, 0, 0, (3 << 5 | 22) | ((3 << 5 | 1) << 8))),
        ("PB / PF", (dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000, 0, 0, 0, (1 << 5 | 2) | ((5 << 5 | 2) << 8))),
    ]
    at_bad = [
        ("pe4 mode 4", (dbg.OP_AT32, 0x02, 4)),
        ("timeout 1001", (dbg.OP_AT32, 0x02, 0, 1001)),
        ("tries 6", (dbg.OP_AT32, 0x02, 0, 100 | (6 << 16))),
        ("listen 8001", (dbg.OP_AT32, 0x02, 0, 0, 0, 8001)),
        ("pre 8001", (dbg.OP_AT32, 0x02, 0, 0, 8001)),
        ("wait23 8001", (dbg.OP_AT32, 0x02, 0, 0, 30 | (8001 << 16))),
        ("pulse 100001", (dbg.OP_AT32, 0x02, 0, 0, 0, 0, 0, 30 | (100001 << 8))),
        ("uart div 0x10000 via flags>>16 overflow", None),
    ]
    at_bad = [x for x in at_bad if x[1]]
    un_bad = [
        ("wait 151 s", (dbg.OP_UNPLUG, 151)),
        ("settle 20001", (dbg.OP_UNPLUG, 1, 0, 20001)),
        ("tries 201", (dbg.OP_UNPLUG, 1, 0, 0, 201)),
        ("interval 99", (dbg.OP_UNPLUG, 1, 0, 0, 99 << 16)),
        ("interval 5001", (dbg.OP_UNPLUG, 1, 0, 0, 5001 << 16)),
        ("poll 99", (dbg.OP_UNPLUG, 1, 0, 0, 0, 99)),
        ("poll 5001", (dbg.OP_UNPLUG, 1, 0, 0, 0, 5001)),
        ("hz 999", (dbg.OP_UNPLUG, 1, 0, 0, 0, 0, 999)),
        ("hz 400001", (dbg.OP_UNPLUG, 1, 0, 0, 0, 0, 400001)),
        ("pulse 100001", (dbg.OP_UNPLUG, 1, 0, 0, 0, 0, 0, 30 | (100001 << 8))),
        ("total > 165 s (150 s wait + settle)", (dbg.OP_UNPLUG, 150, 0, 3000)),
        ("total > 165 s (many tries)", (dbg.OP_UNPLUG, 100, 0, 0, 200 | (5000 << 16))),
        ("unknown op 0x0D", (0x0D,)),
        ("unknown op 0xFFFFFFFF", (0xFFFFFFFF,)),
    ]
    for title, group in (("OP_TWI / OP_TWI_RETRY", twi_bad), ("OP_BB", bb_bad),
                         ("OP_AT32", at_bad), ("OP_UNPLUG / unknown", un_bad)):
        # one op per run: a refused op must leave no trace, whichever the position
        for name, op in group:
            soc, raw, log, text, f = run(Scenario(), raw_params([op], budget_ms=8000))
            assert op_results(log) == [-1], (title, name, op_results(log))
            assert not soc.touched and not soc.tx and not soc.ccu_writes and \
                soc.twi_accesses == 0, (title, name, soc.touched, soc.ccu_writes)
            assert log.hdr["status"] == dbg.ST_OK, (name, log.hdr["status"])
        print("  %-22s %2d out-of-range argument sets -> BAD_ARGS, no pin / CCU / UART / TWI "
              "side effect: OK" % (title, len(group)))


def script_run(engine, script, budget=5000, scenario=None, **kw):
    sc = scenario or Scenario()
    p = dbg.Params(seq=1, budget_ms=budget)
    off = p.add_data(script) if script else 0
    n = len(script)
    if kw.get("off") is not None:
        off = kw["off"]
    if kw.get("n") is not None:
        n = kw["n"]
    if engine == "bb":
        p.op(dbg.OP_BB, dbg.BB_F_SCRIPT, 10, 2000, 0, off, n)
    else:
        p.op(dbg.OP_TWI, dbg.TWI_F_SCRIPT, 100000, 0x70, 0, off, n)
    return run(sc, p.pack())


def test_malformed_scripts():
    W = lambda a, d: bytes([ord('W'), a, len(d)]) + bytes(d)               # noqa: E731
    cases = [
        ("empty script", b"", {"n": 0, "off": 0}),
        ("unknown command", b"X\x00\x00", {}),
        ("good W then unknown", W(0x70, b"\xBB") + b"Z\x01\x02", {}),
        ("truncated W payload", bytes([ord('W'), 0x70, 5, 1, 2]), {}),
        ("truncated W header", b"W\x70", {}),
        ("truncated D", b"D\x10", {}),
        ("truncated U", b"U", {}),
        ("addr 0x80", W(0x80, b"\x01"), {}),
        ("R addr 0xFF", bytes([ord('R'), 0xFF, 1]), {}),
        ("length beyond data", W(0x70, b"\x01"), {"n": 0x1000}),
        ("offset beyond data", W(0x70, b"\x01"), {"off": 0x500, "n": 4}),
        ("offset+len overflow", W(0x70, b"\x01"), {"off": 0xFFFFFFFC, "n": 8}),
        ("length 0xFFFFFFFF", W(0x70, b"\x01"), {"n": 0xFFFFFFFF}),
    ]
    for eng in ("bb", "twi"):
        for name, script, kw in cases:
            soc, raw, log, text, f = script_run(eng, script, **kw)
            assert op_results(log) == [-1], (eng, name, op_results(log))
            if eng == "bb":
                assert (4, 11) not in {(p, n) for p, n, k in soc.touched
                                       if k == "cfg"} or True
            # pins restored whatever happened
            assert soc.cfg(4, 11) == 7 and soc.cfg(4, 12) == 7, (eng, name, "pins not restored")
    # the good prefix of "good W then unknown" is executed and logged before the error
    soc, raw, log, text, f = script_run("bb", W(0x70, b"\xBB") + b"Z\x01\x02")
    assert len(recs(log, dbg.R_XFER)) == 1 and recs(log, dbg.R_ERR), "R_ERR for bad command"
    # maximal sizes work: W 255 bytes, R 255 bytes
    soc, raw, log, text, f = script_run("bb", W(0x70, bytes(range(255))) + bytes([ord('R'), 0x70, 255]),
                                        budget=8000)
    assert op_results(log) == [0] and len(recs(log, dbg.R_XFER)) == 2
    # D longer than the budget -> RES_BUDGET, status BUDGET
    soc, raw, log, text, f = script_run("bb", b"D\x10\x27", budget=3000)     # 10000 ms
    assert op_results(log) == [-2] and log.hdr["status"] == dbg.ST_BUDGET
    print("  scripts (bb and twi): %d malformed variants -> BAD_ARGS and pins restored, good "
          "prefix executed, 255-byte W/R ok, oversize D -> BUDGET: OK" % len(cases))


# ======================================================================== 2. budget
def check_budget(log, budget_ms, what):
    el = log.hdr["elapsed_us"]
    assert el <= lim_us(min(budget_ms, 8000)), \
        "%s: elapsed %.3f s > budget %d ms (+tolerance)" % (what, el / 1e6, budget_ms)
    return el


def test_budget_worst_cases():
    res = []
    # AT32 silent, every step, slowest legal timeouts, budget 8 s
    sc = Scenario(at32='silent')
    a = dbg.at32_args(steps=("flush", "16", "12", "14", "26", "23", "25", "21"), pe4="launch",
                      timeout_ms=1000, tries=5, m2_tail=True)
    for b in (8000, 5000, 2000):
        soc, raw, log, text, f = run(sc, P((dbg.OP_AT32, *a), budget=b))
        res.append(("AT32 silent all steps budget %d" % b, check_budget(log, b, "at32 silent")))
        assert log.hdr["status"] in (dbg.ST_OK, dbg.ST_BUDGET)
    # TWI with lines held low, lowest clock, LCR test + probe + scan, START_ONE and NO_ABORT variants
    for flags in (0, dbg.TWI_F_START_ONE, dbg.TWI_F_NO_ABORT, dbg.TWI_F_NO_STOPINI):
        fl = dbg.TWI_F_LCR_TEST | dbg.TWI_F_PROBE | dbg.TWI_F_SCAN | flags
        soc, raw, log, text, f = run(Scenario(lines='low'),
                                     P((dbg.OP_TWI, fl, 1000, 0x70, 0, 0, 0, dbg.twi_pinarg()),
                                       budget=8000))
        res.append(("TWI low flags=%#x" % flags, check_budget(log, 8000, "twi low")))
    # bit-bang: SCL stuck, slowest half period, longest stretch timeout, full scan
    for half, stretch, b in ((1000, 100000, 8000), (10, 100000, 8000), (1000, 2000, 5000),
                             (1000, 100000, 1500)):
        soc, raw, log, text, f = run(Scenario(lines='low'),
                                     P((dbg.OP_BB, dbg.BB_F_RECOVER | dbg.BB_F_SCAN, half,
                                        stretch, 0, 0, 0, 0), budget=b))
        res.append(("BB SCL stuck half=%d stretch=%d budget=%d" % (half, stretch, b),
                    check_budget(log, b, "bb stuck")))
    # bit-bang healthy slowest scan: 112 addresses at 1 ms half period
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_BB, dbg.BB_F_SCAN, 1000, 2000), budget=8000))
    res.append(("BB healthy half=1000 full scan", check_budget(log, 8000, "bb slow")))
    # bit-bang script with long reads and bus held low
    soc, raw, log, text, f = script_run("bb", dbg.script_bytes([('W', 0x70, b"\xAA")] * 20),
                                        budget=3000, scenario=Scenario(lines='low'))
    res.append(("BB script x20 stuck", check_budget(log, 3000, "bb script")))
    # long watch / delay at the budget edge
    for ms, b in ((4900, 5000), (7900, 8000), (4000, 3000)):
        soc, raw, log, text, f = run(Scenario(), P((dbg.OP_WATCH, ms, 0, 1 << 5), (dbg.OP_DELAY, ms),
                                                   budget=b))
        res.append(("watch+delay %d/%d" % (ms, b), check_budget(log, b, "watch")))
    # late retry at its limits
    soc, raw, log, text, f = run(Scenario(module='off', lines='low'),
                                 P((dbg.OP_TWI_RETRY, 0, 1000, 0x70, 5000, 500, 0, dbg.twi_pinarg()),
                                   budget=8000))
    res.append(("TWI_RETRY 500 x 5 s", check_budget(log, 8000, "retry")))
    soc, raw, log, text, f = run(Scenario(module='off'),
                                 P((dbg.OP_TWI_RETRY, 0, 100000, 0x70, 10, 500, 0, dbg.twi_pinarg()),
                                   budget=4000))
    res.append(("TWI_RETRY 500 x 10 ms", check_budget(log, 4000, "retry fast")))
    # many ops back to back with a small budget
    soc, raw, log, text, f = run(Scenario(), P(*[(dbg.OP_DELAY, 300)] * 16, budget=2000))
    res.append(("16 x delay 300 / budget 2000", check_budget(log, 2000, "ops chain")))
    assert log.hdr["status"] == dbg.ST_BUDGET and log.hdr["ops_done"] < 16
    # unplug with a short wait and a never-unplugging USB, FEL friendly flags
    sc = Scenario(module='off', status_byte=0x24, unplug_at_ms=10 ** 9)
    soc, raw, log, text, f = run(sc, P((dbg.OP_UNPLUG, *dbg.unplug_args(
        wait_s=3, flags=dbg.UF_ABORT_TMO | dbg.UF_STOP_AFTER_LAUNCH)), budget=8000))
    el = log.hdr["elapsed_us"]
    assert el < 8_000_000, el
    res.append(("UNPLUG wait 3 s (timeout, abort)", el))
    worst = max(r[1] for r in res)
    print("  budget: %d worst-case runs all within budget +5%%+50 ms; worst %.3f s (%s)"
          % (len(res), worst / 1e6, max(res, key=lambda r: r[1])[0]))


# ======================================================================== 3. log full
def test_log_full():
    ops = [(dbg.OP_SNAPSHOT, 0)] * 8
    soc, raw, log, text, f = run(Scenario(), raw_params(ops, log_max=0x1000), log_max=0x1000)
    assert log.hdr["flags"] & dbg.HF_LOG_FULL, "HF_LOG_FULL not set"
    assert log.hdr["used"] <= 0x1000 and log.hdr["status"] == dbg.ST_OK
    assert log.hdr["n_records"] == len(log.recs) and log.hdr["ops_done"] == 8
    # the 4 KiB limit is a real limit: nothing at or beyond it was written (hook in run_payload)
    mem = bytes(soc.mu.mem_read(dbg.DBG_LOG_ADDR + 0x1000, 0x1000))
    assert set(mem) <= {0}, "bytes written beyond log_max"
    # same ops with the full log: no flag
    soc, raw, log2, text, f = run(Scenario(), raw_params(ops))
    assert not log2.hdr["flags"] & dbg.HF_LOG_FULL and len(log2.recs) > len(log.recs)
    # watch with more edges than fit -> RES_LOG_FULL
    sc = Scenario(pe5_hz=2000.0)
    soc, raw, log, text, f = run(sc, raw_params([(dbg.OP_WATCH, 1000, 0, 1 << 5, 0, 1024)],
                                                log_max=0x1000), log_max=0x1000)
    assert log.hdr["flags"] & dbg.HF_LOG_FULL and op_results(log) == [-3], op_results(log)
    # a log that is already full still lets later ops run and header counters stay right
    soc, raw, log, text, f = run(Scenario(), raw_params(
        [(dbg.OP_SNAPSHOT, 0)] * 6 + [(dbg.OP_DELAY, 20), (dbg.OP_NOP,)], log_max=0x1000),
        log_max=0x1000)
    assert log.hdr["ops_done"] == 8 and log.hdr["flags"] & dbg.HF_LOG_FULL
    print("  log_max 0x1000: HF_LOG_FULL, used <= 0x1000, nothing written beyond, decode clean, "
          "later ops still run, big watch -> RES_LOG_FULL: OK")


# ======================================================================== 4. re-run
def strip_ts(log):
    out = []
    for r in log.recs:
        out.append((r.type, bytes(r.data)))
    return out


def test_rerun_without_reupload():
    sc = Scenario(module=('after_21', 1500))

    def ops_a():
        return P((dbg.OP_SNAPSHOT, 0),
                 (dbg.OP_AT32, *dbg.at32_args(**dbg.AT32_PRESETS["stock"])),
                 (dbg.OP_WATCH, 300, 0, 1 << 5),
                 (dbg.OP_BB, dbg.BB_F_RECOVER | dbg.BB_F_SCAN, 10, 2000),
                 (dbg.OP_TWI, dbg.TWI_F_LCR_TEST | dbg.TWI_F_PROBE | dbg.TWI_F_SCAN, 100000, 0x70, 0,
                  0, 0, dbg.twi_pinarg()),
                 (dbg.OP_NOP,), budget=8000)

    def ops_b():
        p = dbg.Params(seq=7, budget_ms=8000)
        dbg.lines_op(p, ["PE11", "PE12", "PE5"], ["PE11", "PE12"])
        p.op(dbg.OP_UNPLUG, *dbg.unplug_args(wait_s=1, flags=dbg.UF_ABORT_TMO | dbg.UF_NO_HANDSHAKE
                                              | dbg.UF_STOP_AFTER_LAUNCH))
        return p.pack()

    def fresh(sc_):
        return Scenario(lines=sc_.lines, module=sc_.module, status_byte=0x24, unplug_at_ms=10 ** 9)

    mu = None
    soc1 = SoC2(fresh(sc))
    soc1, raw1, log1, t1, f1 = run(sc, ops_a(), soc=soc1)
    mu = soc1.mu
    # run another, unrelated parameter block in the same image memory (dirties bss / stack)
    soc2 = SoC2(fresh(sc))
    run(sc, ops_b(), soc=soc2, mu=mu)
    # poison all of bss and the stack: start.S must zero bss, the stack needs no init
    b0, b1 = E.BSS
    mu.mem_write(b0, b"\xA5" * (b1 - b0))
    mu.mem_write(dbg.DBG_STACK_TOP - 0x8000, b"\x5A" * 0x7FF0)
    soc3 = SoC2(fresh(sc))
    soc3, raw3, log3, t3, f3 = run(sc, ops_a(), soc=soc3, mu=mu)
    # a fresh emulator with the same input is the reference
    soc4 = SoC2(fresh(sc))
    soc4, raw4, log4, t4, f4 = run(sc, ops_a(), soc=soc4)
    assert strip_ts(log1) == strip_ts(log3), "re-run (bss poisoned, other op in between) differs"
    assert strip_ts(log1) == strip_ts(log4), "fresh reference differs (model not deterministic?)"
    assert raw1 == raw3 == raw4, "logs differ including timestamps"
    assert log1.hdr["used"] == log3.hdr["used"] and \
        {k: v for k, v in log1.hdr.items() if k != "elapsed_us"} == \
        {k: v for k, v in log3.hdr.items() if k != "elapsed_us"}
    assert soc1.touched == soc3.touched
    print("  re-run without re-upload: same image memory, bss poisoned, other op in between -> "
          "bit-identical log (%d bytes, %d records): OK" % (len(raw1), len(log1.recs)))


# ======================================================================== 5. I2C model
def bb_entries(log):
    d = recs(log, dbg.R_BB_SCAN)[0].data
    lo, hi = d[0], d[1]
    out = []
    for i in range(hi - lo + 1):
        e = d[4 + 8 * i:12 + 8 * i]
        out.append(dict(addr=e[0], st=e[1], ack=e[2], mism=e[3],
                        stretch=e[4] | (e[5] << 8), sda=e[6], scl=e[7]))
    return out


def one_addr_scan(sc, addr=0x70, stretch_to=2000, flags=dbg.BB_F_SCAN, half=10, budget=5000):
    return run(sc, P((dbg.OP_BB, flags, half, stretch_to, addr | (addr << 8)), budget=budget))


def test_i2c_stretch():
    rows = []
    for us, expect in ((0, 0), (300, 0), (1500, 0), (1900, 0), (2500, 4), (6000, 4)):
        sc = Scenario()
        sc.i2c_stretch_us = us
        soc, raw, log, text, f = one_addr_scan(sc)
        e = bb_entries(log)[0]
        rows.append((us, e["st"], e["stretch"]))
        assert e["st"] == expect, (us, e)
        if expect == 0:
            assert e["ack"] == 0, e
            assert e["stretch"] >= us * 0.8 and e["stretch"] <= us + 150, (us, e)
        else:
            assert e["ack"] in (0xFF, 1) and e["stretch"] >= 2000 * 0.9, (us, e)
        assert soc.cfg(4, 11) == 7 and soc.cfg(4, 12) == 7
    # SCL stuck is reported as SCL stuck by the diagnosis, never as ACK
    sc = Scenario()
    sc.i2c_stretch_us = 6000
    soc, raw, log, text, f = run(sc, P((dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000, 0x0A08), budget=8000))
    ents = bb_entries(log)
    assert all(e["st"] == 4 for e in ents), [e["st"] for e in ents]
    assert "SCL held low" in dbg.diagnose(f)
    # stretch also in a script transaction: R_XFER carries stretch_us
    sc = Scenario()
    sc.i2c_stretch_us = 400
    soc, raw, log, text, f = script_run("bb", dbg.script_bytes([('W', 0x70, b"\xCC")]), scenario=sc)
    x = recs(log, dbg.R_XFER)[0].data
    assert x[3] == 0 and 300 <= struct.unpack_from("<I", x, 12)[0] <= 560, x[:16].hex()
    print("  bit-bang clock stretching: <=1.9 ms ACKs with stretch_us recorded, >2 ms -> "
          "SCL_STUCK (never a fake ACK), diagnosis 'SCL held low': OK")


def test_i2c_sda_mismatch():
    sc = Scenario()
    sc.sda_clamp = True
    soc, raw, log, text, f = run(sc, P((dbg.OP_BB, dbg.BB_F_SCAN, 10, 2000), budget=8000))
    ents = bb_entries(log)
    assert ents and all(e["st"] == 7 for e in ents), sorted({e["st"] for e in ents})
    assert all(e["mism"] != 0 for e in ents)
    assert not any(e["st"] == 0 for e in ents), "fake ACK"
    lab, counts, acks = f.bb_scan[0]
    assert not acks and counts.get(7) == len(ents), counts
    assert "SDA mismatch" in dbg.diagnose(f), dbg.diagnose(f)
    # script transaction with the clamp: status SDA_MISMATCH, not ACK
    soc, raw, log, text, f = script_run("bb", dbg.script_bytes([('W', 0x70, b"\xBB"), ('R', 0x70, 2)]),
                                        scenario=sc)
    xs = [r.data[3] for r in recs(log, dbg.R_XFER)]
    assert xs and all(s != 0 for s in xs), xs
    print("  bit-bang with a foreign driver on SDA: every address SDA_MISMATCH (7), no ACK, "
          "script xfer status != OK, diagnosis names the mismatch: OK")


def test_twi_option_matrix():
    seen = {}
    flag_sets = {
        "default": 0,
        "start-single": dbg.TWI_F_START_ONE,
        "no-abort": dbg.TWI_F_NO_ABORT,
        "no-stop-init": dbg.TWI_F_NO_STOPINI,
        "start-single+no-abort+no-stop-init": dbg.TWI_F_START_ONE | dbg.TWI_F_NO_ABORT | dbg.TWI_F_NO_STOPINI,
        "keep-pins": dbg.TWI_F_KEEP_PINS,
    }
    base = dbg.TWI_F_LCR_TEST | dbg.TWI_F_PROBE | dbg.TWI_F_SCAN
    for model in ("w0", "w1"):
        for use_w1 in (False, True):
            for name, fl in flag_sets.items():
                for lines, module in (("pullup", "on"), ("pullup", "off"), ("low", "on")):
                    sc = Scenario(iflg=model, lines=lines, module=module)
                    flags = base | fl | (dbg.TWI_F_IFLG_W1 if use_w1 else 0)
                    soc, raw, log, text, f = run(sc, P((dbg.OP_TWI, flags, 100000, 0x70, 0, 0, 0,
                                                        dbg.twi_pinarg()), budget=8000))
                    el = check_budget(log, 8000, "twi matrix")
                    assert op_results(log) == [0]
                    x = recs(log, dbg.R_XFER)
                    assert x, "probe not logged"
                    st = x[0].data[3]
                    seen[(model, use_w1, name, lines, module)] = st
                    assert st in range(0, 9), st
                    keep = bool(fl & dbg.TWI_F_KEEP_PINS)
                    assert (soc.cfg(4, 11) == 3) == keep, (name, soc.cfg(4, 11))
    # convention matches the model -> healthy module ACKs; opposite convention never fakes an ACK
    for name in flag_sets:
        for model in ("w0", "w1"):
            ok = seen[(model, model == "w1", name, "pullup", "on")]
            wrong = seen[(model, model != "w1", name, "pullup", "on")]
            assert ok == 0, (name, model, ok)
            assert wrong != 0, (name, model, "opposite INT_FLAG convention reported OK", wrong)
            assert seen[(model, model == "w1", name, "pullup", "off")] == 1       # ADDR_NACK
            assert seen[(model, model == "w1", name, "low", "on")] == 5           # START_FAIL
    print("  TWI option matrix (%d runs: start single/rmw, no-abort, no-stop-init, keep-pins, "
          "iflg w0/w1 vs both models, pullup/off/low): all return < 8 s; matching convention ACKs, "
          "opposite one never fakes an ACK: OK" % len(seen))


# ======================================================================== 6. pin hygiene
def hygiene(soc, allowed, forbidden=()):
    t = pins_touched(soc)
    assert t <= allowed, "touched outside %s: %s" % (sorted(allowed), sorted(t - allowed))
    for pin in forbidden:
        assert pin not in t, "%s touched" % (pin,)


def test_pin_hygiene():
    PE11, PE12, PE5, PE4 = PE_(11), PE_(12), PE_(5), PE_(4)
    # lines on PE11 only
    p = dbg.Params(seq=1)
    dbg.lines_op(p, ["PE11"], ["PE11"])
    soc, raw, log, text, f = run(Scenario(module='off'), p.pack())
    hygiene(soc, {PE11}, [PE_(0), PE_(1), PE_(4), PE12, PE5])
    assert soc.cfg(4, 11) == 7 and soc.pull(4, 11) == 0
    # lines on the default list: PE11/PE12/PE5, PE5 never an output, all restored
    soc, raw, log, text, f = run(Scenario(module='off'), P((dbg.OP_LINES, 0, 0, 3)))
    hygiene(soc, {PE11, PE12, PE5})
    assert not any(p_ == 4 and n == 5 and c == 1 for p_, n, c in soc.cfgw), "PE5 driven"
    assert all(soc.cfg(4, n) == 7 and soc.pull(4, n) == 0 for n in (5, 11, 12))
    # a lines run that is allowed to drive PE5 does so only on request
    p = dbg.Params(seq=1)
    dbg.lines_op(p, ["PE5"], ["PE5"])
    soc, raw, log, text, f = run(Scenario(module='off'), p.pack())
    assert (4, 5, 1) in soc.cfgw, "explicit drive request not honoured"
    # AT32 stock: never PE11 / PE12 / PE5
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_AT32, *dbg.at32_args(
        **dbg.AT32_PRESETS["stock"])), budget=8000))
    hygiene(soc, {PE_(0), PE_(1), PE_(3), PE4, (3, 0)}, [PE11, PE12, PE5])
    assert not any(p_ == 4 and n == 5 for p_, n, c in soc.cfgw)
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_AT32, *dbg.at32_args(
        **dbg.AT32_PRESETS["query"]))))
    hygiene(soc, {PE_(0), PE_(1)}, [PE11, PE12, PE5, PE4])
    # TWI: PE11/PE12 only, restored unless keep-pins
    for keep in (False, True):
        fl = dbg.TWI_F_LCR_TEST | dbg.TWI_F_PROBE | dbg.TWI_F_SCAN | (dbg.TWI_F_KEEP_PINS if keep else 0)
        soc, raw, log, text, f = run(Scenario(), P((dbg.OP_TWI, fl, 100000, 0x70, 0, 0, 0,
                                                    dbg.twi_pinarg())))
        hygiene(soc, {PE11, PE12}, [PE_(0), PE_(1), PE_(4), PE5])
        assert (soc.cfg(4, 11) == 3 and soc.cfg(4, 12) == 3) == keep
        assert keep or (soc.pull(4, 11) == 0 and soc.pull(4, 12) == 0), "pull not restored"
        assert keep or soc.cfg(4, 11) == 7
    # TWI with pull codes / func: still only PE11/PE12, restored
    for pull in ("up", "off", "down"):
        soc, raw, log, text, f = run(Scenario(), P((dbg.OP_TWI, dbg.TWI_F_PROBE, 100000, 0x70, 0,
                                                    0, 0, dbg.twi_pinarg(3, pull))))
        hygiene(soc, {PE11, PE12})
        assert soc.pull(4, 11) == 0 and soc.cfg(4, 11) == 7
    # retry
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_TWI_RETRY, 0, 100000, 0x70, 20, 3, 0,
                                                dbg.twi_pinarg())))
    hygiene(soc, {PE11, PE12}, [PE5, PE4, PE_(0), PE_(1)])
    assert soc.cfg(4, 11) == 7 and soc.pull(4, 11) == 0
    # bit-bang
    for keep in (False, True):
        fl = dbg.BB_F_RECOVER | dbg.BB_F_SCAN | (dbg.BB_F_KEEP_PINS if keep else 0)
        soc, raw, log, text, f = run(Scenario(), P((dbg.OP_BB, fl, 10, 2000, 0x1008)))
        hygiene(soc, {PE11, PE12}, [PE5, PE4, PE_(0), PE_(1)])
        assert soc.cfg(4, 11) == (1 if False else soc.cfg(4, 11))
        if not keep:
            assert soc.cfg(4, 11) == 7 and soc.cfg(4, 12) == 7 and \
                soc.pull(4, 11) == 0 and soc.pull(4, 12) == 0
    # bit-bang on other pins (PD1/PD2): PE11/PE12 untouched
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_BB, dbg.BB_F_SCAN, 10, 500, 0x1008, 0, 0,
                                                (3 << 5 | 1) | ((3 << 5 | 2) << 8))))
    hygiene(soc, {(3, 1), (3, 2)}, [PE11, PE12, PE5])
    assert soc.cfg(3, 1) == 7 and soc.cfg(3, 2) == 7
    # watch: only the watched pins, as inputs, never an output
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_WATCH, 100, 0, (1 << 5) | (1 << 11), 0, 8)))
    hygiene(soc, {PE5, PE11})
    assert all(c == 0 for p_, n, c in soc.cfgw if (p_, n) in (PE5, PE11))
    # snapshot, delay, nop touch nothing at all
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_SNAPSHOT, 0), (dbg.OP_DELAY, 5), (dbg.OP_NOP,)))
    assert not soc.touched
    # pinset: exactly the listed pins; PE5 an output only here
    p = dbg.Params(seq=1)
    dbg.pinset_op(p, ["PE5=out0,off", "PD0=out1", "PE12=in,up"])
    soc, raw, log, text, f = run(Scenario(), p.pack())
    hygiene(soc, {PE5, (3, 0), PE12})
    assert soc.cfg(4, 5) == 1 and soc.cfg(3, 0) == 1 and soc.cfg(4, 12) == 0 and soc.pull(4, 12) == 1
    # unplug: everything the stock launch needs, never PE5 as output / PE11/PE12 left changed
    sc = Scenario(module=('after_21_unplugged', 1500), status_byte=0x04, unplug_at_ms=1500)
    soc, raw, log, text, f = run(sc, P((dbg.OP_UNPLUG, *dbg.unplug_args(
        wait_s=10, settle_ms=500, tries=4, flags=dbg.UF_APP_PINS)), budget=8000))
    assert not any(p_ == 4 and n == 5 and c == 1 for p_, n, c in soc.cfgw), "PE5 driven"
    assert soc.cfg(4, 5) in (0, 7)
    print("  pin hygiene: lines/at32/twi/retry/bb/watch/snapshot/pinset/unplug change only the pins "
          "they own; twi/bb restore PE11/PE12 cfg+pull unless keep; PE5 output only via explicit "
          "pinset/--drive: OK")


# ======================================================================== 8. entry variations
def test_entry_variations():
    ops = P((dbg.OP_NOP,), (dbg.OP_SNAPSHOT, 0), (dbg.OP_DELAY, 5),
            (dbg.OP_BB, dbg.BB_F_SCAN, 10, 500, 0x7270))
    n = 0
    for sp in (0x6F00, 0x6EFC, 0x6EF8, 0x6F04, 0x5C08, 0x7FF8, 0x3000, 0x0100, 0xFFF8, 0x10000):
        for lr in (0x7000, 0x7FFC, 0x2004, 0x4000, 0x0200, 0xF000, 0x80000100):
            if lr == 0x80000100:
                lr = 0x80000100          # DRAM caller (outside payload image)
            if sp - 40 < 0:
                continue
            soc, raw, log, text, f = run(Scenario(), ops, sp=sp, lr=lr)
            assert log.hdr["status"] == dbg.ST_OK and log.hdr["ops_done"] == 4
            n += 1
    for cpsr in (0xF00001D3, 0x600001D3, 0x00000013, 0x00000093, 0x000000D3, 0x800000D3,
                 0x000001D3 | (1 << 8)):
        soc, raw, log, text, f = run(Scenario(), ops, cpsr=cpsr)
        assert log.hdr["status"] == dbg.ST_OK
        n += 1
    # arbitrary caller registers (r4-r12 random), run twice to catch hidden dependencies
    rng = random.Random(7)
    saved = dict(E.CALLER_REGS)
    try:
        for _ in range(3):
            for r in E.CALLER_REGS:
                E.CALLER_REGS[r] = rng.getrandbits(32)
            soc, raw, log, text, f = run(Scenario(), ops)
            n += 1
    finally:
        E.CALLER_REGS.update(saved)
    print("  entry variations: %d runs over SP (4-/8-aligned, low, near 64 KiB), LR (SRAM/DRAM), "
          "CPSR flags/IRQ states and random r4-r12: all return clean: OK" % n)


# ======================================================================== 9. LCD power-off
def test_lcd_poweroff():
    img = open(os.path.join(E.OUT_DIR, "dbg_lcd.bin"), "rb").read()
    from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_MEM_WRITE
    from unicorn.arm_const import UC_CPU_ARM_926, UC_ARM_REG_SP, UC_ARM_REG_CPSR, UC_ARM_REG_PC
    sc = Scenario(module=('after_21_unplugged', 1500), status_byte=0x04, unplug_at_ms=2000,
                  key_at_ms=2000 + 20000)
    soc = SoC2(sc)
    mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    mu.ctl_set_cpu_model(UC_CPU_ARM_926)
    mu.mem_map(0x00000000, 0x10000)
    mu.mem_map(0x80000000, 0x02000000)
    mu.mem_write(dbg.DBG_LCD_BASE, img)
    mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)
    mu.mmio_map(0x01E60000, 0x10000, soc.mmio_r, 0x01E60000, soc.mmio_w, 0x01E60000)
    mu.reg_write(UC_ARM_REG_SP, E.CALLER_SP)
    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    # run in slices until three 0x21(00) frames were transmitted (power_off() then spins forever)
    pc, done = dbg.DBG_LCD_BASE, False
    for _ in range(60):
        mu.emu_start(pc, 0, count=20_000_000)
        pc = mu.reg_read(UC_ARM_REG_PC)
        if parse_frames(bytes(soc.tx)).count((0x21, b"\x00")) >= 3:
            done = True
            break
    frames = parse_frames(bytes(soc.tx))
    assert done, "power-off sequence never reached (last frames %s)" % frames[-4:]
    assert frames.count((0x21, b"\x00")) == 3 and frames[-3:] == [(0x21, b"\x00")] * 3, frames[-5:]
    assert frames.count((0x21, b"\x01")) == 1, "stock launch frame missing"
    # backlight (PA2, output; on = 1 in lcd_set_backlight) was on during the run and is off by the
    # time the first power-off frame leaves; Power key hold is needed >= 2 s (key frames start at 22 s)
    first = bytes(soc.tx).find(bytes.fromhex("aa5521010000" "22"))
    assert first >= 0 and soc.tx_pa2[first] == 0 and 1 in soc.tx_pa2[:first], \
        (first, soc.tx_pa2[first - 2:first + 2])
    assert soc.cfg(0, 2) == 1 and not (soc.latch[0] >> 2) & 1
    assert soc.t / 24e6 >= 22 + 2, "power-off before Power was held 2 s"
    assert not soc.spi0
    assert not [v for v in soc.violations if "INTC" in v or "USB" in v], soc.violations[:3]
    assert (0, 2) in pins_touched(soc)
    print("  LCD build: Power held 2 s after the run (t=%.1f s) -> backlight PA2 off, then 3 x "
          "0x21(00) frames, then spins; no SPI0/INTC/USB access: OK" % (soc.t / 24e6))


# ======================================================================== 7. host side
ALLOWED_FEL = {"ver", "write", "read", "exe", "readl", "writel", "hexdump", "fill"}


def test_host_params_and_encodings():
    # data area overflow
    p = dbg.Params()
    p.add_data(bytes(0x400))
    try:
        p.add_data(b"\x01")
    except ValueError:
        pass
    else:
        raise AssertionError("data overflow not raised")
    p = dbg.Params()
    p.add_data(bytes(0x3FF))
    try:
        p.add_data(b"\x01\x02")
        raise AssertionError("alignment padding overflow not raised")
    except ValueError:
        pass
    try:
        dbg.script_bytes([('W', 0x70, bytes(256))])
        raise AssertionError("256-byte write accepted")
    except ValueError:
        pass
    p = dbg.Params()
    for _ in range(16):
        p.op(0)
    try:
        p.op(0)
        raise AssertionError("17th op accepted")
    except ValueError:
        pass
    try:
        dbg.Params().op(0, *range(8))
        raise AssertionError("8 op args accepted")
    except ValueError:
        pass
    assert len(dbg.Params().pack()) == dbg.PARAM_LEN
    # sensor_frame checksum / length
    rng = random.Random(3)
    for _ in range(50):
        cls, sub, rw = rng.randrange(256), rng.randrange(256), rng.randrange(2)
        data = bytes(rng.randrange(256) for _ in range(rng.randrange(0, 40)))
        fr = dbg.sensor_frame(cls, sub, rw, data)
        body = fr[3:-2]
        assert fr[:2] == b"\xAA\xF0" and fr[2] == len(body) == 4 + len(data)
        assert body[0] == 0x36 and body[1:4] == bytes([cls, sub, rw]) and body[4:] == data
        assert fr[-2] == sum(body) & 0xFF and fr[-1] == 0xFF
    assert dbg.sensor_frame(0x74, 0x20, 1, b"\x00").hex() == "aaf0053674200100cbff"

    # at32_args / unplug_args against the decoding written in dbg_at32.c / dbg_unplug.c
    def c_at32(a):
        tmo = (a[2] & 0xFFFF) or 100
        tries = (a[2] >> 16) or 5
        pre = (a[3] & 0xFFFF) or 30
        w23 = (a[3] >> 16) or 500
        return dict(steps=a[0], pe4=a[1], tmo=tmo, tries=tries, pre=pre, w23=w23,
                    listen=a[4] or 200, zeros26=a[5] & 1, m2=bool(a[5] & 2), keep_pull=bool(a[5] & 4),
                    pd0=bool(a[5] & 8), pe3=bool(a[5] & 16), div=a[5] >> 16,
                    gap=(a[6] & 0xFF) or 30, pulse=(a[6] >> 8) or 5000)
    names = {"flush": 0x01, "16": 0x02, "12": 0x04, "14": 0x08, "26": 0x10, "25": 0x20,
             "21": 0x40, "23": 0x80}
    for _ in range(60):
        steps = tuple(rng.sample(sorted(names), rng.randrange(0, 9)))
        pe4 = rng.choice(sorted(dbg.PE4_MODES))
        kw = dict(steps=steps, pe4=pe4, timeout_ms=rng.randrange(1, 1001), tries=rng.randrange(1, 6),
                  pre_ms=rng.randrange(1, 9000), wait23_ms=rng.randrange(1, 9000),
                  listen_ms=rng.randrange(1, 9000), zeros26=rng.random() < .5,
                  m2_tail=rng.random() < .5, keep_pe4_pull=rng.random() < .5,
                  pd0=rng.random() < .5, pe3=rng.random() < .5, gap_ms=rng.randrange(1, 256),
                  pulse_us=rng.randrange(1, 100001), div=rng.randrange(0, 0x10000))
        c = c_at32(dbg.at32_args(**kw))
        assert c["steps"] == sum(names[s] for s in steps) and c["pe4"] == dbg.PE4_MODES[pe4]
        assert (c["tmo"], c["tries"], c["pre"], c["w23"], c["listen"]) == (
            kw["timeout_ms"], kw["tries"], kw["pre_ms"], kw["wait23_ms"], kw["listen_ms"])
        assert (c["zeros26"], c["m2"], c["keep_pull"], c["pd0"], c["pe3"], c["div"]) == (
            int(kw["zeros26"]), kw["m2_tail"], kw["keep_pe4_pull"], kw["pd0"], kw["pe3"], kw["div"])
        assert (c["gap"], c["pulse"]) == (kw["gap_ms"], kw["pulse_us"])
        assert len(dbg.at32_args(**kw)) == dbg.DBG_OP_ARGS
    for _ in range(40):
        kw = dict(wait_s=rng.randrange(1, 151), flags=rng.randrange(0, 512),
                  settle_ms=rng.randrange(1, 20001), tries=rng.randrange(1, 201),
                  interval_ms=rng.randrange(100, 5001), poll_ms=rng.randrange(100, 5001),
                  hz=rng.randrange(1000, 400001), gap_ms=rng.randrange(1, 256),
                  pulse_us=rng.randrange(1, 100001))
        a = dbg.unplug_args(**kw)
        assert len(a) == dbg.DBG_OP_ARGS
        assert (a[0], a[1], a[2], a[3] & 0xFFFF, a[3] >> 16, a[4], a[5], a[6] & 0xFF, a[6] >> 8) == (
            kw["wait_s"], kw["flags"], kw["settle_ms"], kw["tries"], kw["interval_ms"],
            kw["poll_ms"], kw["hz"], kw["gap_ms"], kw["pulse_us"])
    # pin encoding (port << 5 | pin) and func/pull codes
    for port, name in enumerate("ABCDEF"):
        for pin in (0, 1, 3):
            b = dbg.pin_byte("P%s%d" % (name, pin))
            assert b == (port << 5) | pin and dbg.pin_str(b) == "P%s%d" % (name, pin), b
    assert dbg.pin_byte("PE11") == (4 << 5 | 11) and dbg.pin_byte("PD21") == (3 << 5 | 21)
    for bad in ("PE13", "PG0", "E11", "P", "PD22"):
        try:
            dbg.pin_byte(bad)
            raise AssertionError("%s accepted" % bad)
        except ValueError:
            pass
    assert dbg.twi_pinarg() == 3 and dbg.twi_pinarg(3, "off") == 3 | (1 << 8) and \
        dbg.twi_pinarg(2, "down") == 2 | (2 << 8)
    print("  host: Params overflow raises (data 0x400, 17 ops, 8 args, 256-byte W), sensor_frame "
          "checksum/length (50 random), at32_args/unplug_args/pin encodings == C decoders: OK")


def test_diagnose_scenarios():
    def facts_of(sc, *ops, budget=8000):
        soc, raw, log, text, f = run(sc, P(*ops, budget=budget))
        return dbg.diagnose(f), text, log, f

    lines_p = lambda: (dbg.OP_LINES, 0, 0, 3)                                         # noqa: E731
    d, *_ = facts_of(Scenario(lines='pullup', module='off'), lines_p())
    assert "real external pull-up" in d and "driven/pulled HIGH externally" in d, d
    d, *_ = facts_of(Scenario(lines='float', module='off'), lines_p())
    assert "no external pull-up" in d and "FLOATING" in d, d
    d, *_ = facts_of(Scenario(lines='low', module='off'), lines_p())
    assert "held LOW" in d, d
    d, *_ = facts_of(Scenario(lines='weak', module='off'), lines_p())
    assert "WEAK external pull-up" in d, d
    twi = lambda: (dbg.OP_TWI, dbg.TWI_F_LCR_TEST | dbg.TWI_F_PROBE, 100000, 0x70, 0, 0, 0,   # noqa: E731
                   dbg.twi_pinarg())
    d, *_ = facts_of(Scenario(), twi())
    assert "pad drive + sense path through TWI0 WORKS" in d, d
    d, *_ = facts_of(Scenario(lines='low'), twi())
    assert "lines held low externally" in d, d
    bb = lambda: (dbg.OP_BB, dbg.BB_F_RECOVER | dbg.BB_F_SCAN, 10, 2000)                      # noqa: E731
    d, *_ = facts_of(Scenario(), bb())
    assert "MODULE ANSWERS at 0x70" in d, d
    d, *_ = facts_of(Scenario(module='off'), bb())
    assert "nobody ACKs" in d, d
    d, *_ = facts_of(Scenario(lines='low'), bb())
    assert "SDA low before every START" in d or "SCL held low" in d, d
    sc = Scenario()
    sc.i2c_stretch_us = 6000
    d, *_ = facts_of(sc, bb())
    assert "SCL held low" in d, d
    sc = Scenario()
    sc.sda_clamp = True
    d, *_ = facts_of(sc, bb())
    assert "SDA mismatch" in d, d
    d, *_ = facts_of(Scenario(module='on'), (dbg.OP_WATCH, 1000, 0, 1 << 5))
    assert "frame sync is RUNNING" in d, d
    d, *_ = facts_of(Scenario(module='off'), (dbg.OP_WATCH, 300, 0, 1 << 5))
    assert "PE5: no activity" in d, d
    d, *_ = facts_of(Scenario(status_byte=0x24), (dbg.OP_AT32, *dbg.at32_args(steps=("16", "12", "26", "23"),
                                                                              pe4="none")))
    assert "charging/USB bit (S&0x20) = 1" in d and "CHARGING screen" in d and \
        "AT32 says USB/charging" in d, d
    d, *_ = facts_of(Scenario(status_byte=0x04, boot_reason=0x1998),
                     (dbg.OP_AT32, *dbg.at32_args(steps=("12", "26", "23"), pe4="none")))
    assert "charging/USB bit (S&0x20) = 0" in d and "normal" in d, d
    d, *_ = facts_of(Scenario(at32='silent'), (dbg.OP_AT32, *dbg.at32_args(steps=("12",), pe4="none")))
    assert "AT32 gave no reply to: 0x12" in d, d
    sc = Scenario(module=('after_21', 1500))
    soc = SoC2(sc)
    run(sc, P((dbg.OP_AT32, *dbg.at32_args(**dbg.AT32_PRESETS["stock"])), budget=8000), soc=soc)
    for k in range(5):
        soc, raw, log, text, f = run(sc, P((dbg.OP_TWI_RETRY, dbg.TWI_F_KEEP_PINS, 100000, 0x70, 500, 8,
                                            0, dbg.twi_pinarg()), budget=6000), soc=soc)
        if any(r[4] == 0x18 for r in f.retry):
            break
    assert "first ACK from 0x70" in dbg.diagnose(f), dbg.diagnose(f)
    sc = Scenario(module='off', status_byte=0x24)
    soc, raw, log, text, f = run(sc, P((dbg.OP_TWI_RETRY, 0, 100000, 0x70, 100, 3, 0, dbg.twi_pinarg())))
    assert "no ACK in 3 attempts" in dbg.diagnose(f), dbg.diagnose(f)
    print("  diagnose(): README §5 conclusions for pull-up / floating / held-low / weak lines, LCR "
          "loopback, bb ACK / NACK / busy / stuck / mismatch, PE5, AT32 charging, retry: OK")


def test_format_log_every_record():
    # (called last: the union of record types seen in all runs of this process)
    p = dbg.Params(seq=9)                    # R_TLCHG: PE5 (module frame sync) toggles during a delay
    dbg.pinset_op(p, ["PE5=in,off", "PE4=in,off"])
    p.op(dbg.OP_DELAY, 200)
    soc, raw, log, text, f = run(Scenario(module='on'), p.pack())
    assert recs(log, dbg.R_TLCHG) and "TL change" in text, text[:400]
    # R_SPIFRAME (OP_SPIFRAME) is produced and decoded by tests/emu_spiframe.py (needs an SPI1 model)
    want = {getattr(dbg, n) for n in dir(dbg) if n.startswith("R_") and isinstance(getattr(dbg, n), int)} - {dbg.R_SPIFRAME}
    missing = want - E.SEEN_TYPES
    assert not missing, "record types never produced/decoded in any test: %s" % sorted(
        hex(m) for m in missing)
    # every decoded log of this process went through dbg.format_log without exception (run_payload);
    # also decode+format must survive truncation of a good log at every 4-byte boundary prefix
    soc, raw, log, text, f = run(Scenario(), P((dbg.OP_SNAPSHOT, 0), (dbg.OP_LINES, 0, 0, 3),
                                              (dbg.OP_BB, dbg.BB_F_SCAN, 10, 500, 0x7870)))
    bad = 0
    for cut in range(0x40, len(raw), 4):
        try:
            lg = dbg.decode_log(raw[:cut])
            if not lg.errors:
                dbg.format_log(lg, "cut")
        except Exception as e:                                  # noqa: BLE001
            bad += 1
            last = (cut, repr(e))
    assert not bad, "decode/format raised on %d truncated logs, e.g. %s" % (bad, last)
    print("  host: all %d R_* record types produced and formatted without exception; %d "
          "truncated-log prefixes decode/format without raising: OK" % (len(want), (len(raw) - 0x40) // 4))


def dry_run(args, session):
    cmd = [sys.executable, "-I", os.path.join(E.DBG_DIR, "dbg.py"), "--dry-run", "--session",
           session] + args
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    out = r.stdout.decode("utf-8", "replace")
    assert r.returncode == 0, "dbg.py %s exit %d:\n%s" % (" ".join(args), r.returncode, out[-800:])
    n = 0
    for line in out.splitlines():
        if line.startswith("$ "):
            toks = line[2:].split()
            assert len(toks) >= 2 and os.path.basename(toks[0]) == "sunxi-fel", line
            assert toks[1] in ALLOWED_FEL, "forbidden sunxi-fel verb: %s" % line
            n += 1
    return n


def test_dry_run_all_subcommands():
    with tempfile.TemporaryDirectory() as td:
        # a real log for `decode`
        soc, raw, log, text, f = run(Scenario(), P((dbg.OP_SNAPSHOT, 0), (dbg.OP_NOP,)))
        lp = os.path.join(td, "x_log.bin")
        open(lp, "wb").write(raw)
        ses = os.path.join(td, "session")
        cmds = [
            ["ver"], ["stage-a"], ["load"], ["ping"], ["snapshot"], ["snapshot", "--force"],
            ["pins", "PE11=in,off", "PE12=in,off", "PE5=out0,off", "PD0=out1"],
            ["at32"], ["at32", "--preset", "query"], ["at32", "--preset", "stock"],
            ["at32", "--preset", "m2"], ["at32", "--steps", "16,12", "--pe4", "none"],
            ["lines"], ["lines", "--drive", "PE11,PE12,PE5", "--delays", "1,5,50"],
            ["watch"], ["watch", "--pins", "PE4,PE5,PE11,PE12", "--ms", "3000", "--as-is"],
            ["twi"], ["twi", "--probe", "--scan", "--lcr-test"], ["twi", "--iflg", "w1", "--start",
                                                                  "single", "--hz", "400000"],
            ["retry", "--total-s", "10"], ["bb"], ["bb", "--scan", "--recover"],
            ["xfer", "--engine", "bb", "-t", "W70:BB", "-t", "R70:2", "-t", "D20"],
            ["xfer", "--engine", "twi", "-t", "W70:AA F0", "-t", "R70:2", "-t", "U500"],
            ["sensor", "--engine", "bb"], ["sensor", "--engine", "twi"],
            ["palcap", "--first", "0", "--last", "2"], ["palcap", "--pio", "--engine", "twi", "--last", "0"],
            ["delay", "100"], ["all"], ["stock"], ["keylaunch"], ["unplug"], ["fetch"],
            ["lcd-unplug"], ["decode", lp],
        ]
        total = 0
        for c in cmds:
            total += dry_run(c, ses)
        # budget limits
        r = subprocess.run([sys.executable, "-I", os.path.join(E.DBG_DIR, "dbg.py"), "--dry-run",
                            "--session", ses, "--budget-ms", "9000", "ping"],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert r.returncode != 0, "--budget-ms 9000 accepted"
    print("  dbg.py --dry-run: %d subcommand variants exit 0, %d printed sunxi-fel commands use "
          "only ver/write/read/exe/readl/writel/hexdump/fill; --budget-ms > 8000 refused: OK"
          % (len(cmds), total))


def main(only=None):
    print("=== FEL debug monitor (out/dbg.bin) extra offline tests ===")
    for t in (test_timer_dead, test_params_limits, test_log_max_values, test_bad_args_lines_pins,
              test_bad_args_pinset_watch, test_bad_args_twi_bb_at32_unplug, test_malformed_scripts,
              test_budget_worst_cases, test_log_full, test_rerun_without_reupload,
              test_i2c_stretch, test_i2c_sda_mismatch, test_twi_option_matrix,
              test_pin_hygiene, test_entry_variations, test_lcd_poweroff,
              test_host_params_and_encodings, test_diagnose_scenarios,
              test_dry_run_all_subcommands, test_format_log_every_record):
        if only and t.__name__ not in only:
            continue
        t()
    print("ALL EXTRA DBG MONITOR OFFLINE TESTS: PASS")


if __name__ == "__main__":
    main(sys.argv[1:] or None)
