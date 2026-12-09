# ET15C OS — buttons on every screen

One rule for the whole UI (`src/ui_scr.c`, `key_mode()`): on any screen a button is exactly one of

| kind | short press | held |
|---|---|---|
| **tap** | action | nothing (and nothing on release) |
| **long** | action | ONE long action, then nothing until release (and nothing on release) |
| **repeat** | one step | accelerating auto-repeat (no long action) |

A button never has a long action and auto-repeat together. Every long action of a front button is named in the second line of
its soft-key cell. The only unlabelled gesture is the developer one listed at the end.

Timing (same everywhere): the long action fires after **600 ms** of hold, auto-repeat starts after **400 ms** — or at once when
the AT32 itself reports its "long" frame (0x04), whichever comes first. Auto-repeat then steps every 140 ms, after 1.5 s every
60 ms, after 3 s with the big step (distance 10 cm, emissivity 0.05, alarm limit 10 °C, compensation 0.5 °C, brightness 10 %).
A short report (0x01) that arrives after the long action / a repeat of the same press is dropped. The key that wakes the dark
screen does nothing else (also not when it is held on).

Physical buttons, left to right under the screen: **MENU** (AT32 OK 0x04), **MARK** (UP 0x01), **HOLD** (DOWN 0x02, torch icon),
**SAVE** (BACK 0x08); side buttons **◀** (0x10) and **▶** (0x20); **Power** (0x40).

## Table

| Screen | MENU | MARK | HOLD | SAVE | side ◀ / ▶ |
|---|---|---|---|---|---|
| **Live** | short: Settings (opens on "Clear points" while there are points) · long: add a point (centre temperature, up to 4; no long action and no label with 4) | short: photo (2 s after a photo: open the gallery) · long: screen recording on / off (VIDEO.md) | short: pause / resume (alarm: mute; PC on the cable: USB disk) · long: torch on / off | short: palette sheet · long: next range | tap: palette − / + |
| **Palette sheet** | tap: done (keep) | repeat: previous palette | repeat: next palette | tap: back (restores the palette it opened with) | repeat: previous / next |
| **Settings list** | tap: open / toggle the row ("Clear points (N)" on top while there are points: clears them, back to live) | repeat: up | repeat: down | short: back to live (saves) · long: diagnostics *(developer gesture, unlabelled)* | repeat: up / down |
| **About** | tap: open (diagnostics, button test) | repeat: up | repeat: down | tap: back | repeat: up / down |
| **Value editor** (compensation, alarm limit, brightness, volume) | tap: done (keep) | repeat: − | repeat: + | tap: back = cancel (the value it opened with comes back) | repeat: − / + |
| **Value editor with presets** (emissivity + materials, distance + presets) — value focused | short: done (keep) · long: go to the preset list | repeat: − | repeat: + | tap: back = cancel | repeat: − / + |
| … — preset list focused | short: choose the focused preset (and done) · long: back to the value | repeat: up | repeat: down | tap: back = cancel | repeat: up / down |
| **Choice list** (range, units, sleep, auto-off, language, photo format) | tap: done (keep) | repeat: up (applies as preview) | repeat: down | tap: back = cancel | repeat: up / down |
| **Date / time** | tap: next field / done on the last (sets the clock) | repeat: − (wraps) | repeat: + (wraps) | tap: back = cancel (clock unchanged) | repeat: − / + |
| **Gallery** | short: open the photo · long: delete it (asks) | repeat: previous | repeat: next | tap: back | repeat: previous / next |
| **Photo viewer** | short: next palette · long: delete (asks) | repeat: previous photo | repeat: next photo | tap: back to the grid | repeat: previous / next |
| **Video player** (plays at the recorded rate on the thermal layer; time / duration bar; top pill while paused and 3 s after a key) | short: play / pause (at the end: from the start) · long: delete (asks) | repeat: −5 s | repeat: +5 s | tap: back to the grid | repeat: one frame back / forward (pauses) |
| **Confirmation** (delete one / all) | tap: yes | — | — | tap: cancel | — |
| **USB disk session** | — | — | — | tap: leave the session | — |
| **Diagnostics** | tap: debug dump of the frame (DBG_<NNNN>.BIN) | — | — | tap: back | — |
| **Button test** | (shown, no action) | (shown) | (shown) | tap: back (also shown) | (shown) |
| **Charge screen** (charger plugged into a switched-off camera: AT32 reason 0x0108 and no key at all; a Power press with a cable attached starts normally) | tap: screen on | tap: screen on | tap: screen on | tap: screen on | tap: screen on |

Power on every screen: short = screen off / on; held 2 s = switch off (orderly: settings saved first). On the charge screen
held 2 s = start the camera (the screen is lit fully for 5 s, then dimmed, dark after 60 s; any key lights it again). Power never auto-repeats and is not part of the soft keys.

Back in editors is **cancel** everywhere (like the palette sheet): the value the editor opened with is restored; MENU = done keeps
the value. Settings toggles (alarm, sound, USB disk) act at once on the list.

## Developer gesture

* Settings list, **SAVE held**: the diagnostics screen (also reachable as Settings → About → Diagnostics).

## Measuring the AT32 timing on the device

Settings → About → Button test lists the last key frames with runs of the same code collapsed (`hold x37/740ms` = 37 hold frames
over 740 ms) and the gap to the entry before (`+612 ms`). Holding a button shows when the AT32 sends its long frame (0x04) and how
often the hold frames (0x06) come; the policy above only assumes that hold frames keep coming while the button is down (gap < 350 ms)
and that the AT32 reports "short" (0x01) on the release of a short press - not at the moment of every press. If the button test
ever shows a `short` frame directly BEFORE the `long` / `hold` frames of one press, report it: the short action would then also
fire at the start of a long press, and the policy needs the deferred-short variant (act on the release frame instead).

## Tests

`tests/emu_keys.py`: walks every screen state above (20 states x 6 buttons), holds each button with two AT32 timing models (0x04 at
once + 0x06 every 40 ms; 0x06 from the press and 0x04 after 1 s, both with a trailing 0x01 on release) and asserts: never long +
repeat, nothing on release, long actions labelled; plus the distance / emissivity preset flow and Back = cancel.
