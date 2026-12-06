#!/usr/bin/env python3
"""
Offline test of the permanent loader (out/loader.bin, fw/loader/): started by the SPL (results block in SRAM, card selected at 12 MHz) it
mounts the FAT partition of the user image (tools/mkimage.py), loads 0:/ET15C/OS.BIN, falls back to the raw OS copy at LBA 256 and finally
returns into the BROM FEL routine.

Scenarios: file present -> the OS payload is in DRAM and the entry is reached; a NEWER valid OS.BIN wins over the raw copy; file missing ->
raw copy; file payload corrupt -> raw copy; header corrupt -> raw copy; both bad -> FEL (PC 0xFFFF0020, SP/regs of the BROM restored,
Timer2 handed back, error codes in the results block); no card -> FEL. The SD model is the strict SMHC0 model of emu_sdw.py.
"""
import os
import random
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.abspath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(FW, "spl"))
sys.path.insert(0, os.path.join(FW, "tools"))
import emu_m2 as M                                       # noqa: E402
import emu_sdw as E                                      # noqa: E402
import fatimg as F                                       # noqa: E402
import mkapp                                             # noqa: E402
import mkimage                                           # noqa: E402

from unicorn import UC_HOOK_CODE, UcError                # noqa: E402
from unicorn.arm_const import UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR, UC_ARM_REG_CP_REG, UC_ARM_REG_R4  # noqa: E402

OUT = M.OUT_DIR
FEL_HIGH = 0xFFFF0020
ENTRY = 0x80080000
LOADER = 0x80010000
BROM_SP = 0x6F10


def os_image(seed, n=60000, build=b"loader test OS"):
    rnd = random.Random(seed)
    return mkapp.build_app(bytes(rnd.getrandbits(8) for _ in range(n)), ENTRY, ENTRY, build)


def make_card(osapp):
    spl = open(os.path.join(OUT, "spl.sunxi"), "rb").read()
    ld = open(os.path.join(OUT, "loader.app"), "rb").read()
    return mkimage.build(spl, ld, osapp)


def file_entry(d, name):
    f = F.Fat(d)
    et = f.listdir(2)["ET15C"][1]
    o = f.clus_o(et)
    for i in range(16):
        if bytes(d[o + i * 32:o + i * 32 + 11]) == name:
            return f, et, o + i * 32
    raise KeyError(name)


POFF = 0xDEAD0FF0                                       # the loader switched the camera off (AT32 0x21 00 x3 on UART0)
FRAME_OFF = bytes([0xAA, 0x55, 0x21, 0x01, 0x00, 0x00, 0x22])


def run(card, handover=True, has_card=True, last_key=0, reason=0x1998, dram=()):
    soc = E.Smhc(blocks=16, card=has_card)
    soc.disk = card
    soc.csd_c_size = len(card) // 512 // 1024 - 1
    soc.regs.update({0x01C20000: 0x90001000, 0x01C20028: 0x90041800, 0x01C20050: 0x00020000, 0x01C20054: 0x00012110})
    soc.regs[0x01C20C30] = 0x4                      # Timer2 as the BROM / SPL left it (found value, must come back)
    soc.regs[0x01C20C34] = 0x00123456
    mu = M.new_arm926_uc()
    mu.mem_map(0x00000000, 0x10000)
    mu.mem_map(0x80000000, 0x02000000)
    mu.mem_map(0xFFFF0000, 0x1000)
    mu.mem_write(0xFFFF0020, struct.pack("<I", 0xEAFFFFFE))
    mu.mmio_map(0x01C00000, 0x40000, soc.mmio_r, 0x01C00000, soc.mmio_w, 0x01C00000)
    mu.mem_write(LOADER, open(os.path.join(OUT, "loader.bin"), "rb").read())
    for a, v in dram:                                # what the previous session left in the DRAM (R1: the fault handler's / the OS's markers)
        mu.mem_write(a, struct.pack("<I", v))
    res = bytearray(0x880)
    for off, val in ((0x00, 0x31424453), (0x64, BROM_SP), (0x120, 0x314C5053), (0x148, 0xC0FF8000 if handover else 0), (0x14C, 0x1234 if handover else 0), (0xF0, last_key), (0xB4, reason)):
        struct.pack_into("<I", res, off, val)
    mu.mem_write(0xAC00, bytes(res))
    # what the SPL's BROM stack holds: r4-r11, lr pushed below BROM_SP (36 bytes)
    saved = [0x1000 + i for i in range(8)] + [0x2468]
    mu.mem_write(BROM_SP - 36, struct.pack("<9I", *saved))
    mu.reg_write(UC_ARM_REG_CPSR, 0x1D3)
    mu.reg_write(UC_ARM_REG_CP_REG, (15, 0, 0, 1, 0, 0, 0, 0x2078))      # SCTLR.V = 1
    hit = []

    def stop(uc, addr, size, ud):
        hit.append(addr)
        uc.emu_stop()
    mu.hook_add(UC_HOOK_CODE, stop, begin=ENTRY, end=ENTRY)
    mu.hook_add(UC_HOOK_CODE, stop, begin=FEL_HIGH, end=FEL_HIGH)

    def tx(s):
        if len(s.uart0_tx) >= 21 and not hit:
            hit.append(POFF)
            mu.emu_stop()
    soc.on_uart0_tx_frame = tx
    try:
        mu.emu_start(LOADER, 0, count=300_000_000)
    except UcError as e:
        raise AssertionError("emulation fault %s at %#x" % (e, mu.reg_read(UC_ARM_REG_PC)))
    assert hit, "neither the OS entry, power-off nor FEL reached (pc=%#x)" % mu.reg_read(UC_ARM_REG_PC)
    return mu, soc, hit[0]


def os_in_dram(mu, osapp):
    n = struct.unpack_from("<I", osapp, 0x14)[0]
    return bytes(mu.mem_read(ENTRY, n)) == osapp[512:512 + n]


def check_clean(soc):
    assert not soc.spi0_touched, "SPI0 touched"
    assert not soc.violations, soc.violations[:3]


def t_file_present():
    osapp = os_image(1)
    mu, soc, pc = run(make_card(osapp))
    assert pc == ENTRY and os_in_dram(mu, osapp)
    check_clean(soc)
    print("   OS.BIN present: loaded and started (%d bytes), results block error 0" % (len(osapp) - 512))
    return soc


def t_newer_file_wins():
    old, new = os_image(1), os_image(2, 70000, b"newer")
    d = make_card(old)
    f, et, e = file_entry(d, b"OS      BIN")
    f2 = F.Fat(d)
    f2.next = 100000
    cl = f2.alloc((len(new) + 511) // 512)
    f2.write_chain(cl, new)
    struct.pack_into("<HH", d, e + 20, cl[0] >> 16, 0)
    struct.pack_into("<H", d, e + 26, cl[0] & 0xFFFF)
    struct.pack_into("<I", d, e + 28, len(new))
    mu, soc, pc = run(d)
    assert pc == ENTRY and os_in_dram(mu, new) and not os_in_dram(mu, old)
    print("   a newer valid OS.BIN is used instead of the raw copy")


def t_missing():
    osapp = os_image(3)
    d = make_card(osapp)
    f, et, e = file_entry(d, b"OS      BIN")
    d[e] = 0xE5
    mu, soc, pc = run(d)
    assert pc == ENTRY and os_in_dram(mu, osapp)
    print("   OS.BIN missing: raw copy at LBA 256 started")


def t_corrupt_file():
    osapp = os_image(4)
    d = make_card(osapp)
    f, et, e = file_entry(d, b"OS      BIN")
    first = struct.unpack_from("<H", d, e + 20)[0] << 16 | struct.unpack_from("<H", d, e + 26)[0]
    d[f.clus_o(first + 40) + 7] ^= 0x55                   # payload byte
    mu, soc, pc = run(d)
    assert pc == ENTRY and os_in_dram(mu, osapp)
    d2 = make_card(osapp)
    f, et, e = file_entry(d2, b"OS      BIN")
    first = struct.unpack_from("<H", d2, e + 20)[0] << 16 | struct.unpack_from("<H", d2, e + 26)[0]
    d2[f.clus_o(first) + 3] ^= 0x01                       # header (magic)
    mu, soc, pc = run(d2)
    assert pc == ENTRY and os_in_dram(mu, osapp)
    print("   OS.BIN with a bad payload CRC / bad header: raw copy started")


def t_both_bad():
    osapp = os_image(5)
    d = make_card(osapp)
    f, et, e = file_entry(d, b"OS      BIN")
    d[e] = 0xE5
    d[256 * 512 + 0x21] ^= 0xFF                           # raw header CRC
    mu, soc, pc = run(d)
    assert pc == POFF, hex(pc)                            # a normal user: the camera switches itself off, no FEL with the power latched
    assert bytes(soc.uart0_tx[:21]) == FRAME_OFF * 3, bytes(soc.uart0_tx).hex()
    r = bytes(mu.mem_read(0xAC00, 0x880))
    assert struct.unpack_from("<I", r, 0x128)[0] == (0x20 << 8) | 0x25, hex(struct.unpack_from("<I", r, 0x128)[0])
    d = make_card(osapp)
    f, et, e = file_entry(d, b"OS      BIN")
    first = struct.unpack_from("<H", d, e + 20)[0] << 16 | struct.unpack_from("<H", d, e + 26)[0]
    d[f.clus_o(first + 10)] ^= 0x01
    d[256 * 512 + 512 + 20] ^= 0x01                       # raw payload
    mu, soc, pc = run(d)
    assert pc == POFF
    # a developer holds OK: the BROM FEL routine (registers + SP restored, Timer2 handed back)
    mu, soc, pc = run(d, last_key=0x0104)
    assert pc == FEL_HIGH
    regs = [mu.reg_read(UC_ARM_REG_R4 + i) for i in range(8)]
    assert regs == [0x1000 + i for i in range(8)], regs
    assert mu.reg_read(UC_ARM_REG_SP) == BROM_SP, hex(mu.reg_read(UC_ARM_REG_SP))
    assert soc.regs[0x01C20C34] == 0x00123456 and soc.regs[0x01C20C30] == 0x4, "Timer2 not handed back"
    print("   file and raw copy both bad: the camera switches off (0x21 00 x3), with OK held FEL (BROM registers + SP restored, Timer2 handed back)")


def t_no_card():
    mu, soc, pc = run(make_card(os_image(6)), handover=False, has_card=False)
    assert pc == POFF
    print("   no card: the camera switches off")


def t_full_init():
    osapp = os_image(7)
    mu, soc, pc = run(make_card(osapp), handover=False)
    assert pc == ENTRY and os_in_dram(mu, osapp)
    print("   no SPL hand-over state (full card init by the loader): OS started")


def bc_block(d):
    return struct.unpack_from("<6I", d, 2047 * 512)


def bc_sum(w):
    return w[0] ^ ((w[1] * 3) & 0xFFFFFFFF) ^ ((w[2] * 5) & 0xFFFFFFFF) ^ w[3] ^ ((w[4] * 7) & 0xFFFFFFFF) ^ 0x5A5A5A5A


def bc_clear_count(d, level=3):
    """what the OS does (src/store.c store_boot_ok): level 1 = main loop up (~2 s), 2 = healthy for minutes, 3 = orderly power-off"""
    w = list(bc_block(d))
    if level != 2:
        w[1] = 0
    if level >= 2:
        if (w[2] & 0xF) == 2 and w[4]:
            w[4] = 0
            w[2] |= 0x10                                     # raw copy healthy: OS.BIN is on probation
        elif (w[2] & 0xF) == 1 and (w[2] & 0x10):
            w[2] &= ~0x10
        w[2] &= ~0xFF00
    w[5] = bc_sum(w)
    struct.pack_into("<6I", d, 2047 * 512, *w)


def src_of(mu):
    return struct.unpack_from("<I", bytes(mu.mem_read(0xAC00, 0x880)), 0x160)[0]


def t_safe_boot():
    old, new = os_image(8, 50000, b"raw old"), os_image(9, 52000, b"file new")
    d = make_card(old)
    f, et, e = file_entry(d, b"OS      BIN")
    f2 = F.Fat(d)
    f2.next = 100000
    cl = f2.alloc((len(new) + 511) // 512)
    f2.write_chain(cl, new)
    struct.pack_into("<HH", d, e + 20, cl[0] >> 16, 0)
    struct.pack_into("<H", d, e + 26, cl[0] & 0xFFFF)
    struct.pack_into("<I", d, e + 28, len(new))
    crc_new = struct.unpack_from("<I", new, 0x18)[0]
    # 1. normal start: the file, the record counts the start; a healthy OS clears the count
    mu, soc, pc = run(d)
    assert pc == ENTRY and os_in_dram(mu, new) and src_of(mu) == 1
    magic, count, src, last, bad, chk = bc_block(d)
    assert magic == 0x544F4F42 and count == 1 and src == 1 and last == crc_new and bad == 0
    bc_clear_count(d)
    # 2. the OS crashes before it gets healthy: two more starts of the file, the third start skips it (raw copy), the bad CRC is remembered
    for i in range(2):
        mu, soc, pc = run(d)
        assert pc == ENTRY and os_in_dram(mu, new) and src_of(mu) == 1, i
    assert bc_block(d)[1] == 2
    mu, soc, pc = run(d)
    assert pc == ENTRY and os_in_dram(mu, old) and src_of(mu) == 2, "third start: the raw copy"
    assert bc_block(d)[4] == crc_new
    mu, soc, pc = run(d)                                     # (no healthy mark yet: still on the raw copy, the record is not touched by the file)
    assert os_in_dram(mu, old) and src_of(mu) == 2, "the crashing OS.BIN stays skipped until a raw session got healthy"
    bc_clear_count(d)                                        # the raw copy got healthy: OS.BIN gets one more try (probation) - see t_e1
    mu, soc, pc = run(d)
    assert os_in_dram(mu, new) and src_of(mu) == 1
    mu, soc, pc = run(d)                                     # it crashed again: one crash is enough now
    assert os_in_dram(mu, old) and src_of(mu) == 2 and bc_block(d)[4] == crc_new
    # 3. a NEW OS.BIN (other payload CRC) gets its chance again
    newer = os_image(10, 53000, b"file newer")
    f3 = F.Fat(d)
    f3.next = 110000
    cl = f3.alloc((len(newer) + 511) // 512)
    f3.write_chain(cl, newer)
    struct.pack_into("<HH", d, e + 20, cl[0] >> 16, 0)
    struct.pack_into("<H", d, e + 26, cl[0] & 0xFFFF)
    struct.pack_into("<I", d, e + 28, len(newer))
    mu, soc, pc = run(d)
    assert os_in_dram(mu, newer) and src_of(mu) == 1
    print("   safe boot: 2 unhealthy starts -> OS.BIN skipped (raw copy), a different OS.BIN is tried at once")
    # 4. the raw copy fails too (two unhealthy starts): the camera switches off, count forgotten
    d = make_card(old)
    f, et, e = file_entry(d, b"OS      BIN")
    d[e] = 0xE5                                              # no file: raw copy only
    for i in range(2):
        mu, soc, pc = run(d)
        assert pc == ENTRY and src_of(mu) == 2
    mu, soc, pc = run(d)
    assert pc == POFF, "raw copy unhealthy twice: the camera switches off (never FEL with the power latched)"
    assert bc_block(d)[1] == 0
    mu, soc, pc = run(d)
    assert pc == ENTRY, "the next power-on tries again"
    print("   raw copy unhealthy twice: the camera switches off, the next power-on starts normally again")
    # 5. SAVE held at power-on: the raw copy
    d = make_card(old)
    f, et, e = file_entry(d, b"OS      BIN")
    mu, soc, pc = run(d, last_key=0x0108)
    assert pc == ENTRY and src_of(mu) == 2
    print("   SAVE held at power-on: raw copy first")


def t_e1():
    """E1: only real crashes count"""
    old, new = os_image(11, 50000, b"raw old"), os_image(12, 52000, b"file new")

    def card_with_file():
        d = make_card(old)
        f, et, e = file_entry(d, b"OS      BIN")
        f2 = F.Fat(d)
        f2.next = 100000
        cl = f2.alloc((len(new) + 511) // 512)
        f2.write_chain(cl, new)
        struct.pack_into("<HH", d, e + 20, cl[0] >> 16, 0)
        struct.pack_into("<H", d, e + 26, cl[0] & 0xFFFF)
        struct.pack_into("<I", d, e + 28, len(new))
        return d, struct.unpack_from("<I", new, 0x18)[0]
    d, crc_new = card_with_file()
    # 1. ten quick on / off cycles: every orderly end clears the count -> OS.BIN is never blacklisted
    for i in range(10):
        mu, soc, pc = run(d)
        assert pc == ENTRY and os_in_dram(mu, new) and src_of(mu) == 1, i
        bc_clear_count(d)
    assert bc_block(d)[4] == 0
    # 2. charge-only starts (boot reason 0x0108), boot reason 0: not counted, whatever happens afterwards
    for reason in (0x0108, 0x0108, 0x0108, 0x0108, 0x0108, 0x0000, 0x0108):
        mu, soc, pc = run(d, reason=reason)
        assert pc == ENTRY and os_in_dram(mu, new) and src_of(mu) == 1
    assert bc_block(d)[1] == 0 and bc_block(d)[4] == 0, bc_block(d)
    # 3. the same with the OS never clearing anything (charge screen, switched off at once): still not counted
    for i in range(6):
        mu, soc, pc = run(d, reason=0x0108)
    assert bc_block(d)[1] == 0
    print("   10 quick on/off cycles and 13 charge-only / reason-0 starts: never counted, OS.BIN keeps starting")
    # 4. a genuine crash loop (button starts that never get up): file twice, then the raw copy, blacklisted but NOT for good
    for i in range(2):
        mu, soc, pc = run(d)
        assert os_in_dram(mu, new) and src_of(mu) == 1
    mu, soc, pc = run(d)
    assert os_in_dram(mu, old) and src_of(mu) == 2 and bc_block(d)[4] == crc_new
    mu, soc, pc = run(d, reason=0x0108)                       # a charge-only start in between does not disturb the state
    assert os_in_dram(mu, old) and bc_block(d)[4] == crc_new and bc_block(d)[1] == 1
    bc_clear_count(d)                                         # the raw copy was healthy: OS.BIN is tried again, on probation
    assert bc_block(d)[4] == 0 and bc_block(d)[2] & 0x10
    mu, soc, pc = run(d)
    assert os_in_dram(mu, new) and src_of(mu) == 1, "OS.BIN gets another chance after a healthy raw session"
    mu, soc, pc = run(d)                                      # it crashed again: ONE crash is enough now
    assert os_in_dram(mu, old) and src_of(mu) == 2 and bc_block(d)[4] == crc_new
    bc_clear_count(d)
    mu, soc, pc = run(d)
    assert os_in_dram(mu, new)
    bc_clear_count(d)                                         # healthy this time: probation over
    assert not bc_block(d)[2] & 0x10
    for i in range(2):
        mu, soc, pc = run(d)
        assert os_in_dram(mu, new), "a good OS.BIN is not on probation any more"
    print("   crash loop: OS.BIN skipped after 2 crashes, retried after a healthy raw session (1 crash on probation), never blacklisted for good")
    # 5. a card layout the OS would not write to (partition below LBA 2048): no record is written at all
    d2, _ = card_with_file()
    struct.pack_into("<I", d2, 0x1BE + 8, 63)
    ref = bytes(d2[2047 * 512:2048 * 512])
    mu, soc, pc = run(d2)
    assert bytes(d2[2047 * 512:2048 * 512]) == ref
    print("   partition below LBA 2048: the loader writes no record")


RUN_A, RUN_M = 0x80001010, 0x214E5552                          # the OS's "RUN!" marker (src/fault.h)
CRAS_A, CRAS_M = 0x80001000, 0x53415243                        # the fault handler's crash block


def crashes(d):
    return (bc_block(d)[2] >> 8) & 0xFF


def t_r1():
    """R1: crashes AFTER the 2 s window count too - the DRAM markers of the previous session"""
    old, new = os_image(21, 50000, b"raw old"), os_image(22, 52000, b"file new")

    def card_with_file():
        d = make_card(old)
        f, et, e = file_entry(d, b"OS      BIN")
        f2 = F.Fat(d)
        f2.next = 100000
        cl = f2.alloc((len(new) + 511) // 512)
        f2.write_chain(cl, new)
        struct.pack_into("<HH", d, e + 20, cl[0] >> 16, 0)
        struct.pack_into("<H", d, e + 26, cl[0] & 0xFFFF)
        struct.pack_into("<I", d, e + 28, len(new))
        return d, struct.unpack_from("<I", new, 0x18)[0]
    d, crc_new = card_with_file()
    # 1. the OS gets up (count cleared at ~2 s) and dies later - twice: the second start sees the second crash and skips OS.BIN
    mu, soc, pc = run(d)
    assert os_in_dram(mu, new) and src_of(mu) == 1 and bc_block(d)[1] == 1 and crashes(d) == 0
    assert struct.unpack_from("<I", mu.mem_read(RUN_A, 4))[0] == 0, "the marker is consumed"
    bc_clear_count(d, 1)
    mu, soc, pc = run(d, dram=[(RUN_A, RUN_M)])                    # crash #1 (reset by the watchdog, the OS had cleared the count)
    assert os_in_dram(mu, new) and src_of(mu) == 1 and crashes(d) == 1 and bc_block(d)[1] == 1, bc_block(d)
    assert struct.unpack_from("<I", mu.mem_read(RUN_A, 4))[0] == 0
    bc_clear_count(d, 1)
    mu, soc, pc = run(d, dram=[(RUN_A, RUN_M)])                    # crash #2
    assert os_in_dram(mu, old) and src_of(mu) == 2 and bc_block(d)[4] == crc_new and crashes(d) == 0 and bc_block(d)[1] == 1, bc_block(d)
    bc_clear_count(d, 1)                                           # the raw session is "up" but not yet healthy: OS.BIN stays skipped (lifting needs level 2 / 3)
    mu, soc, pc = run(d)
    assert os_in_dram(mu, old) and bc_block(d)[4] == crc_new
    print("   R1: two crashes after the 2 s window (RUN! marker) -> OS.BIN skipped, raw copy")
    # 2. the same through the fault handler's block (CRAS) - and whatever the boot reason says (charge-only start after a crash)
    d, crc_new = card_with_file()
    mu, soc, pc = run(d, dram=[(CRAS_A, CRAS_M)], reason=0x0108)
    assert os_in_dram(mu, new) and crashes(d) == 1 and bc_block(d)[1] == 0, bc_block(d)
    bc_clear_count(d, 1)
    assert crashes(d) == 1, "level 1 (main loop up) does not forget a crash"
    mu, soc, pc = run(d, dram=[(CRAS_A, CRAS_M)], reason=0x0108)
    assert os_in_dram(mu, old) and src_of(mu) == 2 and bc_block(d)[4] == crc_new
    print("   R1: the fault handler's CRAS block counts as well, whatever the boot reason is")
    # 3. a power loss leaves other things in the DRAM (garbage / zero): nothing counted
    d, crc_new = card_with_file()
    for junk in (0, 0xFFFFFFFF, 0x214E5553, 0x12345678):
        mu, soc, pc = run(d, dram=[(RUN_A, junk), (CRAS_A, junk)])
        assert os_in_dram(mu, new) and crashes(d) == 0, bc_block(d)
        bc_clear_count(d, 1)
    assert bc_block(d)[4] == 0
    print("   R1: other DRAM contents (power loss) never count")
    # 4. an orderly power-off / minutes of healthy running clear the crash count
    d, crc_new = card_with_file()
    mu, soc, pc = run(d, dram=[(RUN_A, RUN_M)])
    assert crashes(d) == 1
    bc_clear_count(d, 3)
    assert crashes(d) == 0
    mu, soc, pc = run(d, dram=[(RUN_A, RUN_M)])
    bc_clear_count(d, 2)
    assert crashes(d) == 0 and bc_block(d)[1] == 1                 # level 2 forgets the crash, not the count (that went at level 1)
    for i in range(4):                                             # crash, healthy for minutes, crash, ... never accumulates
        bc_clear_count(d, 1)
        mu, soc, pc = run(d, dram=[(RUN_A, RUN_M)])
        assert os_in_dram(mu, new) and bc_block(d)[4] == 0, i
        bc_clear_count(d, 2)
    print("   R1: healthy for minutes / an orderly power-off forget earlier crashes")
    # 5. probation (after a healthy raw session): ONE crash after the 2 s window is enough
    d, crc_new = card_with_file()
    w = list(bc_block(d))
    w[0], w[1], w[2], w[3], w[4] = 0x544F4F42, 0, 0x11, crc_new, 0
    w[5] = bc_sum(w)
    struct.pack_into("<6I", d, 2047 * 512, *w)
    mu, soc, pc = run(d, dram=[(RUN_A, RUN_M)])
    assert os_in_dram(mu, old) and src_of(mu) == 2 and bc_block(d)[4] == crc_new, bc_block(d)
    print("   R1: OS.BIN on probation: one crash after the 2 s window re-blacklists it")
    # 6. the raw copy that crashes twice: the camera switches off (not FEL), then starts again at the next power-on
    d = make_card(old)
    f, et, e = file_entry(d, b"OS      BIN")
    d[e] = 0xE5
    mu, soc, pc = run(d)
    assert src_of(mu) == 2
    bc_clear_count(d, 1)
    mu, soc, pc = run(d, dram=[(RUN_A, RUN_M)])
    assert pc == ENTRY and crashes(d) == 1
    bc_clear_count(d, 1)
    mu, soc, pc = run(d, dram=[(RUN_A, RUN_M)])
    assert pc == POFF, "the raw copy crashed twice after it was up: the camera goes off"
    assert bc_block(d)[1] == 0 and crashes(d) == 0
    mu, soc, pc = run(d)
    assert pc == ENTRY
    print("   R1: raw copy crashing twice -> power off, normal start at the next power-on")
    # 7. a card layout the OS would not write to (partition below LBA 2048): crash evidence writes nothing
    d2, _ = card_with_file()
    struct.pack_into("<I", d2, 0x1BE + 8, 63)
    ref = bytes(d2[2047 * 512:2048 * 512])
    mu, soc, pc = run(d2, dram=[(RUN_A, RUN_M)])
    assert pc == ENTRY and bytes(d2[2047 * 512:2048 * 512]) == ref
    print("   R1: card layout without room for the record: no write")


def main():
    print("[loader] file / newer file / missing / corrupt / both bad / no card / full init")
    t_file_present()
    t_newer_file_wins()
    t_missing()
    t_corrupt_file()
    t_both_bad()
    t_no_card()
    t_full_init()
    t_safe_boot()
    t_e1()
    t_r1()
    print("emu_loader: ALL OK")


if __name__ == "__main__":
    main()
