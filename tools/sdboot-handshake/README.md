# ET15C SD-boot image: AT32 handshake, then back into FEL

`out/fel-at32.sunxi` is a drop-in replacement for the service-card image `fel-sdboot.sunxi`.
BROM loads it from the SD card into SRAM, it performs the **stock bootloader's AT32F425 handshake**
(UART0, PE0/PE1, PE4), logs every byte with a 24 MHz timestamp into a results block in SRAM, and then
jumps into the BROM FEL routine **exactly like fel-sdboot does**. Then you continue as usual with
`sunxi-fel` (and read the results block first).

Safety: SRAM only (no DRAM, no MMU/cache/IRQ), no clock/PLL changes (only the UART0 gate/reset bit 20,
PE0/PE1/PE4 pins and Timer2 as time base, restored before returning), **SPI0 (0x01C05000..0x01C05FFF) is never
addressed** (checked statically in every image and dynamically in the emulator). No `sunxi-fel`, USB or
block device was touched while building/testing this; everything here was produced and tested offline.

## Images (`make`, `make check`, `make test`)

| file | what it does |
|---|---|
| `out/fel-at32.sunxi` **(default)** | full handshake: PE4 high, `0x16`,`0x12`,`0x14`,`0x26`, wait for `0x23`, `0x25(01)`, PE4 out/no-pull/high, 30 ms, `0x21(01)`, PE4 low 5 ms, PE4 high |
| `out/fel-at32-no21.sunxi` | same, but stops after `0x25(01)` + PE4 out/no-pull/high (no 30 ms, no `0x21(01)`, no pulse) |
| `out/fel-at32-rec.sunxi` | **no-op recorder**: UART0 RX only, **no TX, PE4 untouched**, listens 3 s and records every frame (the periodic/one-shot `0x23`) |
| `out/fel-at32-pe4.sunxi` | rec + PE4 out/pull-up/high (as stock does before any query), still no TX |
| `out/fel-at32-queries.sunxi` | PE4 + the four queries + `0x23` decision, but **no launch frames** |
| `out/fel-at32-strict.sunxi` | full, but with the stock decision on the boot reason (see below) instead of "launch whatever happens" |
| `out/fel-at32-avs.sunxi` | full, with `delay_ms()` scaled x0.147 (audit §1.5: stock `delay_ms` may be 6.8x shorter than its argument) |

Suggested A/B order: `rec` (what does the AT32 say on its own?) → `no21` → `full` (default) → `avs` if full does not help.
Each image sets its variant number in the results block, so a dump always says which image produced it.

Reason policy (differs from stock on purpose): stock reads the latched `0x23` boot reason once and then (a) `0` →
`0x21(00)` + hang (power off), (b) `0x0108` → `0x21(01)` + USB mode, (c) `0x1998` → launch. **Default images
launch whatever the reason is** (flag `LAUNCH_FORCED` is set when the reason was not `0x1998`) and **never send
`0x21(00)`**; `fel-at32-strict` follows the stock branch (only `0x1998` launches; on `0x0108` it sends just `0x21(01)`;
otherwise nothing).

## Writing the image to the SD card (you run this; I never did)

fel-sdboot is placed at byte offset 8192 (`dd ... bs=1024 seek=8`, header comment in sunxi-tools `fel-sdboot.S`; this is the
BROM boot0 location, sector 16). The new image has the same size (8192 bytes), the same header and the same placement.
Double-check the device name with `lsblk` first (**/dev/sdX is a placeholder**):

```sh
sudo dd if=/home/d1st3f/et15c/sdboot/out/fel-at32.sunxi of=/dev/sdX bs=1024 seek=8 conv=notrunc,fsync
# verify (reads the card back, prints nothing and exits 0 if identical):
sudo dd if=/dev/sdX bs=1024 skip=8 count=8 2>/dev/null | cmp - /home/d1st3f/et15c/sdboot/out/fel-at32.sunxi && echo WRITE_OK
```

Restore the original service image:

```sh
sudo dd if=/home/d1st3f/et15c/fel-sdboot.sunxi of=/dev/sdX bs=1024 seek=8 conv=notrunc,fsync
sudo dd if=/dev/sdX bs=1024 skip=8 count=8 2>/dev/null | cmp - /home/d1st3f/et15c/fel-sdboot.sunxi && echo RESTORE_OK
```

(`/home/d1st3f/et15c/sd-first-1M-backup.bin` is all zeros in its first MiB, i.e. it is the card *before* fel-sdboot
was written; to go back to a blank boot area `dd if=/dev/zero of=/dev/sdX bs=1024 seek=8 count=8 conv=notrunc`.)

## Session procedure and USB timing

1. Insert the card, power on **without** the USB cable (battery/power key as in your normal flow).
2. The image runs from SRAM right after BROM loads it; typical duration **~0.2–0.25 s** (AT32 answers in a few ms;
   dominated by the stock 50 ms reason re-read, 30 ms + 5 ms pulse and a 100 ms listen at the end),
   worst case (AT32 completely silent) **~2.3 s**, hard upper bound **~3.3 s** (3 s soft budget, `BUDGET_MS`).
   The image stays in SRAM only until it jumps to FEL.
3. Then BROM FEL runs and waits for a host. **Observed by the owner:** with fel-sdboot and no cable the BROM does *not*
   stay in FEL, it falls through to the SPI-flash boot chain; plugging USB ~1 s after power-on keeps it in FEL.
   What the F1C100s BROM does exactly without a host and how long it waits is **not documented anywhere in
   sunxi-tools** (`README.FEL.md`: "waits for connections from a host"; `soc_info.c`: the F1C100s SRAM map "is not
   documented at all") and there is no BROM dump here: **the length of the window is unknown (unverified)**.
4. Because our handshake runs *before* the FEL entry, FEL starts later than with fel-sdboot (by the image's run time),
   so **plug the cable at the same time you did with fel-sdboot (≈1 s after power-on)**: relative to the FEL entry
   that is earlier, i.e. safer, never later. Do not plug it much earlier than ~0.5 s: the point of the experiment is
   that the handshake happens as in stock (before USB shows up); if the AT32 sees USB during the handshake the `0x23`
   reason/status byte may differ. The dump records the status byte and reason, so you can see which case you had.
5. If the cable comes too late, FEL falls through to SPI boot and the stock bootloader runs its own handshake
   again: harmless (it is the normal boot), but then the results block in SRAM is gone/irrelevant (no FEL to read it).
6. When `sunxi-fel ver` answers (`AWUSBFEX soc=00001663(F1C100s)`), read the block **before** loading anything else:

```sh
/home/d1st3f/et15c/sdboot/read_result.sh --print-only          # prints the two commands
/home/d1st3f/et15c/sdboot/read_result.sh                       # = sunxi-fel ver ; sunxi-fel read 0xAC00 0x880 result.bin ; decode
/home/d1st3f/et15c/sdboot/read_result.sh --dump result.bin     # decode a saved dump offline (a sample: tests/sample_result_full.bin)
# raw equivalents:
/home/d1st3f/et15c/sunxi-fel ver
/home/d1st3f/et15c/sunxi-fel read 0xAC00 0x880 result.bin
```

   Only `ver` and `read` are used; nothing is written to the device. Keep `result.bin` (the AT32 state persists only
   while power stays on; do not power-cycle between this and your next experiment).

## What to look for in the dump

* `status=DONE`; `ERR_BAUD` means the APB clock BROM left makes 115200 impossible (>3 %), nothing was transmitted; send me the clocks line.
* `regs at entry:` are the real CCU values at our entry (24/12/6 MHz, PLLs off); `regs after our clock raise:` and `clocks:` show APB 100 MHz, divisor 54 (+0.47 %); flags `CLOCKS_RAISED_BY_US`, no `PLL_LOCK_FAILED`, `TIMER_HW` (not `TIMER_SOFTWARE_FALLBACK`).
* `0x23 boot reason`: first value, value before the clear and after the stock 50 ms re-read, frame count and the
  interval min/max. If the AT32 sends `0x23` repeatedly (periodic) until acknowledged, you will see the period here, and
  the `rec` image shows it without any TX. `NO_0x23_SEEN` means the frame came before our UART was up, or never.
* `0x12 status byte`: bit5 = charging. `STOCK_WOULD_SHOW_CHARGE_SCREEN` means stock would have stopped in the charge
  screen (PE4 low) and waited for a Power long-press before launching; this image launches anyway (not replicated).
* queries: `tries`, reply frames (`0x16` → reply cmd `0x06`, `0x12` → `0x02`, `0x14` → `0x04` were observed in `dev/session/res_uid.bin`), timings.
* TX stream (`=> TX stream equals the derived stock sequence ... exactly` for the default image) and PE4 transitions with times.
* After the run: `LAUNCH_SEQUENCE_RUN` + PE4 high. Then run Stage A / the thermal firmware as usual and check
  (a) the sensor is powered, (b) unplugging USB no longer powers the unit off. Compare with `rec`/`no21`.

## Derived stock sequence (every VA machine-checked by `tools/verify_stock.py`, 56 facts)

bl = `analysis/perf/bl.asm`, base 0x80000000. Frames are `AA 55 cmd len data.. sumH sumL`, sum = 16-bit sum of cmd, len and data (bl:0x80000308..0x800003B8).

| step | stock VA | what | bytes / timing |
|---|---|---|---|
| UART0 init | bl:0x80000C70 → 0x80003EF8 | PE0, PE1 func 5 pull 0; CCU 0x01C20068 bit20 set; 0x01C202D0 bit20 clear, `delay_ms(10)`, set; FCR=0x37, MCR=0, 8N1, divisor | 115200; stock IER=3 (IRQ), **ours IER=0 (polled)** |
| PE4 | bl:0x80000CAC..0x80000CCC | `pio_cfg(PE,4,func 1,pull 1)`; `pio_set` (RMW of DATA) | before any query (then LCD init, ≥0.1–0.5 s, **not replicated**; knob `PRE_Q_MS`) |
| 0x16 | bl:0x80000744 → 0x80000444 | `AA 55 16 01 00 00 17`; ≤5 tries; ok = len>0 and u16>0 | reply wait 50 × `delay_ms(2)` (bl:0x800003BC) ≈100 ms |
| 0x12 | bl:0x80000744 → 0x800004A8 | `AA 55 12 01 00 00 13`; ≤5 tries; ok = len>0 and byte>0 | same |
| 0x14 | bl:0x80000D18 → 0x80000500 | `AA 55 14 01 00 00 15`; ≤5 tries; ok = len>0 | same |
| 0x26 | bl:0x80000D20 → 0x80000678 | `AA 55 26 10 01 02 .. 0F 00 00 AE` (payload bl.bin@0x12E9C); **one** try, `delay_ms(10)` then wait | reply not compared |
| battery gate | bl:0x80000A78 | S&0xF ≤ 1: low-battery screen and `0x21(00)` after 10 polls | **not replicated** (flag `LOW_BATTERY` only) |
| charge screen | bl:0x80000AD8 | only if S&0x20: PE4 **low**, wait for Power long press, then `0x21(01)`, 100 ms, PE4 high 5 ms low 5 ms high, launch | **not replicated** (flag only) |
| reason | bl:0x80000D7C..0x80000DB0 | read `0x23` latch; `0` → `0x21(00)`+hang; else clear, `delay_ms(50)`, re-read: `0x108` → USB path (`0x21(01)`), `0x1998` (0x1800+0x198) → launch | stock does not wait for `0x23` at all; **we wait up to `REASON_WAIT_MS`=500 ms for the first one** (extra) |
| launch | bl:0x80000A00 | **`0x25(01)`** = `AA 55 25 01 01 00 27`; `pio_cfg(PE,4,out,pull 0)`; `pio_set`; WDT feed; `delay_ms(30)`; **`0x21(01)`** = `AA 55 21 01 01 00 23`; `pio_clr` PE4; `delay_ms(5)`; `pio_set` PE4 (stays) | PE4 low starts right after the 0x21 bytes are queued (stock does not wait for the shift register) |

Full default TX stream (57 bytes): `AA5516010000 17 | AA5512010000 13 | AA5514010000 15 | AA552610 0102030405060708090A0B0C0D0E0F00 00AE | AA5525010100 27 | AA5521010100 23`.

## Result block (SRAM 0xAC00..0xB47F, 0x880 bytes) and why there

* Chosen: **0xAC00**. sunxi-tools `soc_info.c` says the F1C100s FEL leaves the contiguous window **0x8800..0xB5FF**
  free (thunk at 0xB400, FEL scratch 0x1000, BROM stacks 0x5C00–0x6FFF, IRQ stack 0x1C00, 0x7C00–0x7FFF "something important").
  Stage A: code 0x8800..0xA000, result 0xA000, **stack grows down from 0xAC00** (`fw/stage_a/stage_a.lds`, `start.S`) and "never touches 0xB400";
  `dev/payload` getuid/getfuid use 0x9000/0x8800 code, 0xA000 / 0xA800 results, stack 0xA400..0xAC00. 0xAC00..0xB3FF is used by none of them
  (the block's last 0x80 bytes spill to 0xB400..0xB47F, which only the `spl` command's thunk uses; if you ever run `sunxi-fel spl`, read first).
* **Unverified**: that BROM's SD-boot and FEL entry leave this window alone (they do for fel-sdboot-loaded payloads in 0x8800–0xAC00 per your runs, but nobody
  has read 0xAC00+ across a FEL entry before). The block starts with magic `SDB1`; if it is missing, `sunxi-fel read 0x8800 0x2E00 dump.bin` and look for it.

## FEL entry (verified from source, and the code is byte-identical)

`dev/sunxi-tools/fel-sdboot.S`: "force the device into FEL mode, by jumping directly to the corresponding (N-)BROM entry point":
`mrc p15,0,r0,c1,c0,0; tst r0,#V_BIT(1<<13); moveq lr,#0x00000020 (BROM_ENTRY_LOW); ldrne lr,=0xFFFF0020 (BROM_ENTRY_HIGH); bx lr`.
`README.FEL.md`: "when user code later jumps to a certain Boot-ROM address (typically offset 0x20)". F1C100s = soc 0x1663 in
`soc_info.c`; no separate entry is defined there, fel-sdboot.sunxi is what you already use on this device. Our epilogue is those same five
instructions (checked by `tools/check_image.py`: bytes 0x30.. of the reference occur exactly once; the header 0x00..0x2F is identical to
fel-sdboot.sunxi except the checksum). Before jumping we restore SP and r4–r11 and leave CPSR/SCTLR untouched; the entry SP/LR/CPSR/SCTLR (incl. V bit)
are recorded in the block.

## Image format

eGON.BT0 header from mkimage `sunxi_egon` (same as `fel-sdboot.sunxi`): `b 0x20`, magic, checksum @0x0C, length 0x2000 @0x10, "SPL\x01" @0x14, entry at 0x20 → 0x30
(the 0x24..0x2F words are never executed, see the BROM-corrupts-0x28 note in `fel-sdboot.S`), code linked at 0x0, ≤0x1800 bytes (assert in the linker script), zero padded to 8192.
Checksum = sum of the 32-bit LE words with the stamp 0x5F0A6C39 in the checksum field; `tools/mkegon.py` writes it, `tools/check_image.py` recomputes it independently.

## Tests

`make test` (= `make check` + Unicorn + decoder test), or individually:

```sh
make                                                   # 7 images (toolchain: dev/toolchain)
python3 -I tools/check_image.py --ref /home/d1st3f/et15c/fel-sdboot.sunxi out/*.sunxi
python3 -I tools/verify_stock.py                       # stock facts vs bl.asm
/home/d1st3f/et15c/analysis/perf/venv/bin/python -I tests/emu_sdboot.py   # Unicorn, 25 scenarios
python3 -I tests/test_decode.py
```

The Unicorn harness loads the image into SRAM at 0 as BROM would, enters it in SVC mode (IRQ/FIQ masked), models CCU/PIO/Timer2/WDT/UART0 and a
scripted AT32 (real reply format), traps every SPI0 access, allow-lists every register write, and asserts: exact TX byte stream, PE4 timeline
(30 ms / 5 ms), result decode, return to FEL entry (`0xFFFF0020` for V=1, `0x20` for V=0) with SP/r4–r11/CPSR intact, Timer2 restored, UART0 left
configured at the computed divisor, PE4 high, no `0x21(00)` ever, bounded time with a silent AT32, refusal to transmit at an impossible baud rate.

## Not verified (read this before trusting a negative result)

* **Real hardware behaviour of anything**: the image has never run on the device. All timing numbers above are from the emulator's mock AT32.
* Entry clocks are now known from the device (24/12/6 MHz); the raised state is the FEL-era one (UART divisor 54 worked at it in `res_uid.bin`), but the raise itself (PLL lock times, CPU source switch from SD-boot state) has only been emulated. FEL re-initialises its own clocks on entry anyway.
* Whether BROM's SD boot or FEL entry clobbers 0xAC00..0xB47F (see above); whether the BROM FEL has a no-host timeout and how long.
* Real `delay_ms` scale in stock (audit §1.5): `avs` image exists for that; the default uses nominal ms. If the AVS field is 12 bit, the real stock 5 ms PE4-low pulse is ~0.7 ms: we send 5 ms (a pulse detector presumably accepts both).
* Time between PE4 high and the first query in stock (LCD init, ≥0.1–0.5 s) is not reproduced (`PRE_Q_MS` default 0); AT32-side meaning of 0x25/0x21/PE4 is unknown.
* Reply command of `0x26` is unknown (the mock uses `0x16`); stock does not compare reply commands, neither do we.
* Stock's charge-screen path (PE4 held low until a Power long press), low-battery shutdown and the update-magic check at 0x81F80000 (DRAM) are intentionally not replicated.
* `0x23` is assumed to be repeated by the AT32 (stock only works if it is re-sent within 50 ms after the latch was cleared, or the stock bootloader would not launch); the `rec` image tests exactly that.
