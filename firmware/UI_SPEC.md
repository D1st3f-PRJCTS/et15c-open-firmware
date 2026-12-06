# ET15C OS — UI spec (final; owner delegated design decisions to us, 2026-12-06)

Mockups: Traycer canvas `artifacts/et15c-ui` (boards: live, calibrating, saved, alarm, palette, settings, emissivity, gallery). Tokens: `artifacts/et15c-ui/assets/os.css` — use the same values in firmware.

Principles (from ref/apple-design-skill, adapted to a 320×480 button device):
- Content first: the thermal image is full width (DEFE layer 0, 320×427); everything else floats on the ARGB UI layer (DEBE layer 1) as translucent dark "glass" panels (rgba(14,16,20,0.64), 1 px hairline rgba(255,255,255,0.10), radius 14). No opaque bars over the image except the soft-key row.
- Soft keys: bottom 50 px row with 4 cells, one label above each physical front button (MENU, MARK/REMOVE, HOLD, SAVE — verify physical order and AT32 codes on the device). Label = short-press action; small second line = long-press action. Every screen defines its 4 labels, so buttons are always explained.
- Focus, not touch: lists show the focused row with an amber tint + 3 px left bar (#ffb224). Up/down move focus, OK/select enters.
- Typography: IBM Plex Sans (OFL, Cyrillic, tabular numerals). Pre-render anti-aliased A8 glyph atlases at build time (sizes 11, 12, 13, 14, 15, 22, 40/52 for big numbers), blend into the ARGB layer. Big centre temperature 40 px semibold; labels ≥ 11 px.
- Colour: hot #ff5a4a, cold #58c4ff, accent #ffb224, ok #3ddc84, text #f4f5f7 / 72 % / 52 % white. Never rely on colour alone: hot/cold also use ▲/▼.
- Live screen: top status pill (palette name, range, ε, battery %), centre crosshair, hot/cold markers with value chips (positions from frame header, clamped to the image), vertical colour scale on the right with max/min chips, bottom readout card (centre temp big, distance caption, max/min).
- States: Calibrating = blurred/dimmed last frame + centred plate with spinner and "Калібрування / Модуль вирівнює затвор, 1–3 с", readout at 55 % opacity labelled "ОСТАННЄ ЗНАЧЕННЯ"; Saved = toast plate 2 s; Alarm = red inner edge glow + red status pill, soft key "Тиша"; Frozen (HOLD) = "ПАУЗА" chip in status.
- Sheets: palette picker as a bottom sheet (5×3 swatch grid, focused swatch outlined, live preview behind).
- Settings: grouped inset lists (Вимірювання / Сигналізація / Пристрій), value on the right with ›, toggles for on/off. Value editors: big number, slider track, presets list (emissivity materials).
- Motion: only short fades (≤150 ms) and the spinner; respect "reduced motion" setting by disabling them.
- Language: Ukrainian first, English second; all strings from one table.
