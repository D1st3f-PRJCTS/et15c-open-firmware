# Pre-I2C audit: stock chain (boot0 → bootloader → app → first sensor I2C) vs our firmware

Static analysis only. Nothing was run on the device, no USB, nothing under `fw/` was edited.

Tags: **[V]** verified from disassembly (VA given); **[I]** inferred from verified facts; **[U]** could not be verified.
VA prefixes: `bl:` = bootloader (`analysis/perf/bl.asm`, base 0x80000000); `b0:` = boot0 (`analysis/perf/s1a.asm`, SRAM 0x0); no prefix = app (`analysis/hwspec/app.asm`, base 0x80080000).

Method notes (worth knowing before trusting older write-ups):
* `hwspec/app.asm` is an ARM-only disassembly of the fully AES-decrypted image `dev/out/app_decrypted_0x80080000.bin`. The 0x100-byte AES zones at each 4 KiB boundary contain real **Thumb** code that this listing shows as garbage. So I did not rely on the listing alone. I scanned the raw image for (a) every literal-pool word in the PIO/CCU/TWI ranges and every ARM-mode and Thumb-mode `ldr rX,[pc,#n]` that loads them (`litusers.py`), and (b) every ARM `bl` and Thumb `bl/blx` pair to the GPIO/TWI/UART helpers (`callers.py`).
* Result: the call-site lists below are exhaustive for the app. No Thumb caller of any GPIO/TWI helper exists. PIO base addresses (PA 0x01C20800, PC …848, PD …86C, PE …890, PF …8B4) are loaded only by the functions listed here.
* The RW data (`app_ram.bin`) was used to read run-time values (for example the LCD panel type at 0x80170CDC = 1).

---------------------------------------------------------------------------------------------------

## 0. Headline findings

1. **The stock app never drives any pin that could be a sensor power-enable or reset before the first I2C command.** The complete list of output pins in the whole chain (boot0 + bootloader + app) is in §1.4. The only outputs not explained by LCD, backlight, audio or SD are **PE4**, **PD0** and **PE5**. The AT32 is the only other possible gate.
2. **The TWI0 register sequence and the low-level START/STOP/byte routines in stock are functionally identical to `fw/src/twi.c`** (§3). The differences are an extra reset pulse, a different soft-reset ordering and an extra `EFR=0` write in ours, and none of them can hold SCL/SDA low. I found no software difference in the I2C path that explains "START never completes".
3. **The previous claim "stock holds PE5 low as an output" is only half verified.** Stock does configure PE5 as an output (no pull) at 0x800859C4, about 1 to 1.5 s before the first I2C command. It **never writes the PE5 data bit**. The latch level is whatever the PE data register read as when the bootloader last did a read-modify-write of it (the last `pio_set(PE4)` at bl:0x80000A60). That value is indeterminate. Our firmware explicitly forces 0.
4. **Real, verified differences are all on the AT32/PE4 handshake side** (§2): the 0x26 challenge payload (we send 16×0x00, stock sends `01 02 … 0F 00`), no reply checking or retries, no wait for the 0x23 boot-reason frame, a spurious second `0x21(01)`, and an earlier first sensor access. Also not replicated: PD0=1 and PE3 as input.
5. **Our own bugs that hide the problem:** `main.c: handle_keys()` has an unreachable "OK = retry sensor init" branch (`else if (ev==0x01 && btn==0x04)` follows `if (ev==0x01)`). `sensor_init()` runs once; after the bit-bang fallback `use_bitbang` stays 1 forever, so the hardware TWI is never retried.

---------------------------------------------------------------------------------------------------

## 1. Timeline: reset → first sensor I2C command (74/20 read, call at 0x800DF8A4)

Relative times are estimates and only for ordering. The bootloader `delay_ms` calibration is uncertain, see §1.5.

### 1.1 Phase 0: boot0 (SRAM, stock only; our chain uses BROM FEL + Stage A instead)

| # | VA | Hardware-visible action | Tag |
|---|----|--------------------------|-----|
| 0.1 | b0:0x64C | `clock_init(408 MHz)`: PLL_PERIPH(0x28)=0x80041800, AHB/APB(0x54)=0x00012110, PLL_CPU(0x00)=0x80001000, CPU_CFG(0x50) src=PLL_CPU, PLL_VIDEO=0x81004107, PLL_DDR |= EN\|UPDATE (values from perf/NOTES §2, re-checked against `fw/src/clk.c` which matches). | V (NOTES) |
| 0.2 | b0:0x1768 | DRAM init (no GPIO). | V |
| 0.3 | b0:0x27C → 0x1FB8(1) | UART1 console: **PA2 func5 (b0:0x2058/0x205C), PA3 func5 (b0:0x206C)**, pull 0. CCU 0x01C20068 \|= 1<<21, 0x01C202D0 bit21 reset-release. 115200. | V |
| 0.4 | b0:0x28C → 0x3674(0) | SPI0 pins **PC0-PC3 func2, pull 0, drive 3** (b0:0x3584/0x3594); SPI0 gate/reset bit 20 (0x01C20060/0x01C202C0). | V |
| 0.5 | b0:0x2A0…0x378 | Read bootloader from SPI flash, 3×CRC16, XOR 0x53, `blx 0x80000000` with no meaningful arguments (b0:0x378). | V |
| — | — | **boot0 never touches PE (any pin), PD, PA0, PA1.** PE CFG regs stay at BROM/reset default (func 7 "disabled"). On our FEL path `dev/session/regs_before.txt` shows PE_CFG0 = 0x77777777, CCU gate 0x68 = 0, reset 0x2D0 = 0. | V |

### 1.2 Phase 1: bootloader (0x80000000, MMU+caches on; PE4 and AT32 handshake live here)

All GPIO helpers in the bootloader: `0x80005964 = pio_cfg(base,pin,func,pull)`, `0x800059E8 = set`, `0x800059FC = clear`, `0x80005A10 = get`, `0x80005A24 = pio_drv`. Set/clear are read-modify-write of the whole DATA register [V]. I enumerated all call sites with `gpio_callargs.py` and checked each by hand.

| # | VA | Action (register-level) | Tag |
|---|----|--------------------------|-----|
| 1.1 | bl:0x80000000-0x80000084 | Mode stacks, vectors, scatter-load (Thumb). No hardware. | V |
| 1.2 | bl:0x80000C50 → 0x80005538 | MMU+I/D cache on (TTB 0x80018000). No GPIO. | V |
| 1.3 | bl:0x80000C70 → 0x80003EF8(0, clk, 115200, 1) | **UART0 to AT32**: PE0 func5 pull0 (bl:0x80003F50), PE1 func5 pull0 (bl:0x80003F60-94); CCU 0x01C20068 \|= 1<<20 (bl:0x80003F9C-FC0); 0x01C202D0 &= ~(1<<20) (bl:0x80003FC4-FE4); `delay_ms(10)` (bl:0x80003FE8); 0x01C202D0 \|= 1<<20 (bl:0x80003FF0-0x8000400C); IER=3, FCR=0x37, MCR=0, 8N1, divisor from CPU/4 → 55 (115 909 baud). | V |
| 1.4 | bl:0x80000C90/0x80000C94 → 0x80006EE8(5,1,0), 0x80006F68 | Watchdog configure + enable (0x01C20CB4/CB8…). Feeds at bl:0x80006FB8 (0x01C20CB0). | I (register meaning not decoded) |
| 1.5 | bl:0x80000C9C → 0x8000603C(0) | **SPI0 flash pins** PC0-3 func2 pull0 (bl:0x80005FB4) + drive 3 (bl:0x80005FC4); SPI0 gate/reset. Then bl:0x80000CA8 → 0x80006374 reads flash unique-ID (`4B`). | V |
| **1.6** | **bl:0x80000CAC-0x80000CCC** | **PE4: `pio_cfg(PE,4,func=1 out,pull=1 pull-up)` (bl:0x80000CC0), then `pio_set(PE,4)` (bl:0x80000CCC) → PE4 = 1.** This happens before LCD init and before any AT32 query. | V |
| 1.7 | bl:0x80000CDC → 0x80007964 | LCD reset + panel init: `pio_cfg` PA1 out pull-up (bl:0x800078EC), PA2 out pull-up (bl:0x80007900), PD9 out pull-up (bl:0x80007918), PD1 out pull-up (bl:0x8000792C), PD12 out pull-up (bl:0x80007944); PD12 set (bl:0x80007974); **PA1 (LCD reset): set (bl:0x80007984), delay 50, clr (bl:0x80007998), delay 100, set (bl:0x800079AC), delay 100**; then 3-wire bit-bang panel commands on PD12/PD1/PD9 (bl:0x8000706C/0x80007170…); DCS 0x11 +120 ms, 0x29 +50 ms (NOTES: bl:0x80007C38/0x80007C48). | V (pins/ordering), I (roles of PD1/PD9/PD12) |
| 1.8 | bl:0x80000CF0 → 0x80005458 (→ 0x800050C0) | TCON/DEBE: PD pins func2 pull0 for panel type 1: PD18-21, PD1-11, PD13-17 (bl:0x80005124-0x800053AC); PLL_VIDEO, TCON/DEBE gates; FB 0x81340000 cleared (bl:0x80000CF4-D10). | V |
| 1.9 | bl:0x80000D14 → 0x80000744 | **AT32 `0x16(00)`** (`AA 55 16 01 00 00 17`, bl:0x80000444), up to 5 tries, each waits ≤100 ms (50×`delay_ms(2)`, bl:0x800003BC) for any valid frame (cmd is not compared); then **`0x12(00)`** (`AA 55 12 01 00 00 13`, bl:0x800004A8), ≤5 tries. | V |
| 1.10 | bl:0x80000D18 → 0x80000500 | **AT32 `0x14(00)`** (`AA 55 14 01 00 00 15`), ≤5 tries; first 12 data bytes of the reply copied (UUID). | V |
| 1.11 | bl:0x80000D20 → 0x80000678 | **AT32 `0x26`, len 0x10, data `01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F 00`**: full frame `AA 55 26 10 01 02 … 0F 00 00 AE` (bl:0x80000694; payload from 0x80012E9C, confirmed in `bl.bin` at 0x12E9C and in `dev/out/offline_tests.log`). `delay_ms(10)` (bl:0x8000069C) then wait for 16-byte reply. Reply is **not compared** to anything (copied to the buffer used for AES). | V |
| 1.12 | bl:0x80000D30 → 0x80002BE8 | AES decrypt setup (pure software). | V |
| 1.13 | bl:0x80000D34 → 0x80000A78 | Battery gate. If `(S & 0x0F) ≤ 1`: low-battery screen loop with `0x12` polling every 500 ms (bl:0x80000AAC) until charging bit; else returns immediately. | V |
| 1.14 | bl:0x80000D38-D74 | Update-magic check at 0x81F80000 (not set on normal boot). | V |
| 1.15 | bl:0x80000D78 → 0x80000AD8 | **Charging screen only if `S & 0x20`**. In that path: **PE4 cleared (bl:0x80000B14) → PE4 = 0 for the whole charging screen**; exit by long Power press: `0x21(01)` (bl:0x80000BE0) → 100 ms → PE4 set (bl:0x80000BF4) → 5 ms → PE4 clr (bl:0x80000C08) → 5 ms → PE4 set (bl:0x80000C1C) → falls into the normal launch path 1.16. | V |
| 1.16 | bl:0x80000D7C-DB0 | Reads boot-reason u16 @0x800149C4 (filled by an **unsolicited AT32 `0x23` frame**). `0` → `0x21(00)` + hang (bl:0x80000E00-08). Otherwise clears it, `delay_ms(50)`, rereads: `0x1998` → launch (bl:0x80000DAC `bleq 0x80000A00`); `0x0108` → USB/other mode (`0x21(01)` bl:0x80000DB8, loop 600×100 ms, then `0x21(00)`). | V |
| **1.17** | **bl:0x80000A00 (launch)** | **(a)** `0x25(01)` (`AA 55 25 01 01 00 27`) at bl:0x80000A08. **(b)** `pio_cfg(PE,4,func=1,pull=0 — pull REMOVED)` bl:0x80000A20. **(c)** `pio_set(PE4)` bl:0x80000A2C. **(d)** WDT feed bl:0x80000A30. **(e)** `delay_ms(30)` bl:0x80000A38. **(f)** `0x21(01)` (`AA 55 21 01 01 00 23`) bl:0x80000A40. **(g)** `pio_clr(PE4)` bl:0x80000A4C (PE4 low). **(h)** `delay_ms(5)` bl:0x80000A54. **(i)** `pio_set(PE4)` bl:0x80000A60 (PE4 high, stays high). | V |
| 1.18 | bl:0x80000A64 → 0x80000788 | Logo: read 237 KB from flash 0x46028 (SPI0), blit, `delay_ms(1)` (bl:0x80000880), **PA2 set = backlight on** (bl:0x80000888). | V |
| 1.19 | bl:0x80000A6C → 0x8000089C; bl:0x80000A74 `b 0x80002330` | App loader: SPI0 reads, CRC16, XOR 0xBD, AES. The `eGON.EXE` shortcut does not match for the stock image. At the end: **`delay_ms(2000)` bl:0x8000257C, `delay_ms(1000)` bl:0x80002588**, then bl:0x80005880(1), bl:0x800058C0(0x80), WDT feed, `blx r7` (bl:0x800025A8) → app entry 0x80080000. | V |

Nothing else in the bootloader touches PE (other than PE0/PE1/PE4), PD0, PE3, PE5, PE11, PE12 or PA0 [V: complete call-site enumeration of 0x80005964/E8/FC/0x80005A10/0x80005A24].

### 1.3 Phase 2: app (entry 0x80080040 → `rtthread_startup` 0x800829A4)

| # | VA | Action | Tag |
|---|----|--------|-----|
| 2.1 | 0x800829B0 → 0x800D78B4 `rt_hw_board_init` | MMU table (0x800D7A24), heap 0x81000000-0x82000000, **UART1 console 460800: PA2 func5 pull0 (0x80089BCC), PA3 func5 pull0 (0x80089BE0)**; CCU 0x01C20068 \|= 1<<21, 0x01C202D0 \|= 1<<21 (uart_init n=1, 0x80089B38). OS tick Timer1 1 kHz, IRQ 14 (0x800D7938…0x800D794C). | V |
| 2.2 | 0x800D1CA4 `main` | Prints clocks; KEYADC init 0x800871A4(0); WDT cfg 0x8008AD84(5,1,0) @0x800D1D10 + enable @0x800D1D14; config load 0x80094C28 (SPI0 flash, no GPIO). Creates threads in this order: **IR_CMD** entry 0x80086DF8 prio 2 (0x800D1D38), **Device** 0x80085950 prio 1 (0x800D1D68), **GUI** 0x80086104 prio 1 (0x800D1D94), **Audio** 0x80083554 prio 5 (0x800D1DC0). Main thread itself is prio 2 (0x800829C0-0x800829DC). Then `rt_thread_delay(100)` @0x800D1E04, event send, **AT32 `0x13(00)`** (`AA 55 13 01 00 00 14`) @0x800D1E18 → 0x800A7564. | V |
| 2.3 | 0x80085950 Device_Thread (prio 1, runs first because it preempts main) | `uart_init(0, 600 MHz, 115200, irq)` @0x800859B0: **PE0 func5 pull0 (0x80089B90), PE1 func5 pull0 (0x80089BA4)**, CCU 0x01C20068/0x01C202D0 bit 20, IRQ 1. **`pio_cfg(PE,5,func=1 output,pull=0)` @0x800859C4** (no DATA write anywhere, see §2.2). **`pio_cfg(PA,0,func=0 input,pull=2 pull-down)` @0x800859D8** (SD-detect). **64×0x00 to UART0** (0x800859E4-0x800859F8). Then every 500 ms (0x80085A4C): SD-detect poll (0x800DAA4C reads PA0), WDT flags. | V |
| 2.4 | 0x80086104 GUI_Thread | LVGL + LCD driver init (0x800CB8D4/0x800CB978 → 0x80087374: panel type = 1 [V, RAM 0x80170CDC=1] → **PD18-21, PD1-11, PD13-17 func2 pull0**; PD0, PD12, PE0-5 NOT touched), then AT32 **`0x12(00)`** @0x8008614C (0x800A76E8), **`0x14(00)`** @0x80086150 and again @0x80086170 (0x800A6684). Later every ~6 s `0x12`. | V |
| 2.5 | 0x80083554 Audio_Thread (prio 5) | **`pio_cfg(PD,0,func=1 out,pull=0)` @0x800835B0; `pio_set(PD,0)` @0x800835BC (PD0 = 1)**; again `pio_set(PD,0)` @0x80083680 after every audio event. **`pio_cfg(PE,3,func=0 input,pull=0)` @0x80083610.** Codec: CCU 0x01C20068/0x01C202D0 bit 0, PLL_AUDIO 0x01C20008=0x80005514, CODEC_CLK 0x01C20140 \|= 1<<31 (per `sec_lcd_sd_cfg_boot.md`, not re-derived). | V (pins) |
| **2.6** | **0x80086DF8 IR_CMD_Thread** (runs when prio-1 threads block; ~100-300 ms after Device_Thread [I]) | **(a)** two `rt_sem_create` (0x80086E04, 0x80086E1C). **(b)** `0x800867A4(0)` @0x80086E2C = TWI0 pins+clock+enable (full detail §3). **(c)** `0x80086864(0,0,400000)` @0x80086E3C = CCR. **(d)** slave-address variable ← 0x70 @0x80086E44 (no HW). **(e)** `0x800DB7F4(1)` @0x80086E4C = SPI1: PE7-PE10 func4 pull0 + drive 3 (0x800DB85C/0x800DB86C); gate 0x01C20060 bit21, reset 0x01C202C0 bit21. **(f)** `clk_en(6)` @0x80086E50 → DMA gate 0x01C20060/0x01C202C0 bit 6 (0x80087850). **(g)** `rt_thread_delay(1000)` @0x80086E54. **(h)** `0x800DF804` @0x80086E5C → first command `sensor_cmd(0x74,0x20,R,{00},1)` @0x800DF8A4 (0x800AD66C), then `sensor_resp` @0x800DF8B8 (0x800AD468). | V |
| 2.7 | 0x80086E78-0x80086EC0 (after init commands) | delay 500 → **`pio_cfg(PE,5,func=6,pull=0)` @0x80086E90**, `eint_cfg(PE,5,mode 0)` @0x80086EA0, IRQ 39 → ISR 0x8008717C, `eint_enable` @0x80086EC0; then TCON/DEFE; delay 2000 → frame loop. | V |

### 1.4 Every GPIO output / mux touched anywhere in the stock chain (exhaustive)

| Pin | Stock chain | When |
|-----|-------------|------|
| PA0 | input, pull-down (SD detect) | app 0x800859D8 |
| PA1 | output, pull-up; LCD reset pulses | bl:0x800078EC / 0x80007984-0x800079AC |
| PA2 | output pull-up (bl:0x80007900), backlight set (bl:0x80000888); UART1-RX func5 (0x80089BCC) then PWM0 func3 (0x80087904, only when backlight code runs) | boot0 UART1 / bl / app |
| PA3 | UART1 TX func5 | b0:0x206C, app 0x80089BE0 |
| PC0-3 | SPI0 func2 drv3 | b0, bl:0x80005FB4 |
| PD0 | **output, pull 0, DATA=1** | app 0x800835B0-0x800835BC (+0x80083680) |
| PD1, PD9, PD12 | output pull-up (panel 3-wire) | bl:0x80007918-0x80007944 |
| PD1-11, PD13-21 | LCD func2 pull0 | bl:0x800050C0, app 0x80087374 |
| PE0, PE1 | UART0 func5 pull0 | bl:0x80003F50-94, app 0x80089B90/A4 |
| PE3 | input pull0 | app 0x80083610 |
| **PE4** | **output; bl pull-up + set (bl:0x80000CC0/CCC); launch: pull0 + set, low 5 ms, set (bl:0x80000A20-0x80000A60); in charge mode low (bl:0x80000B14)** | bootloader only; **app never touches** |
| **PE5** | **output func1 pull0 (0x800859C4) → later EINT func6 (0x80086E90)**. DATA never written by app. | app |
| PE6 | PWM1 func3 only if ch=1 (0x8008791C) — no caller uses ch=1 | not executed |
| PE7-10 | SPI1 func4 pull0 drv3 | app 0x800DB85C/6C (UART2 variant on PE7/8 func3 exists in 0x80089B38 but is never called: only n=0 and n=1) |
| **PE11, PE12** | **func3 pull-up, nothing else, never reconfigured** | app 0x800867D4/E8 only |
| PF0-5 | SDC0 func2/3 pull-up | app 0x80088374/98 (SD; not on the path to the first I2C) |

No other pin in any port is configured or written; there is no PB usage at all. [V]

### 1.5 Timing caveat (important for any "needs N seconds" hypothesis)

* The bootloader's `delay_ms` (bl:0x8000444C) busy-waits on AVS counter 1. Its divisor is set at bl:0x80006CC8-0x80006CF4 to `(1000*3<<19) + 0xFFFF0000 = 0x5DBF0000`. The AVS_CNT1_D field is [27:16] and only **12 bits** wide, so the value that sticks is 0xDBF (3519) → 24 MHz/3520 ≈ 6.8 kHz, not 1 kHz. **If so, every `delay_ms(N)` in the bootloader is ~6.8× shorter than N ms** (the 3000 "ms" pause would be ~0.44 s, the 30 ms before `0x21(01)` ~4.4 ms, the 5 ms PE4 low pulse ~0.7 ms). **[U]**: I could not verify the hardware field width statically; measure how long the logo stays on (already suggested in perf/NOTES §7). The app's `rt_thread_delay` values are real milliseconds (RT-Thread tick 1 kHz from Timer1 [V]).
* Time from the bootloader's `0x21(01)`/PE4 pulse to the first stock I2C START: logo+load ≈ 0.4-0.6 s [I] + 3000 "ms" (0.44 s or 3.0 s, see above) + app boot until IR thread runs ≈ 0.2-0.4 s [I] + 1.0 s = **≈ 2.1-2.5 s (12-bit AVS) or ≈ 4.7-5.0 s (true ms)**.
* Same interval in our firmware: `0x21(01)` → PE4 pulse (5 ms) → 100 ms → second `0x21(01)` → sensor_init: GPIO probe (2 ms), TWI/DMA/SPI1/DEFE init, `mdelay(1500)` → first START at **≈ +1.65 s**. Hardware-TWI probing then lasts only ≈ +1.65…+2.9 s (4 probes; each START times out after ~500 k register reads, then `mdelay(200)`), after which `twi0_use_bitbang(1)` is latched permanently.

---------------------------------------------------------------------------------------------------

## 2. Diff list: "stock does X, ours does not / does differently"

Our-firmware references: `fw/src/at32.c`, `sensor.c`, `twi.c`, `uart.c`, `gpio.c`, `lcd.c`, `spi1.c`, `main.c`.

### 2.1 AT32 / PE4 handshake (the only area where a power/reset gate can live)

| # | Stock (verified) | Ours | Verdict |
|---|------------------|------|---------|
| D1 | `0x26` len 0x10, data **`01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F 00`**, then waits for the 16-byte reply (bl:0x80000678-0x800006A8). Frame `AA 55 26 10 01…0F 00 00 AE`. | `at32.c:241-242`: `z16[16] = {0}` → frame `AA 55 26 10 00×16 00 36`. Reply ignored. | **DIFFERENT (payload).** Looks like a challenge/response channel; the stock bootloader does not compare the reply, but the AT32 may check the request. **[U]** what the AT32 does with it. |
| D2 | Waits for a valid reply (≤100 ms ×5 tries) after each of `0x16`, `0x12`, `0x14`, and 10 ms+reply after `0x26`. | `mdelay(20)` after each; never checks that any reply arrived; no retry. | DIFFERENT. If the AT32 is slower than 20 ms or ignores our requests, we never find out. |
| D3 | Waits for the unsolicited `0x23` boot-reason frame before launching; `0` → shut down; only `0x1998` → normal launch; clears the variable, waits 50 ms and rereads (bl:0x80000D7C-DB0). | Never waits, never checks. `boot_reason` is stored in `st.boot_reason` but not shown. | **DIFFERENT.** We do not know what reason code the AT32 reports on our (FEL, USB-connected) boot. |
| D4 | `0x25(01)` sent **once**, first action of the launch path (bl:0x80000A08). | Sent once, after the queries (`at32.c:246`). | Same. |
| D5 | `0x21(01)` sent **once**, 30 "ms" after `0x25` (bl:0x80000A40), followed by PE4 low 5 "ms" → high. | `0x21(01)`, PE4 low 5 ms, high, then **100 ms later a second `0x21(01)`** (`at32.c:254`). | DIFFERENT (extra frame). Probably harmless, but stock sends exactly one. |
| D6 | PE4: configured out + **pull-up** at boot (bl:0x80000CC0), re-configured out + **no pull** at launch (bl:0x80000A20), high until pulse, pulse, high forever. First high is **before LCD init and before all queries** (≥0.5 s before the pulse). | Out + pull-up, set high at start of `at32_init` (after LCD init), pull-up never removed; pulse same shape. PE4 high lead time before `0x25` ≈ 110 ms. | Minor difference (pull, lead time). Pulse shape/ordering relative to `0x25`/`0x21` matches: `0x25 → (PE4 high) → 30 → 0x21 → PE4 low 5 → PE4 high`. |
| D7 | Charge-mode path (S&0x20): PE4 held **low**, exit sequence high-low-high (bl:0x80000B14…0x80000C1C). | Not implemented (no check of battery bit before launch). | If the AT32 reports charging (USB plugged for FEL), stock would NOT launch the app until a Power long-press. We launch regardless. **[U]** whether that matters to the AT32. |
| D8 | App phase: 64×0x00, `0x12`, `0x14`, `0x14`, `0x13` after launch (2.3-2.4 above). **No `0x21`/`0x25`/`0x26` in the app.** | 64×0x00 first, then the bootloader-equivalent sequence. `0x13` and the second `0x14` are not sent. | Cosmetic. |
| D9 | First sensor access ≈ 2.1-5 s after the `0x21(01)`/PE4 pulse (§1.5). | ≈ 1.65 s, hardware retries stop at ≈ 2.9 s, then bit-bang forever. | DIFFERENT (earlier, shorter retry window). |

### 2.2 PE5

* Stock: output (func1, pull 0) from 0x800859C4 until 0x80086E90 (≈1.3-1.8 s). DATA **not written** by the app; the app has no "clear" helper at all (only `set` at 0x800860F0, called solely for PD0). The bootloader's PE DATA read-modify-write (`pio_set(PE4)`, last at bl:0x80000A60) writes back what it **read** for PE5 while PE5 was in func 7 ("disabled"), which the PIO manual calls undefined, probably 0. **Stock level on PE5 is therefore indeterminate, not "held low".** [V that it is an output; I that it is probably low]
* Ours: `sensor.c:214-215` explicit `pio_clr` then output → hard 0 for ≈1.5 s (while the sensor is not yet answering), then func6/EINT (`sensor.c:315`), same as stock. Also ours first samples PE5/PE11/PE12 as inputs with pull toggles (`sensor.c:197-211`); stock does none of that.
* Safety note: PE5 is documented as the frame-sync line from the module. Driving it, even low, is a possible contention. The cheapest safe behaviour is to leave PE5 as an input (func 0, pull 0) until the module answers. Stock's own PE5-output window is a likely harmless leftover.

### 2.3 Other pins/regs

| # | Stock | Ours | Verdict |
|---|-------|------|---------|
| D10 | PD0: output, pull 0, **DATA = 1** at app start (0x800835B0/BC), re-set after each audio event. Previous analyst's guess: audio amp (8002A) enable. | Never touched. | DIFFERENT. Cheap to replicate (set PD0 = 1). Unlikely to be the sensor rail [I]. |
| D11 | PE3: input, pull 0 (0x80083610). | Untouched (stays func 7 from BROM). | DIFFERENT, probably irrelevant (no reader of PE3 found). |
| D12 | PA0: input, pull-down (SD detect). | Untouched. | Irrelevant to the sensor. |
| D13 | PA2 backlight: bl output, app PWM0 func3 at 30 kHz (when brightness code runs); UART1 RX func5 at console init. | PA2 plain output. | Irrelevant to the sensor. |
| D14 | PE7-10 SPI1: `cfg func4, drv 3, pull 0` (0x800DB85C/6C). | `spi1.c`: `cfg func4, drv 3, pull 0`. | Same. |
| D15 | PE11/PE12: func3, pull-up, **no input-sampling or pull toggling beforehand**. | `sensor.c:197-211`: func0/pull0 → read → pull-up → read, then func3. | Harmless on paper (ordering only). |
| D16 | TWI0 gate+reset: gate bit set; reset **only released**, never asserted (BROM leaves reset asserted). | Gate set, reset **asserted, 1 ms, released** (`twi.c`). | Different, see §3. |
| D17 | Boot reason, charge-mode screen, battery gate in the bootloader. | none | see D3/D7. |

---------------------------------------------------------------------------------------------------

## 3. TWI0 comparison: stock vs `fw/src/twi.c`

### 3.1 Stock init: `0x800867A4(0)` @0x80086E2C, `0x80086864(0,0,0x61A80)` @0x80086E3C [V]

| Step | Stock (VA) | Ours (`twi.c: twi0_init`) |
|------|------------|---------------------------|
| 1 | `pio_cfg(PE=0x01C20890, 11, func 3, pull 1)` and `(…, 12, 3, 1)` (0x800867D4, 0x800867E8): CFG1 field (pin 11: shift 12; pin 12: shift 16): bic 0xF, store, then or 3 and store; PULL0 (PE+0x1C) fields (shift 22/24): bic 3, store, or 1, store. **No DRV write.** | `pio_cfg(E,11,3); pio_pull(E,11,1); pio_cfg(E,12,3); pio_pull(E,12,1)`. Same final register values (CFG1 and PULL0; DRV default). |
| 2 | `0x01C20068 \|= 1<<(16+n)` (0x800867EC-0x80086804), `0x01C202D0 \|= 1<<(16+n)` (0x80086808-0x80086814) = **gate on, reset release, no prior assert**. n=0 → bit 16. | `GATE2 \|= 1<<16`, `RST2 &= ~(1<<16)` (assert), `mdelay(1)`, `RST2 \|= 1<<16`. **DIFF:** extra reset assert; the 1 ms is between assert and release. |
| 3 | `0x80095B10(1)` @0x8008681C = busy `delay_ms(1)` (AVS-based; ≥0.15 ms, see §1.5) **after reset release, before touching TWI regs**. | No delay between release and the first TWI write (`wr(TWI_CNTR, EN)` immediately). **DIFF (timing).** |
| 4 | `TWI_CNTR (0x01C2700C) \|= 0x40` (BUS_EN), 0x80086820-0x8008682C (read-modify-write). | `wr(TWI_CNTR, 0x40)` (plain write). Same bits. |
| 5 | `TWI_SRST (0x01C27018) \|= 1`, 0x80086830-0x8008683C. **No wait for self-clear** (the CCR computation that follows takes tens of µs). | `wr(TWI_SRST,1)`; polls up to 100 000 reads for bit0 to clear; **then rewrites `TWI_CNTR = EN` again.** **DIFF (order/robustness):** ours restores BUS_EN after the soft reset, stock does not. If soft reset clears BUS_EN, stock would not work, so on this IP it evidently does not. |
| 6 | `0x80086864`: finds M (0..15) and N (0..7) maximising `f = APB/(10·(M+1)·2^N) ≤ target (400 kHz)`; **`CCR (0x01C27014) = (N & 7) \| ((M & 0xF) << 3)`** (0x80086924-0x80086940). APB from `0x800A6818`. | Same search and the same encoding `(m<<3)\|n`. With APB 102 MHz both pick N=1, M=12 (392 kHz) [computed]. |
| 7 | **No write to EFR, ADDR, XADDR, LCR, INT_EN.** | `wr(TWI_EFR,0)` (reset default, harmless). No ADDR/XADDR/LCR/INT_EN. |
| 8 | PE11/PE12 are not touched again after this. | Same, until the bit-bang fallback. |

### 3.2 Low-level routines [V], all with n=0 (TWI0, base 0x01C27000)

| Function | Stock | Ours | Same? |
|----------|-------|------|-------|
| bus-idle check `0x8009F83C` (called from 0x800AD4D8/0x800AD514/0x800AD714) | polls `TWI_STAT == 0xF8`, 0x7A120 (500 000) iterations, else prints error and returns 0 | `twi0_bus_idle`: polls `STAT == 0xF8`, 500 000 iterations | Yes |
| START `0x8009FB34` | `CNTR \|= 0x20`; `CNTR &= ~0x08`; poll `CNTR & 0x20` until clear (≤500 000); then 0x8009FC64: wait `CNTR & 0x08` (≤500 000), return `STAT` | `twi_start`: `CNTR \|= STA`; `CNTR &= ~INT`; poll STA clear (≤500 000); `twi_wait_int` (≤500 000), accept `STAT` 0x08 or 0x10 | Yes |
| address+first byte `0x8009FCDC(n,addr,&buf,len)` | `DATA = addr<<1` (`lsl #1` @0x8009FCF4); `CNTR &= ~INT`; wait; expect `STAT==0x18`; then each byte: `DATA=b; CNTR &= ~INT; wait; expect 0x28` | `twi0_write`: same expectations 0x18 / 0x28 | Yes |
| continue writing `0x8009F8B0(n,buf,len)` | `DATA=b; CNTR&=~INT; wait; expect 0x28` per byte, no new address | ours does everything in one `twi0_write` loop | Same bus waveform |
| read `0x8009F948` | `DATA = (addr<<1)\|1` (`orr` @0x8009F964); `CNTR &= ~INT`; wait; expect `STAT==0x40`; `CNTR \|= 0x04` (ACK); each byte: last byte `CNTR &= ~0x04`, `CNTR &= ~0x08`, wait INT, expect 0x58 (last) / 0x50, read DATA | `twi0_read`: same | Yes |
| STOP `0x8009FBCC` | `CNTR \|= 0x10`; `CNTR &= ~0x08`; poll `CNTR & 0x10` clear (≤500 000); read `STAT` | `twi_stop` | Yes |
| Transaction shape (0x800AD66C) | idle check; START; `E0 AA` ; then `F0 len+4 36 cls sub rw data… chk FF`; STOP. Response (0x800AD468): `rt_thread_delay(20)` (0x800AD4C8); idle check; `START E0 BB STOP`; `START E1 rd[2] STOP`; repeat while len<4 (≤75×); `START E0 CC STOP`; `START E1 rd[n] STOP`; validate. | `sensor_cmd` writes the same bytes (`AA F0 len 36 cls sub rw data chk FF`); `sensor_resp` same BB / CC steps, 20 ms between tries | Yes |

Conclusion for item 3: **no difference in the TWI0 pin/clock/START/STOP/byte sequence can produce a persistent "SCL and SDA low" state.** The register-level deltas are: extra reset pulse, plain `CNTR=` writes, SRST wait + BUS_EN rewrite, `EFR=0`, and no post-reset delay.

### 3.3 The evidence, re-read

* LCR 0x0A = bit5/bit4 (SCL_STATE/SDA_STATE) = 0, bit3/bit1 (CTL) = 1, EN bits 0 [I from the Allwinner TWI layout; LCR reset value 0x3A]. Together with "STA never clears, STAT stays 0xF8" this means the controller is waiting for a free bus because it sees the lines low. [I]
* GPIO sample before `twi0_init` (func 0, pull off and pull-up): 1/1. So the lines were high until the pads were muxed to TWI0 and the block was released from reset. Two different explanations produce exactly this and software cannot tell them apart:
  (a) something **external** pulls the lines low only once we start driving the bus (or after the module power state changes within these few ms);
  (b) the **TWI0 pad/controller itself** is asserting low (for example outputs low in the post-reset state).
  The bit-bang experiment argues for external: with the TWI block uninvolved (pads in func 0/1), released lines still read low after our own low pulses, so they cannot recover. A line that cannot rise through a ~100 kΩ internal pull-up suggests that **no strong external pull-up is present** (module-side pull-ups unpowered) or that the line is held. **[I]**, not proven.

---------------------------------------------------------------------------------------------------

## 4. Does anything else use or reconfigure PE11/PE12, or a different TWI?

* [V] PE11/PE12 are configured at exactly one place in the whole app: 0x800867D4/0x800867E8 (inside `0x800867A4`). No other `pio_cfg`/`pio_drv`/`pio_set` call site names PE11/PE12 (full list in §1.4 and `callers.py` output). The LCD mode-3 branch (0x80087560) would set PE0-PE5 to func3, but panel type is 1 [V RAM 0x80170CDC], so it is not executed.
* [V] Only TWI0 is used: `0x800867A4` has one caller, argument 0 (0x80086E2C); `0x80086864` one caller (0x80086E3C), n=0; all low-level routines are called with r0=0 only (0x800AD4D8… and others listed in §3.2). Controller base 0x01C27000, never 0x01C27400/0x01C27800. The `n` argument in the driver exists but only 0 is ever passed.
* [V] UART2 shares PE7/PE8 with SPI1 in code, but `uart_init(2)` is never called (callers of 0x80089B38 pass 0 and 1 only). SPI1 uses PE7-PE10 only.
* [V] Nothing in the bootloader or boot0 touches PE11/PE12.
* [V] Pin-function numbers are therefore exactly **PE11 = SCK func 3, PE12 = SDA func 3, pull-up 1, DRV default**, same as ours. The "second hypothesis" (wrong function routing) is not supported: stock uses the same pins and the same function number on the same silicon, so a routing difference cannot exist unless the stock chain relies on state that we lack (§5).

---------------------------------------------------------------------------------------------------

## 5. Ranked conclusions

Honest framing: static analysis cannot see the AT32's firmware or the board, so the ranking is by fit to the evidence, not proof. Everything verifiable on the SoC side matches stock, so the cause is probably **outside the SoC register set**.

| Rank | Hypothesis | Conf. | Why | Contra |
|------|-----------|-------|-----|--------|
| 1 | **Module not yet powered/ready/reset because the AT32 "run mode" or PE4 handshake is not equivalent to stock's.** Sub-causes, in order: (1a) AT32 expects `0x26` payload `01…0F 00` and/or the exchange being completed (reply received, `0x23` reason `0x1998`) before it enables peripherals; (1b) our first access is ~0.5-3.3 s earlier than stock and our HW retry window is short (≈1.25 s), then the bit-bang pokes the module for a long time; (1c) AT32 sees USB/charging (FEL needs USB) and stays in a charge-style mode, while stock refuses to launch in that state unless Power is held (bl:0x80000AD8). | **~50 %** combined (1a ~20, 1b ~15, 1c ~15) | Every stock output/pin/register that the SoC performs before the first I2C is accounted for (§1.4) and nothing there can gate a sensor rail except PE4, PD0, PE5; the AT32 can. The lines behave like "no strong pull-up" (§3.3). The stock bootloader treats the AT32 as a gatekeeper (challenge, boot-reason, charge-mode). | We replicate `0x25`, `0x21`, PE4 shape, so a pure "missing command" explanation is weaker; the AT32 may need nothing more than what we send. |
| 2 | **Physical/board side**: flex not seated, module dead, or the I2C lines have no pull-ups unless the module is powered (module-side pull-ups). | ~20 % | The lines read high with no pull at rest, but cannot recover after being driven low. | Does the same unit show thermal on stock boot? If yes, this drops to <5 %. |
| 3 | **TWI0/pad self-inflicted** (extra reset pulse, no post-reset delay, controller output low in post-reset state). | ~10 % | Only software delta in the I2C path (§3). | The bit-bang fallback also fails with TWI0 out of the picture (§3.3), which argues against it. |
| 4 | **PD0 / PE3 / PE5-latch / PA0 state** (stock sets PD0=1 and PE5 as output; ours drives PE5 low and never sets PD0). | ~10 % | Only remaining output pins that differ. | PD0 is most likely the audio amp; PE5 is documented as the module's frame sync. |
| 5 | Pin-function routing (PE11/PE12 func 3 not TWI0). | <5 % | Stock uses the identical call. | |

### 5.1 Single experiment that discriminates

**Run the unmodified stock bootloader (and therefore the stock app) from RAM through FEL, after our Stage A DRAM init, with the USB cable connected exactly as in your normal sessions.**

* Payload: the decoded bootloader body `analysis/perf/bl.bin` (flash 0x6020…, XOR 0x53; same as what boot0 copies to 0x80000000, see `perf/NOTES.md §0`; check that its length matches the header). `sunxi-fel write 0x80000000 bl.bin` then `exe 0x80000000`. boot0 calls it with no arguments (b0:0x378) and it sets its own stacks (bl:0x80000000-0x8000002C), so nothing else is needed.
* The bootloader reads the app from the real SPI flash (SPI0) and starts it; the stock thermal image should appear.
* Interpretation:
  * **Thermal image appears** → the board, the module and the FEL/USB environment are fine. The cause is on our side; go to hypothesis 1a/1b: replicate `0x26 01…0F 00`, wait for replies and `0x23`, delay the first I2C to ≥5 s after `0x21(01)` and keep retrying hardware TWI for ≥30 s without bit-bang.
  * **No thermal image** → environment/AT32 state (USB present, boot reason), or hardware. Then try the same with USB unplugged right after `exe` (keep battery power) and check module VDD/I2C pull-up voltage with a meter on the connector.

Cheap software-only variant if FEL-ing the stock bootloader is unwanted: in `sensor_init` wait ≥6 s after the second `0x21(01)`, retry the hardware TWI START every 500 ms for 60 s (no bit-bang), log `TWI_LCR`/`TWI_STAT` each try, send the exact stock `0x26` payload, and display `st.boot_reason`, `batt_raw` (bit5 = charging) and the AT32 rx-command histogram on the HUD. If TWI comes up at second T, that gives the module boot time.

---------------------------------------------------------------------------------------------------

## 6. Not verified / limits

* AT32 firmware behaviour (what `0x21(01)`, `0x25(01)`, `0x26`, PE4 and the `0x23` frame do inside the AT32) [U].
* Absolute stock timing: the bootloader `delay_ms` calibration (§1.5) [U]; thread start offsets (§1.3 2.6, "~100-300 ms") [I].
* PE5 output level in stock (data latch not written) [U/I].
* Watchdog register semantics in the bootloader (bl:0x80006EE8/0x80006F68) [I].
* boot0 `clock_init`/DRAM details are taken from `perf/NOTES.md` and `fw/src/clk.c`; not re-disassembled here.
* The roles of PD1/PD9/PD12 in the panel's 3-wire bit-bang (CS/SCK/SDA order) are taken from the previous analyst [I]; irrelevant to the sensor.
* PE DATA read value for pins in func 7 ("disabled") is architecturally undefined in the manual; I did not measure it.
* No dynamic confirmation of anything above. The app's AES zones are decrypted in `app_decrypted_0x80080000.bin`, but `hwspec/app.asm` shows them as ARM garbage where they are Thumb. My literal-pool scans cover both modes; a Thumb routine that builds a PIO address arithmetically (instead of from a literal pool) would not have been caught, but no such pattern was found in the neighbourhood of any function discussed here.
