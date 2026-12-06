#!/usr/bin/env python3
"""
Fault and watchdog behaviour of out/m3.bin (src/fault.c, src/start.S vectors, WDT arming in app.c):

  1. normal run: the watchdog is armed (whole-system reset, 10 s) and fed regularly by the main loop (never by an ISR: feeds only
     appear while the main loop runs)
  2. an undefined instruction in the main loop -> fault_handler: crash block (type 1, faulting address), red bar with the code in both UI
     buffers, WDT re-armed with 3 s
  3. a NULL call (PC = 0) -> vector 0 -> type 0 (no in-place restart of the OS any more)
  4. a hang of the main loop (at32_poll replaced by `b .`) -> the watchdog is no longer fed; the last feed is more than the 10 s interval
     in the past
  5. data abort (store to an unmapped page is not modelled: a jump to an unaligned address is) is covered by 2 / 3
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m3 as T                                       # noqa: E402

WDT = 0x01C20CB0
orig_w = T.M3Soc.mmio_w
WDTLOG = []


def logged_w(self, uc, off, size, val, base):
    a = base + off
    if WDT <= a <= WDT + 0x0C:
        WDTLOG.append((self.t, a - WDT, val))
    return orig_w(self, uc, off, size, val, base)


T.M3Soc.mmio_w = logged_w


def boot(name):
    WDTLOG.clear()
    r = T.Run(name, spl=True)
    r.run(lambda r: r.probe("frames") > 10, cap_s=40)
    r.run_for(0.5)
    return r


def feeds():
    return [t for (t, off, v) in WDTLOG if off == 0 and v == ((0xA57 << 1) | 1)]


def crash_block(r):
    return struct.unpack("<4I", bytes(r.mu.mem_read(0x80001000, 16)))


def run_marker(r):
    return struct.unpack("<I", bytes(r.mu.mem_read(0x80001010, 4)))[0]


def func_text(elf_lst, name):
    import re
    m = re.search(r"^[0-9a-f]+ <%s>:\n(.*?)\n\n" % re.escape(name), open(elf_lst).read(), re.S | re.M)
    assert m, name
    return m.group(1)


def t_cache():
    """R1: the DRAM is mapped write-back, so every write of the markers the loader reads after a reset is cleaned out of the cache (a static check of the build:
    the models here have no cache). fault_collect / fault_run_mark / fault_handler must call dcache_clean_range (or inline the clean-by-MVA instruction)"""
    lst = os.path.join(T.OUT, "m3.lst")
    for name in ("fault_collect", "fault_run_mark", "fault_handler"):
        body = func_text(lst, name)
        assert "dcache_clean_range" in body or "cr7, cr10, 1" in body, "%s writes a DRAM marker without cleaning the cache line" % name
    print("   the DRAM markers (crash block, RUN!) are cleaned out of the write-back cache after every write")


def t_normal():
    r = boot("fault-normal")
    assert run_marker(r) == 0x214E5552, "R1: the main loop is up -> RUN! in the DRAM (the loader's crash evidence after a watchdog reset)"
    arm = [(off, v) for (t, off, v) in WDTLOG if off in (4, 8)]
    assert (4, 1) in arm and (8, (8 << 4) | 1) in arm, arm
    n0 = len(feeds())
    r.run_for(5.0)
    f = feeds()
    assert len(f) - n0 > 5, "the main loop feeds the watchdog"
    gaps = [b - a for a, b in zip(f, f[1:])]
    assert max(gaps) < 0.5 * T.HZ, "feed gap %.2f s" % (max(gaps) / T.HZ)
    print("   WDT armed (system reset, 10 s), %d feeds in 5 s, longest gap %.0f ms" % (len(f) - n0, max(gaps) / T.HZ * 1000))


def run_until_wdt3(r):
    r.run(lambda r: any(off == 8 and v == ((3 << 4) | 1) for (t, off, v) in WDTLOG), cap_s=r.soc.t / T.HZ + 5, chunk=2000)


def bar_ok(r):
    for fb in (0x80420000, 0x804C0000):
        px = struct.unpack("<%dI" % (320 * 24), bytes(r.mu.mem_read(fb, 320 * 24 * 4)))
        assert px[0] == 0xFFC00000 and px[320 * 23 + 319] == 0xFFC00000, "red bar"
        assert 0xFFFFFFFF in px, "code squares"


def t_undef():
    r = boot("fault-undef")
    # Unicorn does not vector undefined instructions into the guest: deliver the exception the way the core does
    from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_LR, UC_ARM_REG_CPSR, UC_ARM_REG_SPSR
    pc = r.mu.reg_read(UC_ARM_REG_PC)
    ui = pc
    cpsr = r.mu.reg_read(UC_ARM_REG_CPSR)
    r.mu.reg_write(UC_ARM_REG_CPSR, (cpsr & ~0x1F) | 0x9B)               # UND mode, IRQ masked
    r.mu.reg_write(UC_ARM_REG_SPSR, cpsr)
    r.mu.reg_write(UC_ARM_REG_LR, pc + 4)
    r.pc = 4
    r.mu.reg_write(UC_ARM_REG_PC, 4)
    run_until_wdt3(r)
    magic, typ, addr, spsr = crash_block(r)
    assert magic == 0x53415243 and typ == 1 and addr == ui, (hex(magic), typ, hex(addr), hex(ui))
    bar_ok(r)
    assert run_marker(r) == 0x214E5552, "R1: crash block and RUN! both stay for the loader"
    print("   undefined instruction at ui_frame: crash block type %d addr %#x, red bar in both UI buffers, WDT re-armed with 3 s" % (typ, addr))


def t_null():
    r = boot("fault-null")
    # a call through a NULL function pointer executes the instruction at address 0 = `ldr pc, [pc, #0x18]` of the vector table
    # (Run uses address 0 as its "until" marker, so perform that load by hand)
    from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_LR
    tgt = struct.unpack("<I", bytes(r.mu.mem_read(0x20, 4)))[0]
    assert tgt == T.sym(r.elf, "exc_v0"), (hex(tgt), hex(T.sym(r.elf, "exc_v0")))
    r.mu.reg_write(UC_ARM_REG_LR, 0x80084000)
    r.pc = tgt
    r.mu.reg_write(UC_ARM_REG_PC, tgt)
    run_until_wdt3(r)
    magic, typ, addr, spsr = crash_block(r)
    assert magic == 0x53415243 and typ == 0 and addr == 0x80084000, (hex(magic), typ, hex(addr))
    print("   NULL call: vector 0 -> crash block type 0 (caller 0x80084000), WDT re-armed with 3 s (the OS is not restarted in place)")


def t_hang():
    r = boot("fault-hang")
    ap = T.sym(r.elf, "at32_poll")
    r.mu.mem_write(ap, struct.pack("<I", 0xEAFFFFFE))                    # b .
    r.mu.ctl_flush_tb()
    t_inj = r.soc.t
    end = r.soc.t + 12 * T.HZ
    while r.soc.t < end:                                                  # the hung loop does no register access: time has to be advanced by hand
        r.soc.t += 48000
        r.run(lambda r: True, cap_s=1e9, chunk=20000)
    f = feeds()
    last = f[-1]
    assert (r.soc.t - last) / T.HZ > 10.0, "WDT would not expire: last feed %.1f s before the end" % ((r.soc.t - last) / T.HZ)
    assert last < t_inj + 0.5 * T.HZ, "feeds continued after the hang"
    assert run_marker(r) == 0x214E5552, "R1: a hang (no crash block at all): RUN! is what the loader sees after the watchdog reset"
    print("   main loop hang: feeds stop %.2f s after the injection, 12 s later the 10 s watchdog has expired" % ((last - t_inj) / T.HZ))


def main():
    print("[fault] watchdog + exception vectors")
    t_cache()
    scen = {"normal": t_normal, "undef": t_undef, "null": t_null, "hang": t_hang}
    for name in (sys.argv[1:] or list(scen)):
        scen[name]()
    print("emu_fault: ALL OK")


if __name__ == "__main__":
    main()
