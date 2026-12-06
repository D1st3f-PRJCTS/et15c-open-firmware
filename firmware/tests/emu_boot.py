#!/usr/bin/env python3
"""
Boot reason and battery behaviour of out/m3.bin (app.c: M1 low battery, M2 charge-only start):

  charge   boot reason 0x0108 (charger / USB) with the charger present: the charge screen, NO camera bring-up; a 2 s Power hold starts the camera
  button   boot reason 0x1998 with the charger present: normal start (the user pressed Power)
  none     boot reason 0: power off (0x21 00), like the stock bootloader
  uncable  charge-only start, cable removed: power off after 3 s
  lowbatt  battery level 1, no charger: photo saves refused after 60 s, orderly power-off after 90 s
Usage: emu_boot.py [name ...]
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m3 as T                                       # noqa: E402


def off_frames(r):
    return [d for (t, c, d) in r.soc.tx_log if c == 0x21 and d == b"\x00"]


def t_charge():
    r = T.Run("charge", spl=True, status=0x24, reason=0x0108, hold_windows=((6.0, 9.5),))
    r.run_for(5.0)
    assert r.probe("frames") == 0 and r.probe("script_done") == 0, "the camera must not start in a charge-only boot"
    assert r.probe("state") != T.ST["RUN"]
    assert not off_frames(r), "no power-off while charging"
    r.run(lambda r: r.probe("frames") > 10, cap_s=60)            # Power held for 3.5 s at t = 6 s: the camera comes up
    print("   0x0108 + charger: charge screen, no camera until Power was held for 2 s, then the normal start (frames %d)" % r.probe("frames"))


def t_button():
    r = T.Run("button", spl=True, status=0x24, reason=0x1998)
    r.run(lambda r: r.probe("frames") > 10, cap_s=60)
    print("   0x1998 with a charger: normal start")


def wait_off(r, cap_s):
    """run until the AT32 got 0x21(00): the power-off path ends in a spin without any register access, so time cannot be waited out"""
    r.run(lambda r: bool(off_frames(r)), cap_s=cap_s)


def t_none():
    r = T.Run("none", spl=True, status=0x04, reason=0)
    wait_off(r, 10.0)
    print("   reason 0: power off (0x21 00)")


def t_uncable():
    r = T.Run("uncable", spl=True, status=0x24, reason=0x0108)
    r.run_for(4.0)
    assert not off_frames(r)
    t0 = r.soc.t / T.HZ
    r.soc.status = 0x04
    wait_off(r, t0 + 12.0)
    assert (r.soc.t / T.HZ) - t0 < 10.0
    print("   charge-only start, cable removed: power off after %.1f s" % ((r.soc.t / T.HZ) - t0))


def t_lowbatt():
    import emu_store as S
    d, fat, cl = S.card_with_stock()
    r = T.Run("lowbatt", spl=True, status=0x01, reason=0x1998, card=d)
    r.run(lambda r: r.probe("frames") > 10, cap_s=60)
    r.run_for(max(0.0, 62.0 - r.soc.t / T.HZ))
    r.key(1, 0x01)                                           # MARK: a photo - refused after 60 s of low battery
    r.run_for(3.0)
    ents = F_listdir(d, cl)
    assert not any(n.lower().startswith("ir8") for n in ents), ents
    assert not off_frames(r), "no power-off before 90 s"
    t0 = r.soc.t / T.HZ
    wait_off(r, 100.0)
    assert 88.0 <= r.soc.t / T.HZ <= 96.0, r.soc.t / T.HZ
    print("   battery level 1, no charger: saves refused after 60 s, orderly power-off after %.0f s" % (r.soc.t / T.HZ))


def F_listdir(d, cl):
    import fatimg as F
    return F.Fat(d).listdir(cl)


def bc_block(d):
    import struct
    return struct.unpack_from("<6I", d, 2047 * 512)


def bc_put(d, count, src, last, bad):
    import struct
    w = [0x544F4F42, count, src, last, bad, 0]
    w[5] = w[0] ^ ((w[1] * 3) & 0xFFFFFFFF) ^ ((w[2] * 5) & 0xFFFFFFFF) ^ w[3] ^ ((w[4] * 7) & 0xFFFFFFFF) ^ 0x5A5A5A5A
    struct.pack_into("<6I", d, 2047 * 512, *w)


def t_healthy():
    """E1: the OS clears the loader's failed-start count as soon as its main loop runs (~2 s), and lifts a blacklist after a healthy raw session"""
    import emu_store as S
    d, fat, cl = S.card_with_stock()
    bc_put(d, 2, 1, 0x1234, 0x5678)
    r = T.Run("healthy", spl=True, card=d)
    r.run_for(0.8)
    assert bc_block(d)[1] == 2, "not cleared before the main loop runs"
    r.run_for(5.0)
    got = bc_block(d)
    assert got[1] == 0 and got[3] == 0x1234 and got[4] == 0x5678, got       # count cleared, the bad CRC kept (OS.BIN session)
    # R1: the main loop being up is not "healthy": the blacklist is lifted / probation ended only after minutes (app_healthy_ms) or an orderly power-off
    d2, _, _ = S.card_with_stock()
    bc_put(d2, 1, 2, 0x1111, 0x5678)
    r2 = T.Run("up-raw", spl=True, card=d2)
    r2.run_for(6.0)
    got = bc_block(d2)
    assert got[1] == 0 and got[4] == 0x5678 and got[2] == 0x02, got
    # a healthy raw-copy session lifts the blacklist: OS.BIN is tried again on probation
    d2, _, _ = S.card_with_stock()
    bc_put(d2, 1, 2, 0x1111, 0x5678)
    r2 = T.Run("healthy-raw", spl=True, card=d2)
    r2.mu.mem_write(T.sym(r2.elf, "app_healthy_ms"), (4000).to_bytes(4, "little"))
    r2.run_for(3.5)
    assert bc_block(d2)[4] == 0x5678, "not before app_healthy_ms"
    r2.run_for(3.0)
    got = bc_block(d2)
    assert got[1] == 0 and got[4] == 0 and got[2] == 0x12, got
    # a healthy OS.BIN session ends the probation
    d3, _, _ = S.card_with_stock()
    bc_put(d3, 1, 0x11, 0x1111, 0)
    r3 = T.Run("healthy-file", spl=True, card=d3)
    r3.mu.mem_write(T.sym(r3.elf, "app_healthy_ms"), (4000).to_bytes(4, "little"))
    r3.run_for(7.0)
    got = bc_block(d3)
    assert got[1] == 0 and got[2] == 0x01, got
    # R1: crash evidence (src bits 8..15) is forgotten after the healthy time only
    d5, _, _ = S.card_with_stock()
    bc_put(d5, 1, 0x101, 0x1111, 0)
    r5 = T.Run("healthy-crash", spl=True, card=d5)
    r5.mu.mem_write(T.sym(r5.elf, "app_healthy_ms"), (4000).to_bytes(4, "little"))
    r5.run_for(3.5)
    assert bc_block(d5)[1] == 0 and bc_block(d5)[2] == 0x101, bc_block(d5)
    r5.run_for(3.0)
    assert bc_block(d5)[2] == 0x01, bc_block(d5)
    # R1: the RUN! marker for the loader: up as soon as the main loop runs
    assert int.from_bytes(r5.mu.mem_read(0x80001010, 4), "little") == 0x214E5552
    # no record (a developer boot straight from the SPL): nothing is written
    d4, _, _ = S.card_with_stock()
    r4 = T.Run("norecord", spl=True, card=d4)
    r4.run_for(6.0)
    assert bytes(d4[2047 * 512:2048 * 512]) == bytes(512)
    print("   main loop up (~2 s): the failed-start count is cleared; a healthy raw session lifts the blacklist (probation), a healthy OS.BIN ends it; no record, nothing written")


def t_orderly():
    """E1: every orderly power-off clears the count too, even when it comes before the 2 s mark"""
    import emu_store as S
    d, fat, cl = S.card_with_stock()
    bc_put(d, 1, 1, 0x1234, 0)
    r = T.Run("orderly", spl=True, card=d, hold_windows=((2.0, 5.0),))
    r.soc.hold_windows = [(int(2.0 * T.HZ), int(5.0 * T.HZ))]
    r.mu.mem_write(T.sym(r.elf, "app_boot_ok_ms"), (60000).to_bytes(4, "little"))      # the 2 s rule must not be what clears it
    assert int.from_bytes(r.mu.mem_read(0x80001010, 4), "little") == 0, "not up yet"
    r.run_for(1.5)
    assert int.from_bytes(r.mu.mem_read(0x80001010, 4), "little") == 0x214E5552, "RUN! while the main loop runs"
    wait_off(r, 20.0)
    assert bc_block(d)[1] == 0, bc_block(d)
    assert int.from_bytes(r.mu.mem_read(0x80001010, 4), "little") == 0, "orderly power-off: no RUN! left for the loader"
    print("   orderly power-off (Power held 2 s): the count is cleared before 0x21(00), RUN! marker cleared")
    d, fat, cl = S.card_with_stock()
    bc_put(d, 0, 0x201 | 0x10, 0x1234, 0)
    r = T.Run("orderly2", spl=True, card=d, hold_windows=((2.0, 5.0),))
    r.mu.mem_write(T.sym(r.elf, "app_boot_ok_ms"), (60000).to_bytes(4, "little"))
    wait_off(r, 20.0)
    assert bc_block(d)[2] == 0x01, bc_block(d)
    print("   orderly power-off also forgets crash evidence and ends the probation")


def t_cycles():
    """E1: 10 quick on / off cycles of the OS itself never leave a count behind"""
    import emu_store as S
    d, fat, cl = S.card_with_stock()
    for i in range(10):
        bc_put(d, bc_block(d)[1] + 1 if i else 1, 1, 0x1234, 0)                         # what the loader does at every counted start
        r = T.Run("cycle%d" % i, spl=True, card=d, hold_windows=((1.5, 4.5),))
        r.mu.mem_write(T.sym(r.elf, "app_boot_ok_ms"), (60000).to_bytes(4, "little"))
        wait_off(r, 20.0)
        assert bc_block(d)[1] == 0, (i, bc_block(d))
    print("   10 quick on / power-off cycles: the count never survives")


def main():
    print("[boot] charge-only start / low battery")
    scen = {"charge": t_charge, "button": t_button, "none": t_none, "uncable": t_uncable, "lowbatt": t_lowbatt, "healthy": t_healthy, "orderly": t_orderly, "cycles": t_cycles}
    for n in (sys.argv[1:] or list(scen)):
        scen[n]()
    print("emu_boot: ALL OK")


if __name__ == "__main__":
    main()
