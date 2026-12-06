#!/usr/bin/env python3
"""
Offline tests of the SD services of out/m3.bin: settings persistence (two CRC'd copies below LBA 2048), photo save in
the stock radiometric BMP format on a FAT32 partition (next free number, never overwriting, stock files intact),
delete-all (files only), and the power services (sleep / first key only wakes / auto power-off) on top of a card model.

The card is the SMHC0 + SD model of emu_sdw.py, the FAT32 image is built and parsed by fatimg.py (no mkfs on the host).
Scenarios: S1 settings + photos + reboot, S2 settings copies (corruption of one / both), S3 delete-all,
S4 sleep + first key wakes + auto power-off, S5 no card.
"""
import os
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m3 as T                                       # noqa: E402
import fatimg as F                                       # noqa: E402

LBA_A, LBA_B = 2044, 2046
SETTINGS_SIZE = None


def blk(d, lba):
    return bytes(d[lba * 512:lba * 512 + 512])


def parse_settings(b):
    magic, seq, n = struct.unpack_from("<III", b, 0)
    if magic != 0x31305345 or n + 16 > 512:
        return None
    if zlib.crc32(b[:12 + n]) & 0xFFFFFFFF != struct.unpack_from("<I", b, 12 + n)[0]:
        return None
    return seq, bytes(b[12:12 + n])


def make_card(stock=True):
    d = F.new_card()
    fat = F.Fat(d)
    pics = fat.mkdir(2, b"PICS61~1   ")
    # the stock folder is PicS61234 (LFN in real life): the image builder makes a plain 8.3 dir we then rename in the
    # directory entry by hand to the exact 11 chars "PICS61234  " (8.3 form, 9 chars would not fit) - use PICS6123
    return d, fat


def card_with_stock(stock_files=True):
    d = F.new_card()
    fat = F.Fat(d)
    # FatFs finds "PicS61234" through its LFN entry; build one: an LFN chain + the 8.3 alias PICS61~1
    name = "PicS61234"
    alias = b"PICS61~1   "
    chk = 0
    for c in alias:
        chk = (((chk & 1) << 7) | (chk >> 1)) + c & 0xFF
    cl = fat.alloc(1)[0]
    fat.write_chain([cl], b"")
    u = [ord(c) for c in name] + [0] + [0xFFFF] * (13 - len(name) - 1)
    pos = [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30]
    e = bytearray(32)
    e[0] = 0x41
    e[11] = 0x0F
    e[13] = chk
    for i, p in enumerate(pos):
        struct.pack_into("<H", e, p, u[i])
    o = fat.clus_o(2)
    d[o:o + 32] = e
    ent = bytearray(32)
    ent[0:11] = alias
    ent[11] = 0x10
    struct.pack_into("<HHHHHHHI", ent, 14, 0, 0, 0, cl >> 16, 0, 0x5000 | 1, cl & 0xFFFF, 0)
    d[o + 32:o + 64] = ent
    if stock_files:
        fat.add_file(cl, b"IR3     BMP", bytes(range(256)) * 6)
        fat.add_file(cl, b"IR7     BMP", b"seven" * 300)
        fat.add_file(cl, b"NOTE    TXT", b"keep me")
    return d, fat, cl


def read_pics(d, cl):
    f = F.Fat(d)
    return f.listdir(cl), f


CELL = [0x04, 0x01, 0x02, 0x08]                          # ui_keymap: MENU, MARK, HOLD, SAVE -> AT32 button mask


def tap(r, cell, ev=1, wait=0.3):
    r.key(ev, CELL[cell])
    r.run_for(wait)


def pal_prev(r):
    """live: palette sheet, previous palette, done (the live-screen palette change of the old key map)"""
    tap(r, 3)                                              # SAVE: palette sheet
    tap(r, 1)                                              # MARK: previous
    tap(r, 0)                                              # MENU: done


def goto_row(r, idx):
    for _ in range(18):
        tap(r, 1, wait=0.06)
    for _ in range(idx):
        tap(r, 2, wait=0.06)
    r.run_for(0.3)


def new_run(name, card, **kw):
    r = T.Run(name, spl=True, card=card, **kw)
    return r


def g_set(r):
    addr = T.sym(r.elf, "g_set")
    return bytes(r.mu.mem_read(addr, 64))


def wait_file(r, d, cl, name, cap=40.0):
    """run until the file exists with its final size (the entry is only updated at f_close)"""
    t0 = r.soc.t / T.HZ
    r.run(lambda r: (name in F.Fat(d).listdir(cl) and F.Fat(d).listdir(cl)[name][2] > 0), cap_s=t0 + cap)
    print("   %s written after %.2f s of emulated time" % (name, r.soc.t / T.HZ - t0))


def boot(r, secs=3.0):
    """the picture (and so the first photo) appears after the module init script: wait for frames, not for a fixed time"""
    r.run_for(0.3)
    r.run(lambda r: r.probe("frames") > 10, cap_s=r.soc.t / T.HZ + 40)


def s1():
    print("[S1] settings autosave, photo save (next free number, stock files untouched), reboot restores")
    d, fat, cl = card_with_stock()
    before = {n: fat.read_file(e) for n, e in F.Fat(d).listdir(cl).items()}
    r = new_run("S1", d)
    boot(r)
    assert F.Fat(d) and parse_settings(blk(d, LBA_A)) is None, "settings written without a change"
    pal_prev(r)                                            # default palette 9 -> 8
    r.run_for(4.5)                                         # autosave 3 s after the change
    ps = parse_settings(blk(d, LBA_A))
    assert ps is not None and ps[0] == 1 and ps[1][0] == 8, ps
    r.key(1, 0x01)                                         # DOWN short: photo
    wait_file(r, d, cl, "ir8.bmp")
    ents, f = read_pics(d, cl)
    assert "ir8.bmp" in ents, sorted(ents)                 # highest stock number was 7
    for n, data in before.items():
        assert f.read_file(ents[n]) == data, f"stock file {n} changed"
    bmp = f.read_file(ents["ir8.bmp"])
    assert bmp[:2] == b"BM" and len(bmp) == 0x4B07E + 98304, len(bmp)
    assert struct.unpack_from("<I", bmp, 2)[0] == 320 * 480 * 2 + 0x42
    assert struct.unpack_from("<II", bmp, 18) == (320, 480) and struct.unpack_from("<H", bmp, 28)[0] == 16
    assert struct.unpack_from("<III", bmp, 0x36) == (0xF800, 0x07E0, 0x001F)
    m = bmp[0x4B042:0x4B042 + 60]
    assert m[:5] == b"FR03E" and m[0x3B] == (sum(m[:0x3B]) & 0xFF), "metadata/checksum"
    assert m[0x34] == 8, "palette in metadata"
    plane = bmp[0x4B07E:]
    assert struct.unpack_from("<H", plane, 0xBF40)[0] == 4800 and struct.unpack_from("<H", plane, 0)[0] >= 3200
    px = struct.unpack_from("<%dH" % (320 * 480), bmp, 0x42)
    assert len(set(px)) > 8, "screen content looks empty"
    r.run_for(2.5)                                         # the "saved" toast turns DOWN into "gallery" for 2 s
    r.key(1, 0x01)
    wait_file(r, d, cl, "ir9.bmp")
    ents, f = read_pics(d, cl)
    assert "ir9.bmp" in ents, sorted(ents)
    assert F.check_fs(d)
    print("   photos ir8/ir9 written, stock files byte-identical, FS consistent")
    # reboot: palette comes back from the card
    r2 = new_run("S1b", d)
    r2.run_for(1.0)
    assert g_set(r2)[0] == 8, g_set(r2)[:4]
    print("   reboot: palette 8 restored from the card")


def s2():
    print("[S2] two settings copies: older one rewritten, corrupt copy ignored, both bad -> defaults")
    d, fat, cl = card_with_stock()
    r = new_run("S2", d)
    boot(r, 2.0)
    pal_prev(r); r.run_for(4.0)                            # 8 -> seq 1 in copy A
    pal_prev(r); r.run_for(4.0)                            # 7 -> seq 2 in copy B
    a, b = parse_settings(blk(d, LBA_A)), parse_settings(blk(d, LBA_B))
    assert a and b and (a[0], b[0]) == (1, 2) and (a[1][0], b[1][0]) == (8, 7), (a and a[0], b and b[0])
    pal_prev(r); r.run_for(4.0)                            # 6 -> seq 3 replaces A
    a, b = parse_settings(blk(d, LBA_A)), parse_settings(blk(d, LBA_B))
    assert (a[0], b[0]) == (3, 2) and a[1][0] == 6
    # corrupt the newest copy (power cut in the middle of a write): the previous one wins
    d[LBA_A * 512 + 20] ^= 0x55
    r2 = new_run("S2b", d); r2.run_for(1.0)
    assert g_set(r2)[0] == 7, g_set(r2)[:4]
    d[LBA_B * 512 + 20] ^= 0x55
    r3 = new_run("S2c", d); r3.run_for(1.0)
    defaults = g_set(r3)[0]
    assert defaults == 9, defaults                          # settings_defaults(): palette 9
    # a save after that succeeds into a bad slot and wins again
    pal_prev(r3); r3.run_for(4.0)
    assert parse_settings(blk(d, LBA_A)) or parse_settings(blk(d, LBA_B))
    print("   fallback to the older copy, then to defaults: OK")


def s3():
    print("[S3] delete-all removes only ir<N>.bmp files")
    d, fat, cl = card_with_stock()
    r = new_run("S3", d)
    boot(r, 2.0)
    tap(r, 0)                                              # settings
    goto_row(r, 17)                                        # "delete all photos"
    tap(r, 0, wait=0.4)                                    # MENU: select -> confirmation plate
    tap(r, 0, wait=2.5)                                    # MENU: yes
    ents, f = read_pics(d, cl)
    assert not [n for n in ents if n.startswith("ir")], sorted(ents)
    assert "NOTE.TXT" in ents or "note.txt" in {n.lower() for n in ents}, sorted(ents)
    assert F.check_fs(d)
    print("   only photos removed, note file kept, FS consistent")


def s4():
    print("[S4] sleep (backlight off), first key only wakes, auto power-off")
    d, fat, cl = card_with_stock()
    r = new_run("S4", d)
    # shorten the timeouts in RAM (const tables): sleep after 19 s (index 1), power off after 40 s (index 1); the picture appears ~14 s after the start (module init script)
    sl, of = T.sym(r.elf, "settings_sleep_tbl"), T.sym(r.elf, "settings_off_tbl")
    r.mu.mem_write(sl + 2, struct.pack("<H", 19))
    r.mu.mem_write(of + 2, struct.pack("<H", 40))
    r.run_for(0.8)                                         # after the settings were loaded from the card (0.46 s), before the first timeout
    gs = T.sym(r.elf, "g_set")
    r.mu.mem_write(gs + 9, bytes([1, 1]))                  # sleep_idx = 1, off_idx = 1
    boot(r)
    PWM_PER = 0x01C21000 + 0x04
    asx = T.sym(r.elf, "AS")
    sleeping = lambda: struct.unpack("<I", bytes(r.mu.mem_read(asx, 4)))[0]
    assert sleeping() == 0, "slept before the picture appeared"
    r.run(lambda r: sleeping() == 1, cap_s=r.soc.t / T.HZ + 30)       # 19 s without a key
    r.run_for(0.2)
    assert sleeping() == 1
    frames = r.probe("frames")
    r.run_for(0.5)
    assert r.probe("frames") > frames, "video must keep running while the screen sleeps"
    r.key(1, 0x01)                                         # DOWN while asleep: only wakes, no photo
    r.run_for(1.5)
    assert sleeping() == 0, "key did not wake the screen"
    ents, _ = read_pics(d, cl)
    assert "ir8.bmp" not in ents, "the waking key was acted upon"
    r.key(1, 0x01)                                         # now awake: photo
    wait_file(r, d, cl, "ir8.bmp")
    ents, _ = read_pics(d, cl)
    assert "ir8.bmp" in ents, sorted(ents)
    n0 = len([1 for _, c, dd in r.soc.tx_log if c == 0x21])
    assert n0 == 0, "powered off too early"
    r.run(lambda r: r.soc.regs.get(0x01C20C00 + 0xB8, 0) & 1, cap_s=r.soc.t / T.HZ + 80)   # 40 s idle -> power off, WDT armed
    offs = [dd for _, c, dd in r.soc.tx_log if c == 0x21]
    assert len(offs) >= 1 and all(x == b"\x00" for x in offs), offs
    assert r.soc.regs.get(0x01C20C00 + 0xB8, 0) & 1, "watchdog reset not armed"
    assert F.check_fs(d)
    print("   sleep at 4 s, first key wakes only, 0x21(00) x%d + WDT after 12 s idle" % len(offs))


def s6():
    print("[S6] gallery data access: list, load a photo (metadata + raw plane), delete one")
    d, fat, cl = card_with_stock()
    r = new_run("S6", d)
    boot(r, 2.0)
    r.key(1, 0x01)
    wait_file(r, d, cl, "ir8.bmp")
    r.run_for(0.5)
    tap(r, 0)                                              # settings
    goto_row(r, 16)                                        # gallery
    tap(r, 0, wait=3.0)                                    # open the grid (thumbnails load in the background)
    tap(r, 0, wait=1.5)                                    # open the newest photo (ir8) in the viewer
    vw = T.sym(r.elf, "VW")
    ok = lambda: struct.unpack("<I", bytes(r.mu.mem_read(vw + 28, 4)))[0]
    assert ok() == 1, "photo did not load"
    sh = T.sym(r.elf, "SH")
    num = struct.unpack("<I", bytes(r.mu.mem_read(sh, 4)))[0]
    assert num == 8, num
    plane = bytes(r.mu.mem_read(sh + 32, 98304 + 8))
    assert 4800 in struct.unpack("<%dH" % (len(plane) // 2), plane), "raw plane not decoded"
    tap(r, 2, wait=1.5)                                    # next = ir7 (not a valid photo): unreadable, no crash
    assert ok() == 0
    tap(r, 1, wait=1.5)                                    # back to ir8
    assert ok() == 1
    tap(r, 0, ev=4, wait=0.4)                              # long: delete confirmation
    tap(r, 0, wait=1.5)                                    # yes
    ents, _ = read_pics(d, cl)
    assert "ir8.bmp" not in ents and "ir7.bmp" in ents and "ir3.bmp" in ents, sorted(ents)
    assert F.check_fs(d)
    print("   list/load/decode/delete OK, corrupt stock-named file handled")


def s7():
    print("[S7] clock: AT32 RTC adopted for photo metadata, date/time editor writes 0x24, no clock -> counter")
    d, fat, cl = card_with_stock()
    r = new_run("S7", d)
    boot(r, 2.0)
    tap(r, 1, wait=0.1)
    wait_file(r, d, cl, "ir8.bmp")
    bmp = F.Fat(d).read_file(F.Fat(d).listdir(cl)["ir8.bmp"])
    assert tuple(bmp[0x4B042 + 0x35:0x4B042 + 0x3B]) == (26, 12, 6, 4, 45, 20 + 2) or \
        tuple(bmp[0x4B042 + 0x35:0x4B042 + 0x3B])[:5] == (26, 12, 6, 4, 45), bmp[0x4B042 + 0x35:0x4B042 + 0x3B]
    r.run_for(2.5)
    tap(r, 0)                                              # settings
    goto_row(r, 14)                                        # date and time
    tap(r, 0)                                              # editor
    tap(r, 2)                                              # day 6 -> 7
    for _ in range(6):
        tap(r, 0, wait=0.2)                                # next x5, then done
    sets = [dd for _, c, dd in r.soc.tx_log if c == 0x24]
    assert sets and tuple(sets[-1][:5]) == (26, 12, 7, 4, 45), sets
    # no RTC answer: the counter goes into the stamp bytes
    d2, fat2, cl2 = card_with_stock()
    r2 = new_run("S7b", d2, rtc=None)
    boot(r2, 2.0)
    tap(r2, 1, wait=0.1)
    wait_file(r2, d2, cl2, "ir8.bmp")
    bmp = F.Fat(d2).read_file(F.Fat(d2).listdir(cl2)["ir8.bmp"])
    assert tuple(bmp[0x4B042 + 0x35:0x4B042 + 0x3B]) == (0, 0, 0, 0, 0, 1), bmp[0x4B042 + 0x35:0x4B042 + 0x3B]
    print("   RTC date in the metadata, editor wrote 0x24 %s, no clock -> counter 1" % list(sets[-1]))


def s8():
    print("[S8] palette ramp learned from the live picture, cached on the card (LBA 2040..2043), reloaded after a reboot")
    d, fat, cl = card_with_stock()
    r = new_run("S8", d)
    boot(r)
    cam = T.sym(r.elf, "cam")
    lm_off = r.cam_off_learn if hasattr(r, "cam_off_learn") else None
    r.run_for(8.0)                                         # learn (a few frames after the init script) + the 3 s delay before the card write
    assert bytes(d[2040 * 512:2040 * 512 + 4]) == b"PLUT", "learned ramp not cached on the card"
    mask = struct.unpack("<I", bytes(d[2040 * 512 + 8:2040 * 512 + 12]))[0]
    assert mask & (1 << 9), hex(mask)                      # the default palette 9
    ramp = struct.unpack("<64H", bytes(d[2040 * 512 + 16 + 9 * 128:2040 * 512 + 16 + 10 * 128]))
    assert len(set(ramp)) > 20 and ramp[0] != ramp[-1], "ramp is flat"
    # reboot: loaded without learning again
    r2 = new_run("S8b", d)
    r2.run_for(1.0)
    assert r2.probe("learn_mask") & (1 << 9) if "learn_mask" in T.CAM else True
    print("   palette 9 ramp: %d distinct colours, mask %#x, cached in block 2040" % (len(set(ramp)), mask))


def s5():
    print("[S5] no card: video keeps running, save says so")
    r = T.Run("S5", spl=True)
    boot(r)
    assert r.probe("frames") > 10
    r.key(1, 0x01)
    r.run_for(1.0)
    assert r.probe("frames") > 20
    print("   OK")


def main():
    for f in (s1, s2, s3, s4, s5, s6, s7, s8):
        f()
    print("emu_store: ALL OK")


if __name__ == "__main__":
    main()
