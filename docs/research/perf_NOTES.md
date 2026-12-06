# ET15C (F1C100s) — static performance analysis, firmware SVer119

Input: your stock flash dump, e.g. `et15c-stock-SVer119.bin` (read-only). Nothing was run on hardware; no patched images were produced.
Markers: **[V]** = verified in the disassembly (address/offset given); **[G]** = guess/inference. In short: [V] = verified in the disassembly, [G] = guess/inference.

## 0. Layout (only what matters for performance)

| Stage | Flash | Runs at | Encoding | Verified by |
|---|---|---|---|---|
| boot0 (eGON.BT0) | 0x0000–0x4E00 | SRAM 0x0 | plain ARM | BROM |
| bootloader | header 0x6000, body 0x6020–0x1AE00 | 0x80000000 | XOR 0x53 | boot0: 3×CRC16 |
| logo (eGON.BMP) | 0x46000 | → 0x813B0000 | plain | – |
| application header | 0x45000 (64 B) | – | AES-128-CBC, device-dependent key | bootloader |
| application (RT-Thread + LVGL) | 0x80000–0x19BDE0 | 0x80080000 (1:1) | XOR 0xBD; **the first 0x100 B of every 4 KiB block** are also AES-CBC | bootloader: 2×CRC16 from the header |

* [V] boot0 reads the 0x20 B header from flash 0x6000 (`bl 0x3c90` @0x2A0), loads the body to 0x80000000, CRC16 (@0x404) over raw and decoded data, XOR 0x53 (loop @0x328), `blx 0x80000000` @0x378.
* [V] CRC16 = boot0 table @0x4B1C (CRC-16/MODBUS: poly 0xA001 reflected, init 0xFFFF). `crc_check.py`: `hdr+0xC = crc(hdr[0:12]) = 0x473A`, `hdr+0xA = crc(raw body) = 0xDFC9`, `hdr+8 = crc(decoded[0:hdr+4 = 0x14C04]) = 0x8CED` — all three match.
* [V] The bootloader loads the application in 4 KiB blocks (0x80002330): SPI read → CRC → XOR 0xBD (0x80000F58) → AES-CBC (0x80002CB4, standard AES; checked by emulation, `aesemu.py`) of the first 16×16 B → CRC; compared with the CRC from the 0x45000 header @0x80002518 / @0x80002548.
* [V] AES key: bytes 8..15 and the IV are derived from a UUID that the bootloader gets from the AT32 over UART (command 0x14, function 0x80000500). Hence ~6.25 % of the application code (the first 256 B of every 4 KiB) is **not decrypted** — startup code, part of the literal pools, function 0x800D1094 (returns the UI loop delay), names/entries of three threads, etc. This is the main limitation of the analysis.
* [V] Alternative path: if "eGON.EXE" is at flash 0x80004, the application is loaded **without XOR/AES/CRC** (0x8000089C…0x800009E4). Not taken for the stock image (it holds ciphertext). Useful when mapping the update format.

## 1. Boot timeline and all delays

### boot0 (SRAM, caches off)
* [V] CP15: only `bic V` (0x50–0x58); I/D cache and MMU stay **off** throughout boot0.
* [V] `clock_init(408000000)` @0x268 → 0x64C (see §2). DRAM init 0x1768 (base 0x80000000, clk 0x9C = 156 MHz), UART 115200.
* [V] SPI0 (0x01C05000): target speed 60 MHz (variable 0x4ED8 = 0x03938700 in the compressed .data; unpacked with `rwdecomp.py`), divider searched by the loop @0x2F78: AHB/(2·(n+1)) ≤ 60 MHz → n=1, CCTL = 0x1001 → **SCLK = 204/4 = 51 MHz**.
* [V] Read command **0x03** (Normal Read, no dummy, 1 line; 0x13 for 4-byte addresses) @0x3CBC. PIO through the FIFO in chunks ≤64 B, byte-wise `ldrb` from RXD (+0x300) via an accessor function (0x33FC…0x341C), polling FIFO_STA (+0x1C). No DMA.
* [V] boot0 delay function 0xB4C ignores its argument: 300 iterations (microseconds) — irrelevant.
* [G] 85 KB bootloader: wire time at 51 MHz ≈ 13 ms + PIO and calls without cache + XOR and 2×CRC over uncached DRAM ≈ **0.05–0.15 s** total.

### bootloader (MMU+I+D on, 0x80005538)
Main function 0x80000C34. `delay_ms` = 0x8000444C (AVS counter1, divider 24·1000).

| VA | Flash | What | Time |
|---|---|---|---|
| 0x80007988 / 0x8000799C / 0x800079B0 | 0xD9A8 / 0xD9BC / 0xD9D0 | LCD reset 50+100+100 ms | 0.25 s |
| 0x80007C38 | 0xDC58 | after DCS 0x11 Sleep-Out | 0.12 s |
| 0x80007C48 | 0xDC68 | after DCS 0x29 Display-On | 0.05 s |
| 0x80000D94 | – | wait for a code from the AT32 | 0.05 s |
| 0x80000A38 / 0x80000A54 | – | PE4 pulse 30+5 ms | 0.035 s |
| 0x800003C8 | – | AT32 reply over UART: polling 2 ms × ≤50 (100 ms timeout) | ~0 normally |
| **0x8000257C** | **0x859C** | **delay_ms(2000) before jumping to the application** | **2.0 s** |
| **0x80002588** | **0x85A8** | **delay_ms(1000) immediately after** | **1.0 s** |

* [V] Logo: 237 KB from 0x46028 (SPI PIO, 51 MHz, command 0x03; function 0x80005E00) + FB fill 0x81340000 (153 600 × `strh`) + blit (0x80000788).
* [V] Application ~1.11 MB: SPI PIO 51 MHz (wire ≈ 0.18 s) + table CRC16 twice + byte-wise XOR + AES 256 B/block. [G] Total ≈ **0.25–0.4 s**.
* [V] After the 3 s pause: 0x80005880(1), 0x800058C0(0x80), `blx 0x80080000` @0x800025A8.
* [G/caveat] delay_ms is meant to be in ms (the same call counts down "Restart after %d seconds" @0x80001948). However, 24000−1 does not fit the documented 12-bit AVS_CNT1_D field (0x01C20C8C[27:16]); if the field really is 12-bit in hardware, the real pauses are ~6.8× shorter. Cannot be determined without measurement — **time how long the logo stays on screen**.

### application (RT-Thread, 1000 Hz tick — `timer_init(1,1000,1)` @0x800D7938)
* [V] `rtthread_startup` 0x800829A4 → `rt_hw_board_init` 0x800D78B4 (MMU, heap 0x81000000–0x82000000, UART 460800) → thread "main" (0x800D32F4 → main 0x800D1CA4).
* [V] main prints `SYS/DDR/AHB/APB CLOCK:%dHz` (strings @0x800D1F84) — the frequencies are visible in the UART log.
* [V] main creates 4 threads @0x800D1D38…0x800D1DC0 (stacks 0x2000/0x2000/0x8000/0x2000, priorities 2/1/1/5); name/entry are visible only for the first (entry 0x80086DF8, the sensor thread), the rest are in encrypted pools.
* [V] Sensor thread 0x80086DF8 — fixed sleeps before the first thermal frame:

| VA | Flash | What | Time |
|---|---|---|---|
| **0x80086E54** | **0x86E54** | rt_thread_delay(1000) before sensor init | 1.0 s |
| 0x800DF804… | – | sensor init: ~20 commands via 0x800AD468, each **sleeps 20 ms** (0x800AD4C8) + status polling (up to 75×20 ms); delay(5) between commands; plus 3×delay(100) @0x800DFF74/0x800DFF80/0x800DFFAC | ≈0.8 s [G] |
| **0x80086E78** | **0x86E78** | rt_thread_delay(500) | 0.5 s |
| **0x80086F10** | **0x86F10** | rt_thread_delay(2000) before the frame loop | 2.0 s |

* [V] main: delay(100) @0x800D1E04 (does not block other threads).
* [V] Not on the normal path: 6×delay(2000) @0x8009DDF8… (service mode, then reboot), delay(1500) @0x800AA900 / @0x800DC7FC (message before power-off).

### Time summary [G]
boot0 ~0.1 s → bootloader ~0.6 s of work + **3.0 s of pure pause** + ~0.5 s of LCD delays → application: the UI appears quickly, but the **live thermal image appears about 4.3 s later**, of which ~3.5 s are fixed sleeps. Power-on to live frame ≈ 8–9 s in total, of which ≈ 6.5–7 s are deliberate pauses.

## 2. CPU and bus clocks
* [V] boot0 0x64C: CPU → OSC24M; PLL_VIDEO (0x10) = 0x81004107 (24·66/8 = 198 MHz); PLL_PERIPH (0x28) = 0x80041800 (600 MHz); AHB/APB (0x54) = 0x00012110 → AHB = CPUCLK/2, APB = AHB/2; PLL_DDR (0x20) |= EN|UPDATE. Then 0x514: PLL_CPU (0x00) = 0x80001000 (N=17, K=1, M=1) → **408 MHz**, wait for LOCK, CPU → PLL_CPU (0x50 = 2<<16).
* **CPU 408 MHz, AHB 204 MHz, APB 102 MHz, DDR 156 MHz** [V, boot0].
* [V] The bootloader does not touch the PLLs (setter 0x800035D4 is never called). [V] The application has a CPU-PLL setter 0x80089984 with **no calls in the visible code** [G: it may be called from encrypted fragments; confirm via the "SYS CLOCK" string in the UART log].
* Conclusion: the clock is not underclocked (neither 24 nor 288 MHz).

## 3. Caches and MMU
* boot0: MMU, I- and D-cache **off** [V].
* bootloader 0x80005538 [V]: TTB 0x80018000; 0–4 GB sections 0xC12 (NCNB); DRAM 0x80000000+32 MB attr=2 → **C=1, B=0 (write-through)**; DACR=1; MMU (0x800044CC), I-cache (0x8000450C), D-cache (0x800044EC) enabled.
* Application 0x800D7A24 (call @0x800D78DC, table 0x8010845C, 2 entries) [V]: `0x00000000–0xFFFFFFFF → 0xC12` (uncached), `0x80000000–0x81FFFFFF → 0xC1A` (**C=1, B=0 → write-through**); TTB 0x80278000, DACR 0x55555555, MMU+I+D enabled, I/D invalidate.
* So the cache works, but all DRAM (including the LVGL draw buffer and the FB) is **WT**: reads are cached, **every write goes to DRAM through the write buffer**, with no line bursts. For LVGL (fills/blits are mostly writes) this is a noticeable slowdown [G: 1.5–3× on fills].
* Attribute word: VA 0x80108478 (flash **0x108478**, raw `a7 b1 bd bd` = 0x00000C1A; not in the AES zone).

## 4. Display path
* [V] TCON/DEBE (RGB, not per-pixel SPI/8080): FB **ARGB8888 320×480 = 0x96000 B** @0x803B8B80 (setup 0x800CB8D4 → 0x80089ABC; DEFE 0x01E00000 in 0x800858D0). The panel is initialised with DCS commands (0x11/0x29) in the bootloader.
* [V] LVGL (API v8, lv_timer_create = 0x800D0FFC): driver {320, 480, buffer 0x8028CB20 (full-screen, 0x96000 B), flush_cb 0x80096A68}. Display refresh period **30 ms** (`mov r1,#0x1E` @0x800B676C, flash 0x0B676C); another 30 ms timer (probably indev) @0x800C0564.
* [V] flush_cb 0x80096A68 is a **software per-pixel copy** buffer→FB, 2 pixels per iteration, area->x2 reloaded every time (`ldrsh` @0x80096AF4). [G] A full screen is 153 600 32-bit writes into WT memory ≈ 8–15 ms per frame for the copy alone; 32 bpp means twice the traffic of RGB565.
* [V] Thermal frame: DMA (0x01C02000, driver 0x8008550C) from SPI1 RXD (0x01C06300), 0x31600 B → 0x804E4BE0/0x80517820; then DMA **0x85700 B (320×427×4)** from 0x8054A460 straight into the FB (0x800ADDB0…). DMA completion is polled via `rt_thread_delay(1)` (0x800ADD2C, 0x800ADEC4/0x800ADED0) — up to +1 ms latency per transfer.
* [V] Software **double** is present (dmul 0x800E5DEC, dadd 0x800E57C8, ddiv 0x800E5948, d2f 0x800E575C…), but in the visible frame code it is scalar, 1–2 times per frame (0x800ADCF4…0x800ADD88), **not per pixel**.
* [V] Loops with a per-pixel division: box filter 0x800DAFE4 (`bl 0x800810CC` in the loop @0x800DB1A8), called from 0x8009ECC4 (context not resolved). BMP→ARGB decoder for the gallery 0x800A27D8: 4 `strb` per pixel into WT memory + `umull` /320 per pixel.
* [G] Who fills 0x8054A460 (256×192→320×427 scaling and palette) — **not found**: referenced only through structures/encrypted pools. The main CPU load may be here; cannot be confirmed without decryption.

## 5. Main loop pacing
* [V] UI thread 0x80086104: loop @0x80086188 → … → `rt_thread_delay(x)` @0x8008637C, where x = result of 0x800D1094 (in the encrypted zone; [G] this is lv_timer_handler(), returning ms to the next timer).
* [V] The sensor thread waits on the VSYNC semaphore (GPIO IRQ, `rt_sem_take(-1)` @0x80086F38) → 0x800ADB6C. There is no fixed per-frame sleep (only delay(1) DMA polling).
* [V] Sensor commands from UI context: a 20 ms LVGL timer (0x80092BB8, registered @0x800ACE0C) sends commands on key presses via 0x800AD468 → **20 ms sleep + polling up to 75×20 ms** in the UI thread → the UI hangs for ≥20–25 ms per command (up to 1.5 s on error).
* [V] main thread: 1-second housekeeping loop (auto power-off) — does not affect the UI.

## 6. Ranked list of levers

| # | What | Where (flash, raw → raw) | Gain | Risk |
|---|---|---|---|---|
| 1 | Remove the 3-second bootloader pause | 0x859C `2e5df3b0`→`3753f3b0` (2000→100 ms); 0x85A8 `a95cf3b0`→`5353f3b0` (1000→0) + recompute CRC at 0x6008/0x600A/0x600C | **≈2.9 s** | low (only the logo display time; WDT is fed) |
| 2 | Sensor thread sleeps | 0x86E54 (1000→100), 0x86E78 (500→100), 0x86F10 (2000→500); raw bytes in `patchsites.txt` | up to **≈2.8 s** to the live frame | medium (sensor warm-up/calibration; first frames may be noisy). Needs an application-CRC bypass: bootloader 0x8538 `54535359`→`545353b9`, 0x8568 `59535359`→`595353b9` (+ bootloader CRC) |
| 3 | Bootloader LCD delays | 0xD9A8 / 0xD9BC / 0xD9D0 / 0xDC68 (50/100/100/50); 0xDC58 (120) | ≈0.2 s | low-medium (Sleep-Out ≥120 ms per the controller spec — better leave 0xDC58 alone) |
| 4 | LVGL refresh period 30→16 ms | 0x0B676C `a3ad1d5e`→`adad1d5e`; indev 0x0C0564 likewise | up to ~1.8× UI FPS if a frame renders in <16 ms; lower button latency | low–medium (more CPU load) |
| 5 | DRAM write-back instead of WT | 0x108478 byte `a7`→`a3` (0xC1A→0xC1E) | [G] 1.5–3× on LVGL fills/copies | **high**: the FB is read by DEBE, and SD/USB/SPI1-DMA buffers — without clean/invalidate this gives garbage on screen and in data. Experiment only; the proper way is a separate WB region just for the LVGL buffer (needs a 3rd table entry, no room → complex patch) |
| 6 | 20 ms sleep in the sensor command | 0x0AD4C8 `a9bd1d5e` (`mov r0,#20`) → 5 ms | ≈0.3 s at startup + shorter UI hangs on key presses | medium (sensor timing) |
| 7 | flush via DMA / LVGL direct mode / RGB565 | not a point patch | [G] significant | high (code rewrite) |

* All application patches need only XOR 0xBD (none of the listed offsets is in the AES zone), but the **0x45000 header with the CRC is encrypted with the device key**, so without the UUID the CRC cannot be updated → this must go together with bypassing the CRC checks in the bootloader (item 2), which in turn needs the three CRC16 values in the 0x6000 header recomputed.
* Realistic expectation: power-on to live image from ~8–9 s down to **~3–4 s** (items 1+2+3). UI smoothness: item 4 — moderate (up to ~1.5×), item 5 — potentially the largest but risky. The real causes of the "lag" are partly hidden in the encrypted 6 % of the code (the thermal image generator was not found).

## 7. What to check on the device (no patches)
1. Stopwatch: how long the logo stays on screen (checks the delay_ms calibration, §1).
2. Application UART log (460800 baud): the `SYS/DDR/AHB/APB CLOCK` strings → actual CPU frequency.
3. Time from the logo disappearing to the first thermal frame (expected ≈4.3 s).

## Scripts (all in `tools/stock-analysis/perf/`; Python via `venv/bin/python -I`)
* `decode.py` — extracts boot0, the bootloader (XOR 0x53) and the regions.
* `tdis.py` — linear ARM/Thumb disassembler with literal annotation; outputs: `s1a.asm`, `bl.asm`, `app.asm`.
* `rwdecomp.py` — unpacks armlink .data (RW compression) → `bl_rw.bin`.
* `crc_check.py` — checks the bootloader header CRC16.
* `aesemu.py` — emulation (unicorn) of the bootloader AES function (shows the key is wrong without the UUID).
* `xref.py`, `callargs.py`, `loops.py`, `pixloops.py` — xrefs, call arguments (delays), loops with calls.
* `patchsites.py` → `patchsites.txt` — all patch candidates with raw flash bytes and new values (writes nothing).
* `app.bin` — the application after XOR 0xBD, AES zones zeroed (base 0x80080000).
