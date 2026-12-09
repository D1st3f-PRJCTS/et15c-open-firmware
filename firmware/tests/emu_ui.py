#!/usr/bin/env python3
"""
Renders every screen of out/m3.bin in the Unicorn model and writes out/ui_*.png (thermal layer + the ARGB UI layer
composited exactly like the DEBE does), so the design can be reviewed against the canvas boards without hardware.
Also checks the screen flow: keys -> screens (cells follow ui_keymap: 0 = UP, 1 = DOWN, 2 = RIGHT, 3 = LEFT).

Scenarios: A (Ukrainian, card with photos): live, frozen, palette sheet, settings (3 scroll positions), editors,
about, diagnostics, button test, gallery, photo viewer (+ palette switch), delete confirmation, saved toast;
B calibrating; C alarm; D no signal; E English live + settings.
"""
import math
import os
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m3 as T                                       # noqa: E402
import emu_store as S                                    # noqa: E402
import fatimg as F                                       # noqa: E402

OUTD = T.OUT
SHORT, LONG, HOLD = 1, 4, 6
CELL = [0x04, 0x01, 0x02, 0x08]                          # ui_keymap: MENU = OK, MARK = UP, HOLD = DOWN, SAVE = BACK


def put_settings(disk, **kw):
    f = dict(palette=9, range=0, emissivity=95, units=0, distance=30, comp=0, brightness=100, sleep_idx=0, off_idx=0,
             sound=1, alarm_en=0, lang=1, alarm_c=80)
    f.update(kw)
    b = bytearray(56)
    b[0], b[1], b[2], b[3] = f["palette"], f["range"], f["emissivity"], f["units"]
    struct.pack_into("<Hh", b, 4, f["distance"], f["comp"])
    b[8], b[9], b[10], b[11], b[12], b[13] = f["brightness"], f["sleep_idx"], f["off_idx"], f["sound"], f["alarm_en"], f["lang"]
    struct.pack_into("<h", b, 14, f["alarm_c"])
    blk = bytearray(512)
    struct.pack_into("<III", blk, 0, 0x31305345, 1, 56)
    blk[12:68] = b
    struct.pack_into("<I", blk, 68, zlib.crc32(bytes(blk[:68])) & 0xFFFFFFFF)
    disk[2044 * 512:2045 * 512] = blk


def make_photo(num, pal, hot=(130, 60, 63.0), cold=(40, 200, 18.4), base=24.0):
    """a stock-format radiometric BMP: 320x480 RGB565 screen (grey here), metadata, raw plane (1/64 K, 0 at -50 C)"""
    plane = bytearray()
    tmax, tmin = -999.0, 999.0
    for y in range(256):
        for x in range(192):
            t = base + 3.0 * math.sin(x / 31.0) * math.cos(y / 47.0)
            t += (hot[2] - base) * math.exp(-((x - hot[0]) ** 2 + (y - hot[1]) ** 2) / 600.0)
            t += (cold[2] - base) * math.exp(-((x - cold[0]) ** 2 + (y - cold[1]) ** 2) / 900.0)
            tmax, tmin = max(tmax, t), min(tmin, t)
            plane += struct.pack("<H", int((t + 50.0) * 64))
    hdr = bytearray(0x42)
    hdr[0:2] = b"BM"
    struct.pack_into("<IIIII", hdr, 2, 320 * 480 * 2 + 0x42, 0, 0x42, 40, 320)
    struct.pack_into("<IHHIIIIII", hdr, 22, 480, 1, 16, 3, 320 * 480 * 2, 0, 0, 0, 0)
    struct.pack_into("<III", hdr, 0x36, 0xF800, 0x07E0, 0x001F)
    pix = b"\x10\x84" * (320 * 480)
    m = bytearray(60)
    m[0:5] = b"FR03E"
    struct.pack_into("<HHHH", m, 0x10, 200, 60, 320, 480)
    struct.pack_into("<HH", m, 0x1C, 192, 256)
    m[0x20], m[0x21] = 0, 0
    struct.pack_into("<H", m, 0x22, 95)
    struct.pack_into("<iii", m, 0x24, int(tmax * 10), int(tmin * 10), int(plane and 25 * 10))
    m[0x34] = pal
    m[0x3B] = sum(m[:0x3B]) & 0xFF
    return bytes(hdr) + pix + bytes(m) + bytes(plane)


def photos_card(n=7):
    d, fat, cl = S.card_with_stock(stock_files=False)
    pals = [5, 9, 3, 0, 8, 10, 2]
    for i in range(n):
        data = make_photo(i + 1, pals[i % len(pals)], hot=(60 + 15 * i, 60 + 18 * i, 55.0 + 4 * i), cold=(150 - 12 * i, 200 - 10 * i, 17.0 + i))
        fat.add_file(cl, b"IR%-6dBMP" % (i + 1), data)
    return d


def waitlive(r):
    """the picture appears after the module init script (about 14 s in the model)"""
    r.run(lambda r: r.probe("frames") > 10, cap_s=r.soc.t / T.HZ + 40)
    r.run_for(0.5)


def shot(r, name):
    r.run_for(0.35)
    r.png(name)
    print("   ->", name)


def goto_row(r, idx):
    for _ in range(18):
        tap(r, 0 if False else 1, SHORT, 0.06)
    for _ in range(idx):
        tap(r, 2, SHORT, 0.06)
    r.run_for(0.3)


def tapx(r, cell, kind=SHORT, wait=0.35):
    """non-live screens: the soft keys are written (back, up, down, select), MENU / SAVE are mirrored"""
    tap(r, 3 - cell if cell in (0, 3) else cell, kind, wait)


def tap(r, cell, kind=SHORT, wait=0.35):
    r.key(kind, CELL[cell])
    if kind == LONG:                                       # a long press ends with its release frame (UI_KEYS.md)
        r.run_for(0.05)
        r.key(0x10, CELL[cell])
    r.run_for(wait)


def scen_a():
    print("[A] Ukrainian, card with 7 photos")
    d = photos_card()
    put_settings(d, palette=5, sleep_idx=0, off_idx=0, alarm_c=80)
    r = T.Run("A", spl=True, card=d)
    waitlive(r)
    shot(r, "ui_live.png")
    tap(r, 2, SHORT)                                       # freeze
    shot(r, "ui_live_frozen.png")
    tap(r, 2, SHORT)
    tap(r, 0, LONG)                                        # record a point
    tap(r, 0, LONG)
    shot(r, "ui_live_points.png")
    tap(r, 3, SHORT)                                       # palette sheet
    shot(r, "ui_palette.png")
    tapx(r, 2, SHORT)
    tapx(r, 2, SHORT)
    shot(r, "ui_palette_next.png")
    tapx(r, 0, SHORT)                                       # back: restores
    tap(r, 0, SHORT)                                       # menu
    shot(r, "ui_settings.png")
    goto_row(r, 8)
    shot(r, "ui_settings_scrolled.png")
    goto_row(r, 17)
    shot(r, "ui_settings_end.png")
    goto_row(r, 0)
    tapx(r, 3, SHORT)                                       # emissivity editor
    shot(r, "ui_edit_emissivity.png")
    for _ in range(5):
        tapx(r, 1, SHORT, 0.1)
    shot(r, "ui_edit_emissivity_090.png")
    tapx(r, 0, SHORT)
    goto_row(r, 1)
    tapx(r, 3, SHORT)
    shot(r, "ui_edit_distance.png")
    tapx(r, 3, LONG)                                        # MENU long: the preset list gets the focus (UI_KEYS.md)
    tapx(r, 2, SHORT)
    shot(r, "ui_edit_distance_presets.png")
    tapx(r, 0, SHORT)
    goto_row(r, 3)
    tapx(r, 3, SHORT)                                       # compensation
    shot(r, "ui_edit_comp.png")
    tapx(r, 0, SHORT)
    goto_row(r, 14)                                        # date and time
    tapx(r, 3, SHORT)
    tapx(r, 3, SHORT)
    shot(r, "ui_edit_time.png")
    tapx(r, 0, SHORT)
    goto_row(r, 10)                                        # screen sleep
    tapx(r, 3, SHORT)
    shot(r, "ui_edit_choice.png")
    tapx(r, 0, SHORT)
    goto_row(r, 16)                                        # gallery
    tapx(r, 3, SHORT)
    r.run_for(4.0)                                         # thumbnails load one per frame
    shot(r, "ui_gallery.png")
    for _ in range(4):
        tapx(r, 2, SHORT, 0.2)
    r.run_for(3.0)
    shot(r, "ui_gallery_row2.png")
    tapx(r, 3, SHORT, 1.5)                                  # open viewer
    shot(r, "ui_viewer.png")
    tapx(r, 3, SHORT)                                       # next palette
    shot(r, "ui_viewer_palette.png")
    tapx(r, 3, LONG)
    shot(r, "ui_confirm_delete.png")
    tapx(r, 0, SHORT)                                       # cancel
    tapx(r, 0, SHORT)                                       # back to the grid
    tapx(r, 0, SHORT)                                       # back to settings
    goto_row(r, 15)                                        # about
    tapx(r, 3, SHORT)
    shot(r, "ui_about.png")
    tapx(r, 3, SHORT)                                       # diagnostics (first link)
    shot(r, "ui_diagnostics.png")
    tapx(r, 0, SHORT)
    tapx(r, 2, SHORT)
    tapx(r, 3, SHORT)                                       # button test
    r.key(SHORT, 0x04); r.run_for(0.3); r.key(LONG, 0x10); r.run_for(0.2)
    r.key(LONG, 0x02)                                       # a held button: long, a run of hold frames, release
    for _ in range(12):
        r.run_for(0.04)
        r.key(HOLD, 0x02)
    r.run_for(0.04)
    r.key(0x10, 0x02)
    r.run_for(0.4)
    shot(r, "ui_buttontest.png")
    tapx(r, 0, SHORT)
    tapx(r, 0, SHORT)                                       # about -> settings
    tapx(r, 0, SHORT)                                       # live
    tap(r, 1, SHORT, 0.1)                                  # snapshot -> toast once the file is written
    r.run(lambda r: r.ui_has(0xFF3DDC84, 40, 60, 280, 140), cap_s=r.soc.t / T.HZ + 15)
    r.run_for(0.4)
    r.png("ui_saved.png")
    print("   -> ui_saved.png")
    return r


def scen_b():
    print("[B] calibrating")
    d = photos_card(1)
    put_settings(d)
    r = T.Run("B", spl=True, card=d)
    start = r.soc.launch_t + int(1.4 * T.HZ)
    r.soc.stall_windows = [(start + int(18.0 * T.HZ), start + int(60.0 * T.HZ))]
    r.run(lambda r: r.probe("state") == T.CAM_CALIBRATING and r.probe("script_done") == 1, cap_s=80)
    shot(r, "ui_calibrating.png")


def scen_c():
    print("[C] alarm")
    d = photos_card(1)
    put_settings(d, alarm_en=1, alarm_c=40)
    r = T.Run("C", spl=True, card=d)
    waitlive(r)
    r.run_for(1.0)
    shot(r, "ui_alarm.png")


def scen_d():
    print("[D] no signal / warm-up")
    d = photos_card(1)
    put_settings(d)
    r = T.Run("D", spl=True, card=d)
    r.soc.launch_t = 10**15                                # module never starts streaming
    r.run_for(5.0)
    shot(r, "ui_nosignal.png")


def scen_e():
    print("[E] English")
    d = photos_card(2)
    put_settings(d, lang=0, palette=2, units=1)
    r = T.Run("E", spl=True, card=d)
    waitlive(r)
    shot(r, "ui_en_live.png")
    tap(r, 0, SHORT)
    shot(r, "ui_en_settings.png")


def scen_f():
    print("[F] screen recording: REC chip, gallery with a video, video viewer")
    d = photos_card(3)
    put_settings(d, palette=5)
    r = T.Run("F", spl=True, card=d)
    waitlive(r)
    tap(r, 1, LONG)                                        # MARK long: recording on
    r.run_for(2.6)
    shot(r, "ui_live_rec.png")
    r.run_for(1.0)
    tap(r, 1, LONG)                                        # off: "video saved" toast
    r.run_for(0.6)
    shot(r, "ui_rec_saved.png")
    r.run_for(3.0)
    tap(r, 0, SHORT)                                       # settings -> gallery
    goto_row(r, 16)
    tapx(r, 3, SHORT)
    r.run_for(4.0)
    shot(r, "ui_gallery_video.png")
    tapx(r, 3, SHORT, 1.5)                                 # the newest entry (the video) in the viewer
    shot(r, "ui_viewer_video.png")
    tapx(r, 3, LONG)
    shot(r, "ui_confirm_delete_video.png")
    tapx(r, 0, SHORT)


def main():
    scen_a()
    scen_f()
    scen_b()
    scen_c()
    scen_d()
    scen_e()
    want = ["ui_live", "ui_live_frozen", "ui_live_points", "ui_palette", "ui_palette_next", "ui_settings", "ui_settings_scrolled",
            "ui_settings_end", "ui_edit_emissivity", "ui_edit_emissivity_090", "ui_edit_distance", "ui_edit_distance_presets", "ui_edit_comp", "ui_edit_time", "ui_edit_choice",
            "ui_gallery", "ui_gallery_row2", "ui_viewer", "ui_viewer_palette", "ui_confirm_delete", "ui_about", "ui_diagnostics",
            "ui_buttontest", "ui_saved", "ui_live_rec", "ui_rec_saved", "ui_gallery_video", "ui_viewer_video", "ui_confirm_delete_video", "ui_calibrating", "ui_alarm", "ui_nosignal", "ui_en_live", "ui_en_settings"]
    for n in want:
        path = os.path.join(OUTD, n + ".png")
        assert os.path.exists(path) and os.path.getsize(path) > 2000, path
    names = sorted(f for f in os.listdir(OUTD) if f.startswith("ui_") and f.endswith(".png"))
    print("PNGs:", ", ".join(names))
    print("emu_ui: done")


if __name__ == "__main__":
    main()
