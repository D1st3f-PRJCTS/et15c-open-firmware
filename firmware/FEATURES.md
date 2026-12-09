# ET15C OS — feature scope (agreed with the owner, 2026-12-06)

Boot: our OS boots from the microSD (SPL at byte 8192, app at LBA 64..2047); stock firmware in SPI flash is never touched. Card out → stock boots.

Hardware facts that shape the scope:
- No visible-light camera. "Fusion1/Fusion2" are just two module palettes.
- No multimeter (stock strings come from a shared firmware for a DMM variant).
- White LED next to the lens = weak torch, toggled by AT32 cmd 0x22 (0 / 100). Try intermediate values later (PWM?).

## From the official manual (manuals.plus/ae/1005008830757209, read 2026-12-06)
- Module: VOx 256×192, **25 Hz**, FOV 50.0°×37.2°, accuracy ±2 °C / ±2 %, resolution 0.1 °C, auto gain. Display image 427×320.
- "Mechanical calibration approximately every 10 s causes a brief 1–3 s display lag" (module shutter/NUC) → our UI must show a calm "Calibrating…" state instead of a frozen picture, also on the periodic shutter, not only on range switch.
- Buttons: Power hold 3 s = on/off. MENU short = "record screen, display centre temperature", long = "clear records". MARK/REMOVE short = screenshot+save, long = flashlight. HOLD/SAVE short = freeze display, long = next palette. (Plus up/down/OK navigation, AT32 key codes in sec_at32_gpio.md.)
- Palettes, in this order: White Heat, Black Heat, Fusion 1, Rainbow, Fusion 2, Iron Red 1, Iron Red 2, Dark Brown, Color 1, Color 2, Ice Fire, Rain, Green Heat, Red Heat, Deep Blue.
- Emissivity 0.10–0.99, default 0.95.
- Over-temperature alarm: threshold, sound + light (LED) alarm.
- Three-point measurement (centre, max, min) with automatic tracking.
- Languages: 11 in stock; we do EN + UA first.
- Battery: 18650, show level and charging.

## Thermal view (main screen)
- Live image, target the module's maximum frame rate.
- Centre spot temperature, hottest point and coldest point — each marked on the image with its temperature label (module gives min/max coordinates in the frame header, sec_sensor.md §1.8).
- Colour scale bar (palette gradient) with the current min/max temperatures at its ends.
- Palettes: all 15 module palettes (78/20), including Fusion1/2.
- Range: -20~150 °C, 100~550 °C, Auto (7D/05 = 4 / 2 / 3). When the module recalibrates (Auto switch, any frame stall) show a clear, good-looking "Calibrating…" overlay instead of a frozen picture.
- Emissivity (7D/08, %), default 0.95.
- Measuring distance (7D/09 W 02 hi lo): unit is CENTIMETRES, default 30 cm.
- Temperature compensation (s16, 0.1 °C, added on the SoC side to centre/min/max), default 0.
- Units °C / °F.
- Torch toggle (also hold DOWN on the live screen, as stock).
- Freeze / hold frame.

## Photos
- Save to the card (FAT partition), gallery to browse, delete one photo, "delete all photos" (files only — never reformat the card).
- File format = stock radiometric BMP, byte-compatible with the stock PC software (IR-DMM, which re-colours / re-analyses the shot): see analysis/hwspec/sec_lcd_sd_cfg_boot.md §5.2 — BMP 320×480 RGB565 BI_BITFIELDS bottom-up (screen as shown), then 60-byte metadata block ("FR03E", sizes, emissivity, min/max/centre, compensation, palette, date/time, checksum), then the raw 16-bit temperature plane 256×192 (1/64 K, zero at −50 °C).
- Fix stock bugs: never overwrite an existing file (find the next free number on the card, not a RAM counter); compute the metadata checksum correctly (stock's accumulator is not reset between shots) — keep the field layout identical.
- Gallery re-renders from the raw plane, so a saved shot can be viewed with another palette on the device too.

## Settings
- Backlight brightness, sleep: screen dims/turns off after a timeout (any key wakes it, the first key press only wakes, as stock), auto power-off after a longer timeout (send AT32 0x21(00) cleanly), sound on/off, over-temperature alarm (threshold, sound, LED), language (at least EN + UA), date/time, USB mode (later), about/version.
- Settings persist on the SD card (small file in the FAT partition or a reserved block before LBA 2048 — never in SPI flash).
- No "factory reset", no "format card".

## UI
- New design following /home/d1st3f/et15c/ref/apple-design-skill (SKILL.md + references/hig/*), adapted to a 320×480 portrait LCD with physical buttons (no touch).
- Must never block the video: commands to the module are queued and sent between frames.

## Performance / robustness
- CPU at 600 MHz exactly like the stock app (PLL_CPU 0x90001800, AHB 300 / APB 150 MHz).
- Every wait bounded; the device must never freeze.
