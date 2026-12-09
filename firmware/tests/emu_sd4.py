#!/usr/bin/env python3
"""
SD fast modes of out/m3.bin (src/sd.c sd_speed_up / xfer): 4-bit bus (ACMD6), high speed (CMD6 status block, 50 MHz from PLL_PERIPH)
and the SMHC's internal DMA (IDMAC chained descriptors), each verified against a 1-bit read of LBA 0, and the fallback to 1-bit
12 MHz PIO - at start-up when a mode does not work and at run time when a transfer fails (one retry, the data must still be right).

Card / board models (tests/emu_sdw.py Smhc): good card; SD 1.0 card (no CMD6); DAT1..3 broken (4-bit fails the CRC); 50 MHz
unusable; IDMAC that never finishes; a transient CRC error on the first DMA write after start-up.
Usage: emu_sd4.py [good|sd10|dat4|hs|dma|transient]
"""
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m3 as T                                       # noqa: E402
import emu_store as S                                    # noqa: E402
import fatimg as F                                       # noqa: E402

CCU_50M, CCU_12M = 0x8140030B, 0x80500001


def var(elf, name):
    """a static data symbol (nm type b / B / d / D), so that functions of the same name are never picked"""
    out = subprocess.check_output([T.TC + "nm", elf], text=True)
    for ln in out.splitlines():
        p = ln.split()
        if len(p) == 3 and p[2] == name and p[1] in "bBdD":
            return int(p[0], 16)
    raise KeyError(name)


def mode(r):
    rd = lambda n: struct.unpack("<I", bytes(r.mu.mem_read(var(r.elf, n), 4)))[0]
    return dict(bus4=rd("bus4"), hs=rd("hs"), dma=rd("dma_on"), falls=rd("fast_falls"))


def boot(name, **model):
    d, fat, cl = S.card_with_stock()
    r = T.Run(name, spl=True, card=d)
    for k, v in model.items():
        setattr(r.soc.sdc, k, v)
    S.boot(r, 2.5)
    return r, d, cl


def photo_ok(r, d, cl):
    """a photo is written through FatFs (multi-block writes) and reads back as a valid file"""
    n0 = len(r.soc.sdc.dma_log)
    r.key(1, 0x01)
    for _ in range(80):
        r.run_for(0.25)
        f = F.Fat(d)
        try:
            ents = f.listdir(f.listdir(f.listdir(2)["DCIM"][1])["ET15C"][1])
        except Exception:                                  # noqa: BLE001
            continue
        jp = [k for k in ents if k.upper().endswith(".JPG")]
        if jp:
            data = f.read_file(ents[jp[0]])
            if len(data) > 20000 and data[:2] == b"\xff\xd8" and data[-2:] == b"\xff\xd9":
                return len(r.soc.sdc.dma_log) - n0, len(data)
    raise AssertionError("no photo written")


def t_good():
    r, d, cl = boot("sd-good")
    m = mode(r)
    sdc = r.soc.sdc
    assert m == dict(bus4=1, hs=1, dma=1, falls=0), m
    assert sdc.width == 4 and sdc.hs and sdc.ccu == CCU_50M, (sdc.width, sdc.hs, hex(sdc.ccu))
    acmd6 = [c for c in sdc.cmds if c[0] == 6 and c[3]]
    cmd6 = [c[1] for c in sdc.cmds if c[0] == 6 and not c[3]]
    assert acmd6 and acmd6[-1][1] == 2 and cmd6[:2] == [0x00FFFFF1, 0x80FFFFF1], (acmd6, [hex(a) for a in cmd6])
    nd, size = photo_ok(r, d, cl)
    assert sdc.dma_log, "the IDMAC was never used"
    r.key(1, 0x20)                                          # side button: next palette -> the settings block is written 3 s later
    r.run_for(4.5)                                          # (32-byte aligned block: by DMA)
    wr = [x for x in sdc.dma_log if x[0]]
    assert any(x[1] in (2044, 2046) for x in wr), "the settings block was not written by DMA"
    assert not sdc.violations, sdc.violations[:3]
    print("   good card: ACMD6 4-bit, CMD6 check + switch -> 50 MHz (CCU %#x), IDMAC verified; photo of %d B written (FatFs buffers "
          "at odd offsets go by 4-bit PIO), %d DMA transfers so far, %d of them writes; descriptors checked: OWN / FD / LD / chain / "
          "word-aligned / <= 8 KiB" % (sdc.ccu, size, len(sdc.dma_log), len(wr)))


def t_sd10():
    r, d, cl = boot("sd-1.0", cmd6_ok=False)
    m = mode(r)
    assert m == dict(bus4=1, hs=0, dma=1, falls=0) and r.soc.sdc.ccu == CCU_12M, (m, hex(r.soc.sdc.ccu))
    photo_ok(r, d, cl)
    assert not r.soc.sdc.violations, r.soc.sdc.violations[:3]
    print("   SD 1.0 card (no CMD6): 4-bit + DMA at 12 MHz, photo written")


def t_dat4():
    r, d, cl = boot("sd-dat4", dat4_broken=True)
    m = mode(r)
    assert m["bus4"] == 0 and r.soc.sdc.width == 1 and (r.soc.sdc.sd.get(0x0C, 0) & 3) == 0, (m, r.soc.sdc.width)
    photo_ok(r, d, cl)
    assert not r.soc.sdc.violations, r.soc.sdc.violations[:3]
    print("   DAT1..3 broken: the 4-bit check read fails -> back to 1-bit (card ACMD6 0 + host width 0), %s, photo written" %
          ("50 MHz" if m["hs"] else "12 MHz"))


def t_hs():
    r, d, cl = boot("sd-hs", hs_broken=True)
    m = mode(r)
    assert m["hs"] == 0 and r.soc.sdc.ccu == CCU_12M and m["bus4"] == 1, (m, hex(r.soc.sdc.ccu))
    photo_ok(r, d, cl)
    assert not r.soc.sdc.violations, r.soc.sdc.violations[:3]
    print("   50 MHz unusable: the check read at 50 MHz fails -> 12 MHz again, 4-bit + DMA kept, photo written")


def t_dma():
    r, d, cl = boot("sd-dma", dma_broken=True)
    m = mode(r)
    assert m["dma"] == 0 and m["bus4"] == 1 and m["hs"] == 1, m
    n0 = len(r.soc.sdc.dma_log)
    photo_ok(r, d, cl)
    r.run_for(4.0)
    assert len(r.soc.sdc.dma_log) == n0, "DMA used although it failed its check"
    print("   IDMAC never finishes: the check read times out -> PIO (4-bit, 50 MHz kept), photo written by PIO")


def t_transient():
    r, d, cl = boot("sd-transient")
    assert mode(r)["dma"] == 1
    r.soc.sdc.fail_next = 1                                 # the next data transfer fails the CRC
    nd, size = photo_ok(r, d, cl)
    m = mode(r)
    assert m["falls"] == 1 and m == dict(bus4=0, hs=0, dma=0, falls=1), m
    assert r.soc.sdc.width == 1 and r.soc.sdc.ccu == CCU_12M
    assert not r.soc.sdc.violations, r.soc.sdc.violations[:3]
    print("   a CRC error during a fast transfer: dropped to 1-bit 12 MHz PIO, the transfer retried, photo intact (%d B)" % size)


def t_bigwrites():
    """multi-block DMA writes (CMD25, several 4 KiB descriptors, 64 KiB per command): the first-boot expand formats a 70 MiB card
    by DMA and the volume comes out right"""
    import emu_expand as X
    d = X.card()
    r = X.mk_run(d, "sd-expand")
    X.run_until_done(r, d)
    X.expanded_ok(d)
    big = [x for x in r.soc.sdc.dma_log if x[0] and x[2] >= 64]
    assert big and max(len(x[3]) for x in big) >= 16, "no multi-descriptor DMA writes"
    assert mode(r)["dma"] == 1 and mode(r)["falls"] == 0 and not r.soc.sdc.violations, (mode(r), r.soc.sdc.violations[:3])
    print("   first-boot expand of a 70 MiB card on the fast path: %d DMA writes of >= 64 blocks (up to %d descriptors), volume verified"
          % (len(big), max(len(x[3]) for x in big)))


def main():
    print("[sd4] 4-bit / 50 MHz / IDMAC with verified fallbacks")
    scen = {"good": t_good, "sd10": t_sd10, "dat4": t_dat4, "hs": t_hs, "dma": t_dma, "transient": t_transient, "bigwrites": t_bigwrites}
    for n in (sys.argv[1:] or list(scen)):
        scen[n]()
    print("emu_sd4: ALL OK")


if __name__ == "__main__":
    main()
