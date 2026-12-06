> [V] = verified in the disassembly, [G] = guess/inference.

## 1. Thermal sensor module (256×192)

### 1.1 Identification
* [V] The application contains no manufacturer/model string for the module. The only labels are pinyin tags in the init logs: `Ir Fa She Lu` (发射率, emissivity) @0x800DFCCC, `Ir Ma Liu Qie Huan` (码流切换, stream switch) @0x800DFFBC, `Ir Jing Xiang` (镜像, mirror) @0x800DFFD8, `Ir Xuan Zhuan` (旋转, rotate) @0x800DFFF0; `*****factory pattern*****` @0x80093F60.
* [V] Command frame: `F0 LEN 36 CLASS SUB RW DATA… CHK FF` (see 1.3). Command classes 0x70/0x74/0x78/0x7C/0x7D.
* [G] The frame format (0xF0, "device address" 0x36, class/subclass/RW, checksum, 0xFF) and classes 0x74/0x78/0x7C/0x7D match the serial protocol of **IRay/InfiRay Xcore** modules (LA/LT/Micro series). Here this protocol is **tunnelled over I²C** (byte-"registers" 0xAA/0xBB/0xCC). It is **not** InfiRay Tiny1-C/"VDCMD": there are no 0x1D00 registers and status is not polled by address. The module model cannot be determined statically. The replies to 74/20 and 74/03…74/06 (ID string of length 0x23 and versions) are printed to the UART log @0x800DF908…0x800DFA98, so a log from a real device (460800 baud) will name the module.

### 1.2 Buses, pins, clocks

| Item | Value | Where |
|---|---|---|
| Control | **TWI0** (0x01C27000), **PE11 = SCK, PE12 = SDA, function 3, pull-up** | 0x800867C0…0x800867E8 (`gpio_cfg(PE,11/12,3,1)`) |
| TWI0 clock | gate 0x01C20068 bit 16, reset 0x01C202D0 bit 16; target **400 kHz** (0x61A80 @0x80086E34); M/N search 0x80086864: largest f ≤ target, f = APB/(10·(N+1)·2^M); CCR = 0x01C27014 | 0x800867EC…0x8008683C, 0x80086928 |
| [G] actual SCL | APB = 150 MHz (the application sets CPU 600 MHz, §7) → M=2, N=9 → **375 kHz** (with APB 102 MHz it would be 392 kHz) | |
| I²C address | **7-bit 0x70** (0xE0 write / 0xE1 read on the bus; `lsl #1` @0x8009FCF4, `|1` @0x8009F964) | 0x800AD534 etc. |
| Video stream | **SPI1** (0x01C06000), **PE7 CS, PE8 MOSI, PE9 CLK, PE10 MISO, function 4**, drive strength 3 | 0x800DB84C…0x800DB878 |
| SPI1 clock | gate 0x01C20060 bit 21, reset 0x01C202C0 bit 21; target **60 MHz** (RW variable 0x80170DF8 = 0x03938700); CCR(+0x24) = `0x1000 \| n`, n is the first value in 2…9 for which AHB/(2(n+1)) ≤ 60 MHz | 0x800DB87C…0x800DB938 |
| [G] actual SCLK | AHB = 300 MHz → n=2 → **50 MHz** (with AHB 204 MHz it would be 34 MHz) | |
| SPI1 mode | GCR(+4) `\|= 0x80000083` (soft-reset, TP_EN, master, enable); TCR(+8) `\|= 0x2047` → **CPHA=1, CPOL=1 (mode 3)**, SPOL=1 (CS active low), SS_OWNER=1 (manual CS), bit 13; FCR(+0x18) `\|= 0x80008008`; +0x1C `\|= 0x80408040` | 0x800DB93C…0x800DB994 |
| Manual CS | CS low = TCR `&= ~0xB0` (0x800DF22C), CS high = TCR `\|= 0x80` (0x800DF110) | |
| DMA | **NDMA channel 1** (0x01C02100+0x20): src = 0x01C06300 (SPI1 RXD), src DRQ **5**, fixed address, 8 bit; dst DRQ **0x11 (SDRAM)**, linear, burst; length **0x31600** | 0x800ADBB0…0x800ADC10, driver 0x8008550C |
| Frame sync | **PE5, function 6 (PE_EINT5)**, no pull; PE EINT: mode 0 (**rising edge**), DEB 0x01C20A38 bit0=1 (24 MHz clock), IRQ **39** (PIOE) → ISR 0x8008717C | 0x80086E80…0x80086EC0 |
| Module power/reset | **not found in the application**: IR_CMD_Thread touches no GPIO before the first command. See §4 (PE4) | |

### 1.3 Command transport over I²C [V]

Send `sensor_cmd(class, sub, rw, data*, len)` = 0x800AD66C:
```
START E0 AA F0 (len+4) 36 class sub rw data[0..len-1] CHK FF STOP
CHK = (0x36 + class + sub + rw + Σdata) & 0xFF
```
* rw: **0 = write/set, 1 = read** (reads send 1 data byte 0x00).
* Before sending: TWI STAT (0x01C27010) must be 0xF8 (bus idle), otherwise −1 (0x800AD714).

Read the reply with `sensor_resp(out*)` = 0x800AD468:
1. `delay(20 ms)` (0x800AD4C8), check STAT==0xF8;
2. `START E0 BB STOP`, `START E1 rd[2] STOP` → `n = rd[0]<<8 | rd[1]` (length of the ready reply);
3. repeat 1–2 while `n < 4`, at most **75 times** (≈1.5 s), otherwise −1;
4. `START E0 CC STOP`, `START E1 rd[n] STOP`;
5. check: `rd[0]==0xF0`, `rd[1]+4 == n`, `rd[1] > 4`, `rd[2+L] == Σrd[2..1+L] & 0xFF` (L=rd[1]); copies L bytes from `rd+2` to `out`, returns L.
* Reply = `F0 L | 36 class sub rw data… | CHK | FF`; payload starts at `out[4]` (e.g. 0x800DF978).
* Repeated-start is not used (each phase is a separate transaction).

### 1.4 Power-up sequence (IR_CMD_Thread, entry 0x80086DF8) [V]

| # | Action | VA |
|---|---|---|
| 1 | semaphores `ir_cmd_save`, `ir_vs_int` | 0x80086E04…0x80086E74 |
| 2 | TWI0 init (PE11/12, gate/reset, 0x01C2700C \|= 0x40 BUS_EN, 0x01C27018 \|= 1 SRST), 400 kHz | 0x80086E2C, 0x80086E3C |
| 3 | SPI1 init (PE7–10, mode 3, target 60 MHz) | 0x80086E4C |
| 4 | DMA clock (`clk_en(6)` = 0x01C20060/0x01C202C0 bit 6, function 0x80087850) | 0x80086E50 |
| 5 | **delay 1000 ms** | 0x80086E54 |
| 6 | **module init** 0x800DF804 (1.5) | 0x80086E5C |
| 7 | apply settings 0x80086F80 (palette, range, distance; 50 ms delay between them) | 0x80086E60 |
| 8 | delay 500 ms | 0x80086E78 |
| 9 | PE5 → EINT, rising edge, IRQ 39 → 0x8008717C, enable | 0x80086E80…0x80086EC0 |
| 10 | TCON IRQ 29 → 0x800870DC; 0x01C0C004 \|= 0x80000000 (TCON0 VBlank IRQ) | 0x80086ED4…0x80086EEC |
| 11 | `0x800DB098(0,1,320,427)`; DEFE init 0x800858D0 | 0x80086F08, 0x80086F0C |
| 12 | **delay 2000 ms**, then an endless loop `sem_take(ir_vs_int)` → frame 0x800ADB6C | 0x80086F10…0x80086F44 |

### 1.5 Init commands (0x800DF804), in order [V]
`class/sub rw [data]`; after each one: `sensor_resp`, delay 5 ms.

| # | Command | Data | What the code does | Meaning |
|---|---|---|---|---|
| 1 | 74/20 R | 00 | 0x23 bytes → 0x801A2B65 (+print) | [G] module ID string/serial |
| 2 | 74/03 R | 00 | 3 bytes → 0x801A2B8D | [G] version |
| 3 | 74/04 R | 00 | print only | [G] info |
| 4 | 74/05 R | 00 | 3 bytes → 0x801A2B91 | [G] version |
| 5 | 74/06 R | 00 | print | [G] info |
| 6 | 78/1A W | 00 | | [G] image source/test pattern = 0; the factory menu has 1,2,3,0x0F,0x2F,0x3F,0x4F,0x5F,5,0x0D,0x0E (0x800934F4…) |
| 7 | 7D/03 W | 00 00 00 00 | | ? |
| 8 | 7D/01 R | 00 | if ≠1 → `7D/01 W [01]` | [G] enable radiometry |
| 9 | 7D/02 W | 01 | | ? |
| 10 | 7D/0C W | 01 | print | ? (factory menu: `7D/0C W [02]` @0x8009F510) |
| 11 | **7D/08 W** | ε | ε = settings+0x0C (if settings+8==0) else settings+0x0A; default 0x5F → **0.95**; label "Ir Fa She Lu" | **emissivity, %** |
| 12 | 78/10 W | 3C (60) | | [G] detail enhancement/DDE |
| 13 | 78/02 W | 28 (40) | | [G] brightness |
| 14 | 78/03 W | 41 (65) | | [G] contrast |
| 15 | 7D/0E W | 55 (85) | | ? |
| 16 | 7D/16 R | 00 | if ≠8 → `7D/16 W [08]`; "Ma Liu Qie Huan" | **output stream format = 8** [G: YUV422 + temperature plane] |
| 17 | 70/11 R | 00 | if ≠0 → `70/11 W [00]`; "Jing Xiang" | **mirror = 0** |
| 18 | 7D/18 R | 00 | if ≠1 → `7D/18 W [01]`; "Xuan Zhuan" | **rotation = 1** → output 192×256 (portrait) |
| 19 | delay 100 ms; if 16–18 changed anything — **74/10 W [00]**, delay 100 | | 0x800DFF8C | [G] save configuration in the module |

Returns an error bitmask (r4); errors are only logged.

### 1.6 Runtime commands [V]

| Command | Data | When / VA | Meaning |
|---|---|---|---|
| **78/20 W** | index 0…14 (settings+0x1C, default 9); the UI index = the module code directly | startup 0x80086FFC, menu 0x8009E8E4 | **palette** (the module colourises the image) |
| **7D/05 W** | settings+0x1D: 0→**4**, 1→**2**, 2→**3** | startup 0x80087070, menu 0x8009F0A0 | [G] range; UI labels "-20~150°C", "100~550°C", "Auto Switch" (0x800EBABC…), mapping to the indices not established |
| **7D/09 W** | `02, hi, lo` (u16 settings+0x1A, default 30) | startup 0x800870C0, menu 0x8009701C | [G] distance ("Measuring distance"), unit unknown |
| **7D/08 W** | ε % | menu 0x8009CC28 | ε |
| **74/0F W** | 00 | factory reset 0x8009DDF0, factory menu 0x8009F570 | [G] module reset; followed by 6×2 s and a reboot |
| 7C/03 W | 00 | factory menu 0x8009F5A4 | [G] shutter/NUC calibration |
| 7C/04, 7C/0C [02], 7C/04 [03], 7D/11 (13 B), 7D/12 [01] | | factory blackbody calibration 0x80092BB8 (points "35/60/150/290"; in 7D/11 the field is (T+100)·10: 0x0546/0x0640/0x09C4/0x0F3C) | not needed for normal operation |

* [V] The regular UI has **no** manual shutter/FFC: all class 0x7C calls come from factory modes. [G] The module does FFC/NUC by itself.
* [V] There are no periodic I²C commands in the run loop.

### 1.7 Frame transport [V] (0x800ADB6C, after `sem_take(ir_vs_int)`)
1. PE5 ISR 0x8008717C: reads/clears PE EINT_STA (0x01C20A34); if bit 5 is set — `rt_sem_release`.
2. SPI1 **CS low**; PIO write of **32 bytes `E1 00 … 00`** (RW data 0x801A0FCC, recovered with `rw_unpack.py`), the received data is discarded (0x800ADBAC).
3. MBC=0x31600, MTC=0, BCC=0 (0x800DF24C); FCR: RX-DMA=1, TX-DMA=0 (0x800DF134); NDMA ch1; XCH (TCR bit 31, 0x800DF27C).
4. DMA wait by polling with `rt_thread_delay(1)` (0x800ADC38…0x800ADD30); stop DMA, cache operation 0x800DEF6C(7), **CS high** (0x800ADC5C).
5. Double buffer 0x804E4BE0 / 0x80517820 (switch 0x801A0FBC+4).
* [G] 0x31600 B at 50 MHz ≈ 32 ms → ≤ 30 frames/s; the module's real frame rate cannot be determined statically.

### 1.8 Frame format 0x31600 B (= 395 rows × 512 B) [V by usage]

| Offset | Size | Content | Evidence |
|---|---|---|---|
| 0x0000 | 0x1600 | header/telemetry | only the fields below are used |
| 0x0470 | f32 | **T_A, °C** | 0x800AD824: `[hdr+0x90]·10 + comp` → 0x805F8464 |
| 0x0474 | f32 | **T_B, °C** | 0x800AD7C0 → 0x805F8470 |
| 0x047C / 0x0480 | i32 | x / y of point T_B | /3.125 and /2.34 → screen (0x805F8474/78) |
| 0x0484 / 0x0488 | i32 | x / y of point T_A | /3.125 and /2.34 → 0x805F8468/6C |
| 0x0400 | u32 | ? → 0x801A2B98 | 0x800AD878 |
| 0x1600 | 0x18000 | **temperature plane 192×256, u16 LE**, row 384 B | centre 0x800ADC84 |
| 0x19600 | 0x18000 | **YUV422 interleaved 192×256**, row 384 B, already colourised with the module palette | DEFE CH0 = buffer+0x19600, INSIZE 192×256, INPUT_FMT 0x112 (0x800ADF1C) |

* [G] T_A/T_B = frame min/max; which of them is max is not proven (by the field order in the snapshot structure 0x80086238 [+0x10, +4, +0=centre] T_B=max, T_A=min is most likely). The module coordinates appear to be normalised to 0…1000 (320·3.125 = 1000; 427·2.34 ≈ 1000); on screen they are clamped to 8…412 (0x800A8470).
* The header is parsed every 6th frame (counter 0x801A0FBD > 5, 0x800AD770) and wakes the UI via semaphore 0x80170194 (`ir_temp_updata_sem`).
* The remaining 0x1600 bytes of the header are unused; their content is unknown.

### 1.9 Temperature in °C [V]
* **The centre is computed by the F1C100s**: 4 plane pixels (rows 127/128, columns 96/97 — offsets 0xBF40, 0xBF42, 0xC0C0, 0xC0C2) → `raw = Σ4 >> 2`; on every 2nd frame `raw = (raw_prev + raw)/2`; **`T = (raw − 3200) / 64` °C** (`add 0xFFFFF380`, `ldexp(x,−6)` = 0x800E69AC) → `T10 = int(T·10 + comp)`, comp = s16 settings+0x20 (0.1 °C) → 0x805F8460 (0x800ADC60…0x800ADD90).
* Plane unit = 1/64 K, scale zero **−50 °C** (0…65535 → −50…+974 °C). [G] The formula holds for the whole plane (the code reads only the centre).
* **Max/min and their coordinates are computed by the module** (float in the header); the F1C multiplies by 10 and adds the same compensation (0x800AD7A4…0x800AD874).
* ε, distance and range are applied by the **module**; compensation by the **F1C**.
* The application **does not read** any temperature calibration tables from F1C flash (no SPI0 accesses in the frame path). Radiometry is entirely inside the module.

### 1.10 Who does what
| Module | F1C100s |
|---|---|
| NUC/FFC ([G] automatic), radiometry, ε, distance, range, palette → YUV422, rotation/mirror, min/max with coordinates | centre 2×2 and two-frame averaging, compensation, scaling 192×256→320×427 and YUV→RGB in hardware in **DEFE** (INPUT_FMT 0x112 = interleaved YUV422, ps=2; CSC 0x01E00070…0x9C = BT.601; scale 0x9999/0x997A; write-back straight into FB 0x803B8B80), LVGL overlays, BMP saving |

DEFE is programmed from the TCON VBlank ISR 0x800870DC → 0x800ADF1C(320, 427, src = buffer+0x19600, dst = FB). Full register log: `tools/stock-analysis/hwspec/emu_mmio.py 0x800adf1c 0x140 0x1ab 0x80530e20 0x803b8b80` (run against your stock flash dump).
