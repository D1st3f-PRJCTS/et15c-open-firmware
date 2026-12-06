# ET15C — LCD, SD / snapshots / audio / USB, settings, boot contract

Stock firmware SVer119. Markers: **[V]** verified in the disassembly or by emulating stock code in Unicorn (address given); **[G]** guess/inference.
Bootloader VA = 0x80000000 + offset in the decoded bootloader (flash = offset + 0x6020). App VA = 0x80080000 + offset in the decoded app (flash = 0x80000 + offset). Both come from your own flash dump via `tools/stock-analysis`.

---

## 3. LCD

### 3.1 Panel and its init interface
* **[V] Init is a software 3-wire SPI, 9 bits** (first bit D/C: 0 = command, 1 = data; then 8 bits MSB-first), bootloader only.
  Command 0x8000706C, data 0x80007170, sequence 0x80007964, called from main @0x80000CDC.
  * CS = **PD12**, SCL = **PD9**, SDA = **PD1** (port D: CFG 0x01C2086C, DAT 0x01C2087C). Output setup: 0x800078D4.
  * Data set while SCL=0, latched on SCL↑; CS↓ per 9-bit word; half period `delay_us(10)` (0x8000447C) → ≈50 kHz.
  * PD1 and PD9 then switch to the LCD function (3.3); PD12 stays a GPIO output = 1.
* **[V] RESET = PA1**, **backlight in the bootloader = PA2 as GPIO** (0x80007948: PA_DAT bit 2).
* **[V] Full sequence** (decoded by emulating 0x80007964, `lcd_emu.py` + `lcd_spi_decode.py`):

| # | Action / command | Parameters |
|---|---|---|
| 1 | PD12(CS)=1, PA1=1, `delay_ms(50)`, PA1=0, `delay_ms(100)`, PA1=1, `delay_ms(100)` | — |
| 2 | F7 (Adjust Control 3) | A9 51 2C 82 |
| 3 | EC | 00 02 03 7A |
| 4 | C0 (Power Control 1) | 13 13 |
| 5 | C1 (Power Control 2) | 41 |
| 6 | C5 (VCOM) | 00 28 80 |
| 7 | B1 (Frame rate) | B0 11 |
| 8 | B4 (Inversion ctl) | 02 |
| 9 | B6 (Display Function Ctl) | B0 42 |
| 10 | B7 (Entry mode) | C6 |
| 11 | BE (HS lanes) | 00 04 |
| 12 | E9 (Set image function) | 00 |
| 13 | F4 | 00 00 0F |
| 14 | E0 (PGAMCTRL) | 00 04 0E 08 17 0A 40 79 4D 07 0E 0A 1A 1D 0F |
| 15 | E1 (NGAMCTRL) | 00 1B 1F 02 10 05 32 34 43 02 0A 09 33 37 0F |
| 16 | F4 | 00 00 0F |
| 17 | 36 (MADCTL) | C8 (MY, MX, BGR) |
| 18 | 3A (COLMOD) | 55 (16 bpp) |
| 19 | 21 (Inversion ON) | — |
| 20 | 11 (Sleep Out) → `delay_ms(120)` | — |
| 21 | 29 (Display ON) → `delay_ms(50)` | — |
| 22 | PA2 = 1 (backlight) | — |

* **[G] Controller: ILI9488 or a clone** (F7h A9 51 2C 82, BEh, E9h, 15-byte gammas, B6h B0 → RGB bypass). B0h is not sent; EC/F4 are vendor-specific.
* [V] Dead code in the bootloader for other panels: ID read (FBh + D3h, 0x800077E0) and an 8080-style bus (PD1–PD8 data, PD18–PD20 strobes; 0x80007788/0x8000788C) — never called.
* [V] The app does **not** re-initialise the panel.

### 3.2 TCON/DEBE and clocks
Parameter struct in .data: bootloader 0x800149D0, app 0x80170CDC (same format):
`{if=1, W=320, HFP=170, HBP=40, HSPW=60, H=480, VFP=2, VBP, VSPW=10, pol[5]={1,0,1,0,1}, PLL_N=0x41, PLL_M=4, DCLK_div=20}`; only VBP differs: **1 in the bootloader, 50 in the app** [V].

| Register | bootloader | app | Meaning |
|---|---|---|---|
| CCU PLL_VIDEO 0x01C20010 | 0x83004003 | 0x83004003 | 24·65/4 = **390 MHz** (boot0 set 0x81004107 before) |
| CCU TCON_CLK 0x01C20118 | 0x80000000 | 0x80000000 | gate, source PLL_VIDEO(1X) |
| CCU BUS_GATE1 0x01C20064 / BUS_RST1 0x01C202C4 | bits 4 (LCD), 12 (DEBE) | + bit 14 (DEFE) in 0x800858D0 | |
| CCU DEBE_CLK 0x104, DEFE_CLK 0x10C | not written | not written | reset value [G] |
| CCU DRAM_GATE 0x01C20100 | — | — | boot0 sets \|= 0x05000000 (FE/BE DRAM) @0x75C |
| TCON_CTRL 0x01C0C000 | 0x80000000 | 0x80000000 | module on, TCON0 |
| TCON0_CTRL 0x40 | 0x800000D0 | 0x800001E0 | enable, start delay 13 / 30, HV (RGB) |
| TCON0_DCLK 0x44 | 0xF0000014 | 0xF0000014 | ÷20 → **DCLK 19.5 MHz** |
| TCON0_BASIC0 0x48 | 0x013F01DF | 0x013F01DF | 320×480 |
| BASIC1 0x4C | 0x024D0063 | 0x024D0063 | HT=590, HBP(+HSPW)=100 |
| BASIC2 0x50 | 0x03DA000A | 0x043C003B | VT=493 / **542**, VBP(+VSPW)=11 / 60 |
| BASIC3 0x54 | 0x003B0009 | 0x003B0009 | HSPW=60, VSPW=10 |
| HV_IF 0x58, CPU_IF 0x60 | 0 | 0 | parallel RGB, 1 clock/pixel |
| IO_POL 0x88 | 0x15000000 | 0x15000000 | bits 24/26/28 [G per Linux sun4i] |
| IO_TRI 0x8C / 0xF4 | 0 / 0xFFFFFFFF | same | TCON0 outputs enabled |
| Frame rate | **67.0 Hz** | **61.0 Hz** | 19.5 MHz / (590·VT) |

DEBE (0x01E60000; 0x800–0xFFF zeroed first):

| | bootloader (logo) | app |
|---|---|---|
| MODE 0x800 | 0x103 (EN, layer 0, start) | **0x303** (layers 0 and 1) |
| DISP_SIZE 0x808 | 0x01DF013F | 0x01DF013F |
| Layer 0 | 320×480 @(0,0), **RGB565**, FB **0x81340000** | FB **0x803B8B80**, **ARGB8888**, window set by the sensor thread to **320×427 @ (0,1)** |
| Layer 1 | — | FB **0x8044EB80**, ARGB8888 320×480, ATTCTL0 0x894=0x8400 (priority 1, pipe 1 → alpha blend over layer 0) |

* [V] Layer 1 = LVGL UI (`flush_cb` 0x80096A68). Layer 0 = thermal image (0x85700 B = 320×427×4).
* [V] Sensor thread 0x80086EE0: enables the TCON0 vertical-blank IRQ (TCON_INT0 0x01C0C004 bit 31), sets layer 0 window POS 0x820=0x00010000, SIZE 0x810=0x01AA013F, enables DEFE (0x800858D0).
* [V] VBlank IRQ 0x800870DC: clears bit 15 in 0x01C0C004 and, if a new frame is ready, updates layer 0 — no tearing.

### 3.3 RGB pins
* [V] **PD1–PD11 and PD13–PD21 → function 2 (LCD)**, no pull; PD0 and PD12 not muxed → 16-bit RGB565 (B=PD1–5, G=PD6–11, R=PD13–17, CLK PD18, DE PD19, HSYNC PD20, VSYNC PD21). Matches COLMOD 0x55.

### 3.4 Backlight
* Bootloader: **PA2 GPIO = 1** (full brightness) [V].
* App: **PA2 → function 3 = PWM0** (0x800878AC). 50 % example: `PWM_CTRL 0x01C21000 = 0x7F`, `PWM_CH0_PERIOD 0x01C21004 = 0x031F018F` → **30 kHz** (800 ticks), active = duty·8.
* [V] Brightness = settings byte +0x22 (%); duty 0 before power-off.

---

## 5. SD, snapshots, audio, USB

### 5.1 SD controller
* **[V] SDC0 (0x01C0F000)**, **PF0–PF5 function 2, pull-up**. Gate 0x01C20060 bit 8, reset 0x01C202C0 bit 8.
* **[V] 4-bit bus** (CMD55 + ACMD6 arg 2).
* **[V] Clock** (SDMMC0_CLK 0x01C20088): init **400 kHz** = 0x8002000E; SDSC **12 MHz** = 0x80500001; SDHC after CMD6 high-speed **50 MHz** = 0x8140030B.
* **[V] Card detect: PA0** (input).
* FatFs. Format (menu) = `f_mkfs` FAT32, label «FR-SD», creates `0:/PicS61234` and a marker file `0:/PicS61234/2018.txt`, resets snapshot counters, warm restart.

### 5.2 Snapshot format `0:/ir%d.bmp`
Save: UI thread 0x80086104 → 0x800861A8…0x80086344; writer 0x80092300(path, src, 320, 480, mode=1, meta[0x3C], raw) [V].
* Number = settings u16 **+0x2C**, incremented **in RAM only** before each shot; written to flash with the next settings save → after a power loss numbers repeat and `f_open` mode 3 (no truncate) **overwrites** old files [V/G].
* Open: `FA_READ|FA_WRITE`; on FR_NO_FILE `FA_CREATE_ALWAYS|FA_WRITE`; 5 tries × 5 ms.

| Offset | Size | Contents |
|---|---|---|
| 0x00 | 14 | BITMAPFILEHEADER: «BM», bfSize = **pixel bytes + 0x42** (tail not counted), bfOffBits = 0x42 |
| 0x0E | 40 | BITMAPINFOHEADER: 320×480 (positive height → **bottom-up**), planes 1, **16 bpp, BI_BITFIELDS (3)** |
| 0x36 | 12 | masks R=0xF800, G=0x07E0, B=0x001F (**RGB565**) |
| 0x42 | 307 200 | pixels: UI layer (ARGB) **alpha-blended** over the thermal image → RGB565; rows padded to 4 B; written 128 rows at a time |
| 0x4B042 | 60 | **metadata** (below) |
| 0x4B07E | 98 304 | **raw 16-bit sensor plane 256×192** (T = raw/64 − 50 °C) |

Metadata (60 B) [V]:

| Off. | Type | Value |
|---|---|---|
| 0x00 | char[14] | «FR03E» + NULs |
| 0x10 | u16 | 200 |
| 0x12 | u16 | 60 |
| 0x14/0x16 | u16 | 320 / 480 (BMP size) |
| 0x18/0x1A | u16 | 0 / 0 |
| 0x1C/0x1E | u16 | **192 / 256** (raw height / width) |
| 0x20 | u8 | settings +0x1D |
| 0x21 | u8 | settings +0x1E ([G] temperature unit) |
| 0x22 | u16 | emissivity × 100 |
| 0x24/0x28/0x2C | u32 | sensor-stream values [G: max / min / centre, float] |
| 0x30 | u32 | settings s16 +0x20 × 10 (compensation) |
| 0x34 | u8 | settings +0x1C (palette [G]) |
| 0x35…0x3A | u8×6 | date/time: year(−2000?), month, day, h, m, s |
| 0x3B | u8 | checksum Σ bytes [0..0x3B] mod 256 (stock accumulator is not reset between shots — likely bug) [V/G] |

### 5.3 Audio
* [V] Audio thread 0x80083554: **PD0 output = 1 (amplifier enable, [G] polarity)**, codec gate 0x01C20068 bit 0, reset 0x01C202D0 bit 0, **PLL_AUDIO 0x01C20008 = 0x80005514** (≈24.576 MHz), CODEC_CLK 0x01C20140 \|= 1<<31; codec 0x01C23C00: DAC_FIFOC(+0x04) \|= 0x600001, &~(1<<28), \|= 0x10; +0x10 \|= 1; DAC_DPC(+0x00) \|= 1<<31; +0x20 \|= bits 8,9,15,16,17,21–23,26,27,30,31 and volume [5:0]; delays 100 + 200 ms. PE3 → input ([G] detect).
* [V] Volume = settings +0x23 (%) → `0.42·v + 21` (0…63).
* [V] Playback: DMA into DAC_TXDATA 0x01C23C0C, PCM 16-bit mono **16 kHz**. Sounds: key click (0.12 s), start (1.81 s), power-off (1.45 s), generated 2 kHz tone (alarm), temperature alarm (0.65 s).

### 5.4 USB
* [V] Descriptors for HID, UVC and MSC exist; the only init call found is **mass storage** while a cable is connected. HID/UVC unreachable in this version [G].
* The bootloader has its own USB stack for "cable plugged while off" mode.

---

## 6. Settings in SPI flash

### 6.1 Block 0x44000
* [V] Read `0x80094C28`: 4 B @0x44000; if **u32 == 0x0000015A** → read 0x34 B, check **CRC-16/CCITT-FALSE** (poly 0x1021, init 0xFFFF) over 0x34 B with field +0x30 zeroed; on failure or brightness (+0x22) = 0 → defaults and rewrite.
* [V] Write `0x80094F14`: erases the whole 4 KiB sector 0x44000–0x44FFF and rewrites it.
* [V] Written on every menu change, before power-off, after SD format. The app reads/writes **no other flash area**; no calibration tables in SPI NOR.

| Off. | Type | Default | Meaning |
|---|---|---|---|
| 0x00 | u32 | 0x15A | magic |
| 0x04 | u32 | 0 | 0 → first run (language screen) |
| 0x08 | u8 | 0 | emissivity source: ≠0 → +0x0A, =0 → +0x0C |
| 0x09 | u8 | 4 | material preset index [G] |
| 0x0A | u16 | 1 | emissivity × 100 (variant 1) |
| 0x0C | u16 | 95 | emissivity × 100 (variant 2) → 0.95 |
| 0x10 | u8 | 0x1F | marker flags |
| 0x12, 0x13 | u8 | 0, 0 | [G] alarm thresholds / mode |
| 0x14, 0x16 | s16 | 1000, 1000 | ÷10 [G alarm thresholds] |
| 0x18, 0x19 | u8 | 0, 0 | alarm enables |
| 0x1A | u16 | 30 | **measuring distance, cm** (sent as 7D/09) |
| 0x1C | u8 | 9 | palette (sent as 78/20) |
| 0x1D | u8 | 0 | menu item |
| 0x1E | u8 | 0 | temperature unit [G °C/°F/K] |
| 0x1F | u8 | 0 | cleared after >5 writes per session |
| 0x20 | s16 | 0 | temperature compensation × 10 |
| 0x22 | u8 | 50 | **backlight %** |
| 0x23 | u8 | 100 | **volume %** |
| 0x24…0x28 | u8 | 4,0,2,0,0 | menu option indices; +0x27 probably language [G] |
| 0x29…0x2B | u8 | 1,1,1 | HUD element visibility |
| 0x2C | u16 | 1 | **next snapshot number** |
| 0x2E | u16 | 0 | second counter |
| 0x30 | u16 | CRC | CRC-16/CCITT-FALSE |

---

## 7. Boot contract

### 7.1 boot0 → stage 2 (flash 0x6000)
* [V] 0x20-byte header @0x6000: `+0 u32 total size = 0x14E00`, `+4 u32 CRC length = 0x14C04`, `+8 u16 CRC(decoded)`, `+0xA u16 CRC(raw body)`, `+0xC u16 CRC(header[0:12])`. Body from 0x6020, **XOR 0x53**, loaded to **0x80000000**. CRC-16/MODBUS.
* State after boot0 [V]: CPU 408 MHz, AHB 204, APB 102, PLL_PERIPH 600, DRAM 32 MiB @0x80000000, SPI0 51 MHz; MMU/caches off.

### 7.2 What the stock bootloader leaves before jumping to the app
| Subsystem | State |
|---|---|
| Clocks | as after boot0; PLL_VIDEO 390 MHz |
| MMU/cache | **on**: TTB 0x80018000, DRAM write-through, I+D on |
| IRQ | CPSR.I = 1 |
| Watchdog | **on**, ~5 s, system reset |
| UART0 | PE0/PE1 function 5, 115200 8N1 |
| LCD | panel initialised, TCON 67 Hz, logo on DEBE layer 0 |
| Backlight | PA2 GPIO = 1 |
| AT32 | `0x25(01)`, then PE4 1 → 30 ms → `0x21(01)` → PE4 0 for 5 ms → 1 |

* [V] The stock app re-does everything itself: disables MMU, sets **CPU 600 MHz** (PLL_CPU 0x90001800, AHB 300 MHz), builds its own MMU table, re-inits TCON/DEBE, UART 460800, WDT.

### 7.3 Bootloader decisions
1. UUID / version / battery from the AT32.
2. A RAM flag at 0x81F80000 triggers a firmware update from RAM (written by the app's update menu).
3. A RAM flag at 0x81F80004 = warm restart straight into the app.
4. AT32 boot reason (frame 0x23): **0x1998** → boot the app; **0x0108** → USB/charging mode; **0** → power off.

---

## Unknown
* Exact panel controller (ILI9488 by command set), meaning of EC/F4.
* Most settings bytes +0x09…+0x28; the «USB MOD» field.
* Base year of the snapshot date.
* PD0 polarity for the amplifier, purpose of PE3.
* Real WDT interval [G].

## Scripts (`tools/stock-analysis/hwspec/`)
* `lcd_emu.py` — Unicorn wrapper: run any bootloader/app function with an MMIO log.
* `lcd_spi_decode.py` — decode the panel's bit-banged SPI from that log.
* `sd_strref.py` — string reference finder; `sd_wavs.py` — embedded WAVs.
* `cfg_dump.py`, `cfg_defaults.py`, `cfg_fields.py` — settings block dump, defaults, field accesses.
