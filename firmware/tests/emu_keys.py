#!/usr/bin/env python3
"""
Key policy of out/m3.bin (UI_KEYS.md): walks every screen / editor state, holds every button (MENU, MARK, HOLD, SAVE, side left,
side right) and asserts the rule

    a button has EITHER a long action OR auto-repeat, never both; nothing fires on the release of a long press;
    every long action of a front button is named in the soft-key second line (except the documented developer gesture).

Two AT32 hold models, because the module's exact timing is the owner's to measure (button test screen):
  A  0x04 long at once, then 0x06 hold frames every 40 ms, 0x10 release, plus a trailing 0x01 short (worst case)
  B  0x06 hold frames from the very press, 0x04 only after 1 s, release, trailing 0x01 short

Plus the bug the owner hit: in the distance editor a preset is chosen with short presses (MENU long = preset list, HOLD / MARK
= down / up, MENU = choose); holding + / - only scrolls the value (accelerating), never jumps to a preset; Back restores.
Usage: emu_keys.py [walk] [model_b] [editor]
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m3 as T                                       # noqa: E402
import emu_ui as UI                                      # noqa: E402

CELL_MASK = [0x04, 0x01, 0x02, 0x08, 0x10, 0x20]        # MENU, MARK, HOLD, SAVE (ui_keymap) + side left / right
NAMES = ["MENU", "MARK", "HOLD", "SAVE", "LEFT", "RIGHT"]
SC = dict(LIVE=0, PAL=1, SET=2, ABOUT=3, EDIT=4, GAL=5, VIEW=6, DEBUG=7, BTEST=8, TIME=9, USB=10)
SC_NAME = {v: k for k, v in SC.items()}
E_ID = dict(EMIS=1, DIST=2, RANGE=3, COMP=4, UNITS=5, LIMIT=6, BRIGHT=7, SLEEP=8, OFF=9, LANG=10, VOLUME=11, FMT=12)
KM = {0: "none", 1: "tap", 2: "long", 3: "repeat"}


class K:
    def __init__(self, r):
        self.r = r
        self.stats = T.sym(r.elf, "ui_key_stats")
        self.probe_a = T.sym(r.elf, "ui_probe")
        self.sk = T.sym(r.elf, "SK")
        self.gset = T.sym(r.elf, "g_set")

    def st(self):
        return struct.unpack("<4I", bytes(self.r.mu.mem_read(self.stats, 16)))

    def probe(self):
        p = struct.unpack("<8I", bytes(self.r.mu.mem_read(self.probe_a, 32)))
        return dict(scr=p[0], confirm=p[1], zone=p[2], eid=p[3], modes=[(p[4] >> (4 * c)) & 0xF for c in range(6)], points=p[5], rec=p[6])

    def cstr(self, addr):
        if not addr:
            return ""
        b = bytes(self.r.mu.mem_read(addr, 64))
        return b.split(b"\0")[0].decode("utf-8", "replace")

    def second_line(self, cell):
        """soft-key second line above physical front button `cell` (struct sk { l[4]; s[4]; })"""
        p = struct.unpack("<I", bytes(self.r.mu.mem_read(self.sk + 16 + 4 * cell, 4)))[0]
        return self.cstr(p)

    def u16(self, off):
        return struct.unpack("<H", bytes(self.r.mu.mem_read(self.gset + off, 2)))[0]

    def u8(self, off):
        return self.r.mu.mem_read(self.gset + off, 1)[0]

    # ---- key frames
    def frame(self, ev, cell):
        self.r.key(ev, CELL_MASK[cell])

    def tap(self, cell, wait=0.25):
        self.frame(0x01, cell)
        self.r.run_for(wait)

    def hold(self, cell, secs=0.9, model="A", trailing_short=True):
        t = 0.0
        if model == "A":
            self.frame(0x04, cell)
        while t < secs:
            self.r.run_for(0.04)
            t += 0.04
            if model == "B" and abs(t - 1.0) < 0.02:
                self.frame(0x04, cell)
            self.frame(0x06, cell)
        self.r.run_for(0.04)
        self.frame(0x10, cell)
        if trailing_short:                                 # a firmware that reports the short on release must not act on it
            self.frame(0x01, cell)
        self.r.run_for(0.45)

    def home(self):
        for _ in range(10):
            p = self.probe()
            if p["scr"] == SC["LIVE"] and not p["confirm"]:
                if p["rec"]:                               # MARK held on live started a screen recording: stop it (its card writes slow the
                    self.hold(1, 0.7, "A", trailing_short=False)       # emulated main loop down and would delay the next taps)
                    assert not self.probe()["rec"], self.probe()
                if p["points"]:                            # recorded points add the "clear points" row on top of Settings: clear them
                    self.tap(0, 0.3)                       # MENU: Settings, opened on that row
                    self.tap(0, 0.3)                       # MENU: clear -> live
                    assert self.probe()["points"] == 0 and self.probe()["scr"] == SC["LIVE"], self.probe()
                return
            self.tap(3, 0.3)                               # physical SAVE = back / cancel everywhere
        raise AssertionError("cannot get back to the live screen: %s" % self.probe())

    def row(self, idx):
        for _ in range(20):
            self.frame(0x01, 1)
            self.r.run_for(0.05)
        for _ in range(idx):
            self.frame(0x01, 2)
            self.r.run_for(0.05)
        self.r.run_for(0.2)


# screen states: (name, recipe from live, expected scr, expected editor id or None, expected zone or None)
# recipe steps: ("tap", cell) / ("long", cell) / ("row", settings index) / ("wait", s)
STATES = [
    ("live", [], "LIVE", None, None),
    ("palette sheet", [("tap", 3)], "PAL", None, None),
    ("settings", [("tap", 0)], "SET", None, None),
    ("about", [("tap", 0), ("row", 15), ("tap", 0)], "ABOUT", None, None),
    ("diagnostics", [("tap", 0), ("long", 3)], "DEBUG", None, None),
    ("button test", [("tap", 0), ("row", 15), ("tap", 0), ("tap", 2), ("tap", 0)], "BTEST", None, None),
    ("emissivity: value", [("tap", 0), ("row", 0), ("tap", 0)], "EDIT", "EMIS", 0),
    ("emissivity: materials", [("tap", 0), ("row", 0), ("tap", 0), ("long", 0)], "EDIT", "EMIS", 1),
    ("distance: value", [("tap", 0), ("row", 1), ("tap", 0)], "EDIT", "DIST", 0),
    ("distance: presets", [("tap", 0), ("row", 1), ("tap", 0), ("long", 0)], "EDIT", "DIST", 1),
    ("compensation", [("tap", 0), ("row", 3), ("tap", 0)], "EDIT", "COMP", 0),
    ("alarm limit", [("tap", 0), ("row", 6), ("tap", 0)], "EDIT", "LIMIT", 0),
    ("volume", [("tap", 0), ("row", 8), ("tap", 0)], "EDIT", "VOLUME", 0),
    ("brightness", [("tap", 0), ("row", 9), ("tap", 0)], "EDIT", "BRIGHT", 0),
    ("choice: range", [("tap", 0), ("row", 2), ("tap", 0)], "EDIT", "RANGE", None),
    ("choice: sleep", [("tap", 0), ("row", 10), ("tap", 0)], "EDIT", "SLEEP", None),
    ("date / time", [("tap", 0), ("row", 14), ("tap", 0)], "TIME", None, None),
    ("gallery", [("tap", 0), ("row", 16), ("tap", 0), ("wait", 1.0)], "GAL", None, None),
    ("viewer", [("tap", 0), ("row", 16), ("tap", 0), ("wait", 1.0), ("tap", 0), ("wait", 1.0)], "VIEW", None, None),
    ("delete confirmation", [("tap", 0), ("row", 16), ("tap", 0), ("wait", 1.0), ("long", 0)], "GAL", None, None),
]
DEV_GESTURES = {("SET", 3)}                                # long SAVE on the settings list = diagnostics (documented, unlabelled)


def reach(k, recipe, scr, eid, zone, name):
    for step in recipe:
        if step[0] == "tap":
            k.tap(step[1])
        elif step[0] == "long":
            k.hold(step[1], 0.7, "A", trailing_short=False)
        elif step[0] == "row":
            k.row(step[1])
        else:
            k.r.run_for(step[1])
    p = k.probe()
    assert p["scr"] == SC[scr], (name, "reached", SC_NAME.get(p["scr"]), p)
    if eid is not None:
        assert p["eid"] == E_ID[eid], (name, p)
    if zone is not None:
        assert p["zone"] == zone, (name, p)
    if name == "delete confirmation":
        assert p["confirm"] == 1, (name, p)
    return p


def walk(model="A", states=STATES, cells=range(6)):
    d = UI.photos_card()
    UI.put_settings(d, palette=5)
    r = T.Run("keys-" + model, spl=True, card=d)
    UI.waitlive(r)
    k = K(r)
    table = []
    for name, recipe, scr, eid, zone in states:
        here = False
        for cell in cells:
            p = k.probe()
            if not here or not (p["scr"] == SC[scr] and (eid is None or p["eid"] == E_ID[eid]) and (zone is None or p["zone"] == zone) and
                                p["confirm"] == (1 if name == "delete confirmation" else 0)):
                k.home()                                   # the last hold left this state: navigate again
                p = reach(k, recipe, scr, eid, zone, name)
                here = True
            mode = p["modes"][cell]
            label = k.second_line(cell) if cell < 4 else ""
            s0 = k.st()
            k.hold(cell, 0.9, model)
            s1 = k.st()
            dsh, dlg, drp = s1[1] - s0[1], s1[2] - s0[2], s1[3] - s0[3]
            assert not (dlg and drp), (name, NAMES[cell], "long AND repeat", dlg, drp)
            assert dsh == 0, (name, NAMES[cell], "an action fired on the release of a long press", dsh)
            if mode == 2:
                assert dlg == 1 and drp == 0, (name, NAMES[cell], "long button", dlg, drp)
            elif mode == 3:
                assert drp >= 3 and dlg == 0, (name, NAMES[cell], "repeat button", dlg, drp)
            else:
                assert dlg == 0 and drp == 0, (name, NAMES[cell], KM[mode], dlg, drp)
            if dlg and cell < 4 and (scr, cell) not in DEV_GESTURES:
                assert label.strip(), (name, NAMES[cell], "long action without a second-line label")
            table.append((name, NAMES[cell], KM[mode], label, dlg, drp))
    return r, table


def t_walk():
    r, table = walk("A")
    print("   %d screen states x 6 buttons held (model A: 0x04 at once, 0x06 every 40 ms, release + trailing short):" % len(STATES))
    cur = None
    for name, b, mode, label, dlg, drp in table:
        if name != cur:
            cur = name
            print("     %-22s" % name, end="")
        print(" %s=%s%s" % (b, mode, ("(%s)" % label) if label and mode == "long" else ""), end="")
        if b == "RIGHT":
            print()
    print("   rule holds everywhere: no button has a long action and auto-repeat; no action on the release of a long press; long actions labelled")


def t_model_b():
    sub = [s for s in STATES if s[0] in ("live", "distance: value", "distance: presets", "gallery", "settings")]
    walk("B", sub)
    print("   model B (hold frames from the press, 0x04 after 1 s): same rule on live / distance editor / gallery / settings")


def t_editor():
    d = UI.photos_card(1)
    UI.put_settings(d, palette=5, distance=30)
    r = T.Run("keys-editor", spl=True, card=d)
    UI.waitlive(r)
    k = K(r)
    reach(k, [("tap", 0), ("row", 1), ("tap", 0)], "EDIT", "DIST", 0, "distance")
    assert k.u16(4) == 30
    assert k.second_line(0) == "утр.: пресети", k.second_line(0)      # MENU long is named
    # holding + scrolls the value (accelerating) - it never jumps to a preset
    s0 = k.st()
    k.hold(2, 2.0, "A")
    v = k.u16(4)
    s1 = k.st()
    assert s1[2] == s0[2] and s1[3] - s0[3] >= 10, (s0, s1)
    assert k.probe()["zone"] == 0 and v > 30 + 10 and v not in (100, 300, 1000), v
    k.hold(1, 2.0, "A")                                       # - back down
    assert k.u16(4) < v
    # MENU long: the preset list; HOLD / MARK short = down / up; MENU short = choose it (and done)
    k.hold(0, 0.7, "A", trailing_short=False)
    p = k.probe()
    assert p["scr"] == SC["EDIT"] and p["zone"] == 1, p
    k.tap(1)
    k.tap(1)
    k.tap(1)                                                  # top: 30 cm
    k.tap(2)
    k.tap(2)                                                  # 300 cm
    k.tap(0)
    p = k.probe()
    assert p["scr"] == SC["SET"] and k.u16(4) == 300, (p, k.u16(4))
    print("   distance editor: holding + / - scrolls only (accelerating, %d -> %d cm), MENU long -> presets, HOLD x2 + MENU = 300 cm" % (30, v))
    # Back cancels: the value of the entry comes back
    k.tap(0)                                                  # open the distance editor again
    reach(k, [], "EDIT", "DIST", 0, "distance again")
    for _ in range(4):
        k.tap(2, 0.1)
    assert k.u16(4) == 304
    k.tap(3)
    assert k.probe()["scr"] == SC["SET"] and k.u16(4) == 300, k.u16(4)
    # emissivity: material list chosen with short presses only
    k.row(0)
    k.tap(0)
    reach(k, [], "EDIT", "EMIS", 0, "emissivity")
    k.hold(0, 0.7, "A", trailing_short=False)                 # the list opens at the nearest material: paint (0.95)
    assert k.probe()["zone"] == 1 and k.second_line(0) == "утр.: значення", k.second_line(0)
    k.tap(2)                                                  # steel 0.80
    k.tap(0)
    assert k.u8(2) == 80, k.u8(2)
    print("   Back restores the value of the entry; emissivity material chosen with short presses (0.80)")


def main():
    print("[keys] one key policy for every screen (UI_KEYS.md)")
    scen = {"walk": t_walk, "model_b": t_model_b, "editor": t_editor}
    for n in (sys.argv[1:] or list(scen)):
        scen[n]()
    print("emu_keys: ALL OK")


if __name__ == "__main__":
    main()
