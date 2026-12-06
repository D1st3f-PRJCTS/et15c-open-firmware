# ET15C — RUNBOOK: running Stage A and Milestone 2 over FEL (RAM only)

All commands run **exclusively from SRAM and DRAM** via `sunxi-fel` (from PATH).
There are no `spiflash-write` commands and nothing is written to SPI flash. The stock firmware on the W25Q32 is untouched:
to return to stock, power the device off and remove the service microSD carrying `fel-sdboot.sunxi`.

## 0. Host preparation (before connecting the device)

```sh
cd firmware
./tests/run_tests.sh
```
Expected: `ALL M2 OFFLINE TESTS: PASS`, and these generated files:
- `out/dram_init.bin` (2304 B, runs in SRAM at `0x8800`, result at `0xA000`)
- `out/m2.bin` (~20.6 KB, linked for DRAM `0x80080000`)
- `out/m2_demo.png` (offline render of the 2-layer DEBE composition)

Session shorthand:
```sh
F=sunxi-fel
```

---

## Step 1. Check the FEL link

Insert the service microSD, power the device on with the Power button, wait ~1 s (until `fel-sdboot` enters FEL), and **after startup** connect USB-C with the plug in the working orientation (if the cable is plugged in before power-on, `sunxi-fel` sometimes gets `usb_bulk_send() ERROR -7`).
```sh
$F ver
```
**Expected:** `AWUSBFEX soc=00001663(F1C100s) ...`
**Otherwise:** check the cable/USB-C orientation, power, or the rule `/etc/udev/rules.d/50-allwinner-fel.rules`.

---

## Step 2. Stage A — DRAM and clock init (SRAM `0x8800`)

Stage A reproduces the exact sequence of the stock `boot0` (`0x1768` + `0x64c`):
156 MHz DDR1 (PLL_DDR 312 MHz), CPU 408 MHz, AHB 204 MHz, APB 102 MHz, PLL_PERIPH 600 MHz.

```sh
$F fill 0xA000 0x40 0xEE
$F write 0x8800 out/dram_init.bin
$F read 0x8800 $(stat -c%s out/dram_init.bin) /tmp/stage_a_rb.bin && cmp /tmp/stage_a_rb.bin out/dram_init.bin && echo STAGE_A_READBACK_OK
$F exe 0x8800
sleep 0.3
$F hexdump 0xA000 0x40
```

**Expected in `hexdump 0xA000 0x40` (16 little-endian 32-bit words):**
- `+0x00`: `44 52 41 4d` (`"DRAM"`)
- `+0x04`: `01 00 00 00` (`status = 1`, OK)
- `+0x08`: `20 00 00 00` (`size_mb = 32`)
- `+0x0C`: `01 00 00 00` (`sdr_ddr = 1`)
- `+0x10`: `09 00 00 00` (`col_width = 9`)
- `+0x14`: `0d 00 00 00` (`row_width = 13`)
- `+0x18`: `10 00 00 00` (`bwidth = 16`)
- `+0x1C`: `01 00 00 00` (`verify_ok = 1`)

**On failure (`status != 1` or USB timeout on `exe`):**
Do not proceed to step 3. Power-cycle to return to FEL and inspect the captured values at `0xA000..0xA03F`.

---

## Step 3. DRAM write/read test from the host (before running `m2`)

Verify that DRAM at `0x80080000` (code) and `0x80300000` (framebuffer) actually holds data and does not alias:

```sh
$F writel 0x80080000 0x11223344
$F writel 0x80080004 0x55667788
$F writel 0x80300000 0xAABBCCDD
$F readl 0x80080000
$F readl 0x80080004
$F readl 0x80300000
```
**Expected:** `0x11223344`, `0x55667788`, `0xAABBCCDD` respectively.
**If zeros, `0xffffffff`, or the same value at different addresses are returned:** stop; DRAM was not initialized correctly.

---

## Step 4. Load and run `m2` (DRAM `0x80080000`)

```sh
$F write 0x80080000 out/m2.bin
$F read 0x80080000 $(stat -c%s out/m2.bin) /tmp/m2_rb.bin && cmp /tmp/m2_rb.bin out/m2.bin && echo M2_READBACK_OK
$F exe 0x80080000
```

**Expected:**
1. `$F exe 0x80080000` **does not return to FEL**. This is normal: `m2` enters its main loop, installs vectors at `0x00000000`, and enables the MMU, display, TWI0/SPI1/DMA/DEFE and interrupts (including PE5 EINT IRQ 39).
2. After ~0.6–0.8 s the backlight turns on (`PA2=1`), the thermal sensor is initialized via `TWI0 0x70`, and a live thermal image appears on screen (`DEFE` scaling `192x256 -> 320x427`) under a second, transparent UI layer (`DEBE_MODE=0x303`):
   - top row: palette (`COLOR2` at start), range (`-20~150C`), emissivity (`E.95`), battery;
   - center: crosshair + center temperature (`xx.xC`), plus `MAX` (red) and `MIN` (teal) crosshairs;
   - bottom panel: `MAX`/`MIN`, `ET15C-M2 F:<frames> FPS:<fps> <ui_us>us`, `KEY:... LED:... ERR:...`.
3. Button controls in `m2`:
   - `RIGHT` (`0x20`) / `LEFT` (`0x10`) — switch thermal palette (15 palettes `0..14` via `TWI0 78/20`);
   - `UP` (`0x01`) — switch range (`-20~150C` / `100~550C` / `AUTO` via `TWI0 7D/05`);
   - hold `DOWN` (`0x02`) — flashlight on/off (`AT32 0x22`);
   - hold `POWER` (`0x40`) — turns off the backlight and sends `0x21(00)` to power the device off.
4. With a USB-UART adapter on `PA3` (`460800 8N1`), `[ET15C-M2] boot OK` appears.

**If the screen is black / hung:**
1. Check power and backlight (is the backlight active-low? See the risks below).
2. Power off with a long press of the power button (or by removing the battery / unplugging USB), then power on again: the device returns to FEL (with the card) or to stock (without it).

---

## Risk list (Stage 1)

1. **Screen and TCON0 timings:** wrong RGB timings or init sequence briefly give a black/white screen or a shifted image, but **do not damage the panel in hardware**; the panel supply is standard. The SPI commands (`0x80007964`) and TCON0 were compared byte-for-byte against stock.
2. **`PA2` backlight polarity:** per the stock code, `PA2=1` turns the backlight on (identically in the bootloader and in the application's PWM0 `0x01C21000`). If the backlight were inverted on this board revision, it would stay dark at `PA2=1` (no hardware risk).
3. **AT32 in the FEL state:** the stock bootloader sends `0x25(1)` and `0x21(1)` right after start, and `m1` does the same ~0.5 s after launch (after LCD init). If the AT32 has an internal timeout counted from power-on, a long pause between `Stage A` and `m1` may make it cut power. In that case run `Stage A` and `m1` as one chain without a pause, or check this first.
4. **`USB` switching after `exe 0x80080000`:** `m1` sets the ARM vectors at `0x00000000` (SRAM), which overwrites the BROM FEL vectors until the next power cycle. This is safe (BROM is in mask ROM; everything is restored after power-off/on).
5. **UART1 TX (`PA3`) and `PA2`:** in stock, the console setup also switched `PA2` to UART1-RX, breaking the backlight; `m1` configures **only `PA3`** (TX) and leaves `PA2` alone. If `ENABLE_UART1_CONSOLE` is not needed, remove it with a single flag in the `Makefile`.
6. **Watchdog:** `m1` disables the WDT at start (`WDT_MODE = 0`) to avoid sudden resets during testing. On power-off (`at32_power_off`) it is enabled as a fallback reboot mechanism in case the AT32 does not cut power.
7. **Not verified on real hardware:** all checks were done in Unicorn (`UC_CPU_ARM_926`) with a peripheral model. The first run on the board must be supervised.

---

## m3 — launch from USB (FEL) and the thermal module

`out/m3.bin` = m2 + the stock AT32 "handshake" (sequence and payloads from `dbg/dbg_at32.c`, verified on hardware) + module launch + I2C via **GPIO bit-bang** (port of the `dbg/dbg_i2c.c` engine: ≈50 kHz, tolerates SCL stretching up to 100 ms, honest NACKs, does not start on a busy bus; recovery is only 9 SCL clocks + STOP, no TWI0). Hardware TWI0 remains behind a flag: `make m3hw`.

Build/tests: `./tests/run_tests.sh` (also builds `out/m3.bin`).

FEL commands are the same as steps 1–3 for m2 (Stage A, DRAM check); step 4 uses a different file:
```sh
F=sunxi-fel
$F ver
$F fill 0xA000 0x40 0xEE
$F write 0x8800 out/dram_init.bin
$F exe 0x8800 ; sleep 0.3 ; $F hexdump 0xA000 0x40     # "DRAM", status 1, 32 MB
$F write 0x80080000 out/m3.bin
$F read 0x80080000 $(stat -c%s out/m3.bin) /tmp/m3_rb.bin && cmp /tmp/m3_rb.bin out/m3.bin && echo M3_READBACK_OK
$F exe 0x80080000
```
On-screen output (large text, refreshed ~5 times/s):
1. `HANDSHAKE` → `BOOT REASON` (up to 0.5 s) → `LAUNCHING` → `WAIT PE5` (edges must appear on PE5) → `SETTLING` (1 s) → `I2C INIT` (step `n/19`) → `WAIT FRAME` and the live image. **Holding Power is not needed** (the stock handshake powers the module itself).
2. **Fallback mode:** if PE5 stays silent 3 s after launch, a yellow `HOLD POWER` bar ("PRESS+HOLD POWER") appears. Hold Power for ≥ 0.3 s and the launch is retried. This hold does not count as a power-off gesture (the gesture works only after release + 1.5 s).
3. Status lines: `AT32 S=xx USB|BAT`, `BR=<0x23|NONE> HS=ssss` (replies 0x16/0x12/0x14/0x26), `LAUNCH DONE`, `PE5 <edges/s> N=<total>`, `I2C STEP n/19 An`, `STAT=<code bb: 0 ok,1 bus busy,2 SCL stuck,3 address NACK,4 data NACK,5 SDA> F=<phase: 1 start,2 address,3 write,4 read> TMO`, `ERR= REC= L=` (L = SCL levels <<1|SDA), `ID:` (module string, on two lines), `E5= FR= D=`.
   If the module does not answer on I2C, a red `NO I2C ANSWER` bar appears; the **OK** button repeats the init.
4. Controls after the first frame appears are the same as in m2.

Verified offline only (Unicorn, `tests/emu_m3.py`, including a bit-level I2C slave model with 22 ms SCL stretching on a 44-byte read).

## m3 as an OS (engine + services) — installing from SD

Build: `make spl app` → `out/spl.sunxi`, `out/m3.app` (≈62 KB, LBA 65.., host-tool limit 1975 blocks, LBA 2040..2047 reserved for settings). Write to the card as before (`sdw/sdw.py`, OK+Power → FEL). Card layout: FAT32 partition from LBA 2048; photos in `PicS61234/ir<N>.bmp` (same format as stock, number = highest + 1, never overwritten); settings in two blocks, LBA 2044/2046 (CRC, the older copy is overwritten).

Buttons (confirmed by the owner, left to right): MENU = OK (0x04), MARK/REMOVE = UP (0x01), HOLD (flashlight icon) = DOWN (0x02), SAVE = BACK (0x08); 0x10/0x20 are the side buttons (palette −/+ on live, −/+ in editors, ◀/▶ in the gallery). The cell → code mapping is **a single `ui_keymap` table in `src/ui_scr.c`**. The labels on each screen describe the button below them.
Live: [Menu | hold: points] [Snapshot | hold: erase] [Pause | hold: flashlight] [Palette | hold: range]; for 2 s after a capture the "Snapshot" cell = "Gallery"; during an alarm "Pause" = "Silence"; with a PC connected for 5 s "Pause" = "USB drive". Lists/menus: MENU "Select", MARK ▲, HOLD ▼, SAVE "Back" (long SAVE in Settings — diagnostics; button test — Settings → About device). Editors: MENU "Done", MARK −, HOLD +, SAVE "Back" (long −/+ = previous/next preset). Palette: MENU "Done", MARK ◀, HOLD ▶, SAVE "Back". Gallery: MENU "Open" (long: delete), MARK ◀, HOLD ▶, SAVE "Back". "Delete all snapshots" erases only ir*.bmp files.
The IBM Plex Sans font (OFL, `assets/fonts`) → `src/font_data.c` is generated by `tools/mkfont.py` (needs Pillow; the generated file is in git). All strings (UA + EN) are in `src/strings.def`; default language is UA. Rendering: `src/gfx.c` (AA rectangles, A4 glyphs, redraw of changed regions only), screens: `src/ui_scr.c`. Preview without hardware: `tests/emu_ui.py` → `out/ui_*.png`.
Known deviations from the design board: palette colors are approximated (not captured from the module), "Calibration" is a dim without blur, battery % = level·20, only Regular/SemiBold font weights, small 11 px labels instead of 10.
Sleep: the backlight turns off after the set time (the first key press only wakes it), auto power-off is a clean `0x21(00)`. Temperature alarm: the AT32 LED blinks (0x22). Sound is not implemented (see sec_lcd_sd_cfg_boot.md §5.3). The CPU stays at 408 MHz.
Tests: `./tests/run_tests.sh` (emu_m3: engine, emu_store: SD/FAT/settings/photos/gallery/sleep on a card model + FAT32 image).

## Sound, USB drive, palettes, clock (verified offline only)

**Sound** (`src/snd.c`): synthesized, 16 kHz/16-bit/mono, NDMA ch0 → codec DAC FIFO (ch1 is the camera; ch0 config = `0x12C0111`, as in stock), PD0 = amplifier. Sounds: key click (20 ms), "shutter" on capture, greeting at startup (≈1.2 s after boot), power-off, alarm (2 kHz, 2 beeps / 0.5 s, repeats while the alarm is active; "Silence" mutes it). Settings: "Sound" (on/off) and "Volume" (10–100 %, stock formula 0.42·v+21 in DAC_ACTL[5:0]). PD0 polarity and the full stock gain chain are [G], not verified on hardware.

**USB drive** (`src/msc.c` — BOT/SCSI, `src/musb.c` — MUSB controller in device mode, polled; registers per u-boot `musb-new/sunxi.c`/`musb_regs.h`, PHY per `phy-sun4i-usb.c`). Condition: the AT32 reports a connected cable (status bit 5), the "USB drive" setting is on, and a card is present. The device enables MUSB for ≈2.5 s; if the host resets the bus, the camera is paused, the "USB drive" screen is shown, and the card belongs to the computer (FAT partition only: first MBR entry, never LBA 0..2047, so SPL/app/settings are inaccessible). Exit: cable removed (2 s), "Exit", or eject from the computer; FatFs is remounted. Capture is blocked in this mode. Tests: `tests/msc_host_test.c` (BOT/SCSI with a fake transport), `tests/emu_usb.py` (firmware + MUSB register model + scripted host). **Not verified**: behavior of the real controller/PHY, cable detection (AT32 flag instead of VBUS), compatibility with Linux/Windows hosts.

**Palettes**: `dbg/dbg.py sensorinit` → `dbg/dbg.py palcap` (for each index 78/20 + a frame in `frame_palNN.bin`, scene with a wide temperature spread) → `python3 tools/palextract.py <session directory>` writes `src/palette_lut.c` (64 colors/palette; blurry frames are rejected) → rebuild; without the LUT, approximations are used.

**Clock**: the RTC lives in the AT32 (0x13 → reply 0x03, write 0x24). The firmware reads it at startup and the clock then runs from uptime; the "Date and time" editor writes 0x24. If the reply is implausible, snapshots are stamped with a counter (no date is invented).
