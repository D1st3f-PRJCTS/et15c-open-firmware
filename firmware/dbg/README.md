# ET15C FEL debug monitor

Two small images built from `fw/dbg/` (`make dbg`, also part of `make all`):

| Image | Load / exe | Returns to FEL? | Use |
|---|---|---|---|
| `out/dbg.bin` | `0x80100000` | **yes** | every experiment, driven from the host over USB |
| `out/dbg_lcd.bin` | `0x80600000` | no (like m2) | only the "unplug USB" experiment; results are drawn on the LCD |

Both need Stage A first (DRAM). Neither touches SPI0 (`0x01C05000`), the SPI flash pins (PC),
the DRAM pads (PB), the SD pins (PF), USB-OTG, the interrupt controller, CP15 (no `mcr` at all),
or the vector table. `dbg.bin` also leaves PLLs and clock dividers alone; it only turns on the bus
gate + reset of UART0 (bit 20) and TWI0 (bit 16) when an operation needs them.

Host tool: `fw/dbg/dbg.py`. It only runs `sunxi-fel ver / write / read / exe / readl / writel /
hexdump / fill`, prints every command before running it (`$ /home/d1st3f/et15c/sunxi-fel ...`),
and `--dry-run` prints them without touching the device. Raw parameter blocks and logs of every
run are kept in `fw/dbg/session/` and can be decoded again with `./dbg.py decode FILE...`.

```
DRAM map (after Stage A)
0x80100000  dbg.bin code + bss         (<= 0x8013FFFF)
0x80140000  parameter block            (host writes before each exe; struct dbg_params, dbg.h)
0x80150000  log buffer, 256 KiB        (host reads after exe; header + typed records, dbg.h)
0x80190000  stack (64 KiB, top 0x801A0000)
0x80300000  m2 framebuffers (used by dbg_lcd.bin through fw/src/fb.c)
0x80600000  dbg_lcd.bin                (stack top 0x80700000)
```

Every `exe` runs a list of up to 16 operations from the parameter block, each with a time budget
(default 5 s, hard cap 8 s, because `sunxi-fel` gives up on a USB transfer after 10 s,
`USB_TIMEOUT` in `fel_lib.c`). Every wait in the payload is bounded by Timer2 **and** by an
iteration cap, so a dead timer cannot hang FEL.

---

## 1. Return-to-FEL convention: what was checked, and how

* **How FEL calls us.** `sunxi-fel exe ADDR` sends `AW_FEL_1_EXEC` (`dev/sunxi-tools/fel_lib.c`
  `aw_fel_execute`) and then waits for the status packet, i.e. the BROM calls ADDR as a function
  and answers USB again only after it returns. sunxi-tools' own `readl`/`writel` thunks (same
  file, `aw_fel_readl_n`) are 12 words that clobber r0-r3 and end in `bx lr`: the BROM expects an
  AAPCS call.
* **What the SPL thunk preserves.** `dev/sunxi-tools/thunks/fel-to-spl-thunk.S`, which runs foreign
  code from FEL on every Allwinner SoC including the F1C100s, saves SP, LR and CPSR, masks IRQ+FIQ
  (`orr #0xc0; msr cpsr_c`) while the foreign code runs and restores the CPSR control byte with
  `msr cpsr_c` before `bx lr`. It also refuses to run if SCTLR.C or SCTLR.I is set, and
  `soc_info.c` sets no `icache_fix` for the F1C100s (soc 0x1663): FEL runs with caches off.
* **What `dbg/start.S` does.** `push {r4-r12, lr}` on the BROM stack (40 bytes, exactly like
  `fw/stage_a/start.S`, which already returns to FEL on the device), saves CPSR and SP, masks
  IRQ/FIQ, switches to its own stack in DRAM, zeroes its `.bss` (no `.data` exists, so repeated
  `exe` without re-upload starts from identical state), calls `dbg_main`, restores SP and the
  CPSR control byte, pops, `bx lr`. No CP15 writes. The entry CPSR, SP, LR, SCTLR and MIDR are
  written into the log header, so `./dbg.py ping` shows the real FEL state on the device.
* **What the BROM needs afterwards.** FEL memory per `soc_info.c` (0x1663): scratch 0x1000 (used by
  `readl`/`writel`), SPL thunk 0xB400, IRQ stack 0x1C00-0x1FFF, stack 0x5C00-0x6FFF, 0x7C00-0x7FFF.
  The monitor writes nothing in SRAM except the 40-byte push below the current SP. Timer2 CTRL/INTV
  are saved and restored. UART0/TWI0 gates may be left on (the BROM does not use them).
* **Offline proof.** `tests/emu_dbg.py` calls the image like the BROM would (SVC caller, three
  different entry CPSRs, known r4-r12/SP/LR, SRAM stack at 0x6F00) for every operation and
  scenario and asserts: return to LR; r4-r12, SP and CPSR control byte intact; no SRAM write
  outside the 40-byte push; DRAM written only in log / bss / stack (code and parameter block
  unchanged); no access at all to 0x01C05000-0x01C05FFF, INTC or USB; CCU written only in
  BUS_GATE2/BUS_SOFT_RST2 bits 16/20; TWI0/UART0 never touched while gated or in reset; Timer2
  restored. The image is also scanned: no `mcr`, exactly two `msr cpsr_c`, no SPI0 literal.

Not verifiable offline: the BROM's real CPSR/SCTLR (printed by `ping`); whether keeping IRQs
masked for up to 8 s matters to this BROM's USB stack (the SPL thunk does the same while an SPL
runs, and FEL USB is request/response, so the host is only waiting for the status packet).

## 2. Register semantics used, and where they were checked

| Item | Value used | Checked against |
|---|---|---|
| PIO bank layout | bank n at 0x01C20800 + n*0x24; CFG 4 bit/pin, DATA +0x10, DRV +0x14, PULL +0x1C (1 up, 2 down) | Linux `pinctrl-sunxi.h`; xboot `gpio-f1c100s.c` |
| DATA read | input: pad; output: latch; peripheral function: **undefined** | F1C200s manual Px_DAT (via `fw/AUDIT_TWI.md`) - the decoder prints `n/a` for non-GPIO pins |
| PE11 / PE12 | func 3 = i2c0 SCK / SDA; **PD12 / PD0 func 3 are the other i2c0 pins** | Linux `pinctrl-suniv-f1c100s.c`; `snapshot` warns if PD0/PD12 are ever func 3 |
| PE0 / PE1 | func 5 = uart0 RX / TX | Linux `pinctrl-suniv-f1c100s.c` |
| CCU | 0x068 bit16 i2c0, bit20 uart0 gate; 0x2D0 same bits reset (1 = released) | Linux `ccu-suniv-f1c100s.c` |
| TWI0 registers / CNTR bits | ADDR 0 .. LCR 0x20; INT_EN 7, BUS_EN 6, M_STA 5, M_STP 4, INT_FLAG 3, A_ACK 2 | Linux `i2c-mv64xxx.c` (`mv64xxx_i2c_regs_sun4i`); xboot `i2c-f1c100s.c` |
| INT_FLAG clear | default write 0 (F1C200s manual, stock app, xboot, `twi.c`); option write 1 (Linux `irq_clear_inverted` for the `sun6i-a31-i2c` compatible that `suniv-f1c100s.dtsi` uses) | both selectable: `--iflg w0/w1` |
| CCR | M bits 6:3, N bits 2:0, F = APB / (10 (M+1) 2^N) | Linux `mv64xxx_calc_freq` (`clk_n_base_0`); xboot |
| LCR | bit0 SDA_CTL_EN, 1 SDA_CTL, 2 SCL_CTL_EN, 3 SCL_CTL, 4 SDA_STATE, 5 SCL_STATE | F1C200s manual TWI_LCR (via `fw/AUDIT_TWI.md`) |
| Timer2 | 0x01C20C30/34/38, OSC24M, down-counter | `fw/src/timer.c`; Linux `timer-sun4i.c` layout |
| AT32 frames / stock order | AA 55 cmd len data sumH sumL; stock 0x16/0x12/0x14/0x26(01..0F 00)/0x23/launch | `analysis/hwspec/sec_at32_gpio.md`, `sec_prei2c_audit.md` §1.2 |

The peripheral model in `tests/emu_dbg.py` is **not** hardware truth: it implements the table
above plus electrical scenarios (external pull-ups, floating lines, lines held low, a weak
pull-up, a module that powers up after the AT32 launch sequence, USB plugged/unplugged).

---

## 3. On-device session

Everything from `fw/dbg`. Commands in `code` are what you type; `dbg.py` prints the exact
`sunxi-fel` commands it runs.

```sh
cd /home/d1st3f/et15c/fw && ./tests/run_tests.sh      # offline: must end with ... PASS lines
cd /home/d1st3f/et15c/fw/dbg
./dbg.py --dry-run all | less                         # optional: see every sunxi-fel command
```

**Step 1. FEL check.** Service microSD in, Power on, wait ~1 s, then plug USB-C (RUNBOOK step 1).
`./dbg.py ver` -> `AWUSBFEX soc=00001663(F1C100s)`.

**Step 2. Stage A.** `./dbg.py stage-a` -> fills 0xA000, writes `out/dram_init.bin` to 0x8800,
reads it back, `exe 0x8800`, decodes 0xA000 (`status=1 size=32 MiB ... verify=1`), then a
`writel/readl` DRAM check. Stops if anything is off.

**Step 3. Load the monitor.** `./dbg.py load` -> `write 0x80100000 out/dbg.bin` + read-back
compare (`DBG_READBACK_OK`). Once per power cycle (re-upload only after a rebuild).

**Step 4. Return-convention check.** `./dbg.py ping`, then `$F ver` (or any `dbg.py` command) must
still work. Look at the `entry:` line: SCTLR should show `MMU=0 D$=0 I$=0` (else re-uploading a
*different* build needs a power cycle; the tool warns).

**Step 5. Experiments one by one** (each is one or a few `exe`, a few seconds at most):

| Command | What it does |
|---|---|
| `./dbg.py snapshot` | CCU, all PIO ports (decoded per pin with Linux function names), EINT, TWI0/UART0 if clocked |
| `./dbg.py pins PE11=in,off PE12=in,off PE5=in,off` | make the lines plain GPIO inputs (needed for meaningful timeline samples) |
| `./dbg.py watch --pins PE4,PE5,PE11,PE12 --ms 3000 --as-is` | record every level change for 3 s (pins as they are) |
| `./dbg.py lines` | PE11/PE12/PE5: level with pull off/up/down; PE11/PE12 driven low 50 us then released, first-high time and level at 1..5000 us, with pull off and pull-up. PE5 is **not** driven unless `--drive PE11,PE12,PE5` |
| `./dbg.py twi` | TWI0 init as `twi.c` + STOP at init, LCR loopback (0x0F/0x0D/0x0F/0x07/0x0F/0x0A), probe 0x70 with CNTR/STAT/LCR/CCR before and after each step; `--scan`, `--iflg w1`, `--start single`, `--hz 400000` |
| `./dbg.py bb` | GPIO bit-bang: 9-clock recovery + scan 0x08-0x77; per address ACK, bus-busy (SDA low before START), SCL stuck (stretch timeout), SDA mismatch, line levels after STOP |
| `./dbg.py xfer --engine bb -t W70:BB -t R70:2` | raw transactions (`W<addr>:<bytes>`, `R<addr>:<n>`, `D<ms>`, `U<us>`) |
| `./dbg.py sensor --engine bb` (or `twi`) | module command 74/20 R (ID): `START E0 AA F0 05 36 74 20 01 00 CB FF STOP`, 20 ms, `E0 BB / E1 rd 2` until n >= 4, `E0 CC / E1 rd n`, frame check |
| `./dbg.py at32 --preset query` | read-only 0x16/0x12/0x14, PE4 untouched |
| `./dbg.py at32` (`--preset stock`) | stock bootloader exactly: PE4 out+pull-up=1, 0x16/0x12/0x14 (5 tries x 100 ms, replies logged), 0x26 + `01..0F 00`, wait for 0x23, launch `0x25(01)`, PE4 no pull =1, 30 ms, `0x21(01)` once, PE4=0 5 ms, =1; then PD0=1, PE3 input. Options: `--gap-ms`, `--pulse-us` (bootloader delays may be ~6.8x shorter), `--keep-pe4-pull`, `--zeros26`, `--m2-tail` |
| `./dbg.py at32 --preset m2` | what `fw/src/at32.c` does (64x00 flush, 0x26 zeros, second 0x21(01)) |
| `./dbg.py retry --total-s 60` | hardware-only TWI probe of 0x70 every 500 ms for 60 s (chained exes of 6 s), GPIO levels and LCR at every attempt, stops at the first ACK |
| `./dbg.py delay 2000` | wait inside the monitor while recording line changes |

`0x21(00)` (power off) is never sent by `dbg.bin`.

**Step 6. The full sequence.** `./dbg.py all` (about 40 s): ping; snapshot + make PE11/PE12/PE5
inputs + 1 s change watch; `lines`; `twi` (LCR loopback + probe) + `bb` (recover + scan) + 0.5 s
PE5 watch; **stock AT32 handshake** + 2 s line-change recording; the same observations again;
20 s hardware retry; module ID if anything ACKed; then a **DIAGNOSIS** block. Options:
`--pe5-low` (drive PE5 low before the TWI attempt like the stock app; default: PE5 stays an
input), `--no-at32`, `--retry-s N`, `--settle-ms N`.
`./dbg.py stock` is the short form of `sec_prei2c_audit.md` §5.1 (pins, stock handshake, 60 s
hardware-only retry, ID).

**Step 7. The USB/charging state** (see §6) - in this order:
1. `./dbg.py keylaunch` - USB stays plugged. When it prints `HOLD THE POWER BUTTON NOW`, hold Power
   ~3 s. The monitor waits up to 3 s for the 0x0640/0x0440 key frame, then does the full stock
   handshake + launch and returns; the host continues with a 3 s timeline, a 30 s hardware retry
   and the ID read.
2. `./dbg.py lcd-unplug` - last experiment of the session (does not return). The screen shows
   `UNPLUG USB / or HOLD POWER` with a countdown; unplug the cable. It then runs the stock
   handshake + launch, a 3 s line timeline, up to 40 hardware probes, the ID read and a 1 s PE5
   watch, and shows the result in large text (trigger, AT32 S and boot reason before/after,
   `ACK @ x.xs` or `NO ACK` with the last STAT pair, line levels, PE5 edges, module ID). Hold
   Power 2 s at the end to switch off (sends `0x21(00)` like m2). Read the screen out loud / take
   a photo; nothing else is needed.
3. (`./dbg.py unplug` + `./dbg.py fetch` is the same sequence in `dbg.bin`; its log can only be
   read if FEL comes back after replugging without a power cycle, which is not expected.)

Raw equivalent of one monitor run (what `dbg.py` prints):
```sh
F=/home/d1st3f/et15c/sunxi-fel
$F write 0x80140000 session/<time>_<n>_<name>_params.bin
$F exe 0x80100000
$F read 0x80150000 0x40 session/<...>_log.bin            # header: magic, status, used
$F read 0x80150000 <used> session/<...>_log.bin
./dbg.py decode session/<...>_log.bin
```

---

## 4. Reading the output

Every run starts with `>>> AT32: S=0x.. ... | boot reason ...` when the AT32 was involved, then
`header:` (status OK / BAD_PARAMS / BUDGET_EXCEEDED / TIMER2_DEAD), `entry:` (FEL CPU state), then
one line per record with a millisecond timestamp:

* `TL <tag> PE11=1 PE12=1 PE5=0 PE4=o1 LCR=..` - a timeline sample; `o1` = output driving 1,
  `n/a(i2c0 SCK)` = pin is in a peripheral function, so its DATA bit means nothing.
* `TL change: ...` - a level change seen while waiting (AT32 steps, delays).
* `PE11 static (as GPIO input): pull-off=a pull-up=b pull-down=c -> <interpretation>`.
* `PE11 rise, no pull, held low 50 us (read 0 while driven): first '1' after X us` and
  `level vs time: 1us=.. 2us=.. ...`.
* `TWI <step> CNTR STAT(name) LCR=..(SCL= SDA=) CCR wait` - one line per TWI step;
  `TWI LCR wrote 0x0D -> read LCR=2d(SCL=1 SDA=0)` - loopback.
* `TWI W 0x70 n=0: ADDR_NACK ... hw START=08 addr=20` - a transfer; statuses in `XS_NAMES`.
* `bit-bang scan` - addresses grouped by result.
* `watch` - per pin: rises, falls, min/max high/low time.
* `AT32 <- ...` sent, `AT32 -> n bytes @t..t: ..` received (every byte, timestamped), `AT32 frame OK:
  cmd 0x02 (status) ... S&0x20=1`.
* `UNPLUG SUMMARY` - see §6.

## 5. Which result points where

| Observation (as GPIO inputs unless noted) | Meaning |
|---|---|
| PE11/PE12 static `1/1/1`, rise with pull off < ~5 us | real external pull-ups on a powered rail - bus wiring is fine |
| `1/1/0` | weak external pull-up (or leakage); marginal |
| `0/1/0`, never rises with pull off | **no external pull-up**: module-side pull-ups are unpowered, or missing - points to *module unpowered* |
| `0/0/0` | something **holds the line low**: an unpowered device clamping, a stuck slave, or a short |
| `read 1 while driven` | the SoC is not driving the pad: pin-mux / pad problem |
| LCR loopback: released `SCL=1 SDA=1`, SDA forced low -> `SDA=0 SCL=1`, SCL forced low -> `SCL=0` | TWI0 drives and senses PE11/PE12: **pin mux and pads are fine** |
| LCR loopback released `0/0` while GPIO samples read `1/1` | TWI0 input not connected to PE11/PE12: **pin-mux bug** (check the snapshot for a PD0/PD12 func 3 warning) |
| TWI `START result ... STAT=f8 TIMEOUT` / `START_FAIL(M_STA stuck)` with LCR `0/0` | block sees a busy bus: lines are low (see the GPIO samples taken just before) |
| TWI `START=08 addr=20` (NACK) | bus works, nobody at 0x70: module unpowered, in reset or still booting |
| TWI `addr=18` (ACK), then `sensor` returns a valid frame | **module alive** |
| bit-bang `BUS_BUSY` on every address | SDA held low before any START: the old "ACK from every address" was this |
| bit-bang `SCL_STUCK_LOW` | SCL held low (endless clock stretching or a clamp) |
| bit-bang `SDA_MISMATCH` | someone else drives SDA while we release it |
| bit-bang all `ADDR_NACK`, lines high after STOP | clean idle bus, module not answering |
| PE5 `rises/falls > 0` | module frame sync running = module powered and streaming |
| `>>> AT32: ... USB/CHARGING (S&0x20)=1`, boot reason `0x0108` | AT32 is in USB/charging mode. Stock shows the charging screen and does not launch the app in this state - the module is probably **unpowered**. Do §3 step 7 |
| `--iflg w1` works where `w0` does not (or vice versa) | INT_FLAG convention of this silicon - feed back into `fw/src/twi.c` |

The DIAGNOSIS block at the end of `all`, `stock`, `keylaunch` and `fetch` applies these rules
automatically.

## 6. The USB / charging state (`OP_UNPLUG`)

Running the stock bootloader over FEL with USB plugged ends in the charging screen and, after a
long Power press, in USB/update mode: the AT32 reports charging (S & 0x20) and boot reason
0x0108. Stock only launches the app (and only then does the thermal module start) after
boot reason 0x1998. `OP_UNPLUG` (`dbg_unplug.c`) therefore:

1. reads S (0x12) and listens for 0x23;
2. waits (default 120 s) for a trigger, polling 0x12 every 500 ms and logging every frame:
   S & 0x20 cleared (USB unplugged), or - with the key option - Power held;
3. drives PE4 high (pull-up), repeats 0x16/0x12/0x14/0x26, waits for 0x23, runs the stock launch,
   then PD0=1 / PE3 input;
4. samples PE11/PE12/PE5 as GPIO inputs every 100 ms for 3 s (plus every change);
5. probes 0x70 with hardware TWI only, every 500 ms, up to 40 times;
6. on ACK reads the module ID (74/20 R) itself;
7. counts PE5 edges for 1 s;
8. writes `R_UNPLUG` (trigger, S and reason before/after, launch time, ACK time after launch,
   attempts and last STAT pair, line levels, PE5 edges, ID).

`keylaunch` stops after step 3 so the exe returns inside the USB timeout; the host does 4-6.
`lcd-unplug` runs everything in `dbg_lcd.bin` and draws each phase on the LCD.

Interpretation: ACK after the unplug/key launch but never with USB plugged -> the AT32 USB/charging
state gates the module (our firmware must replicate the stock decision on S & 0x20 / reason).
Still no ACK with S & 0x20 = 0 and reason 0x1998, lines floating -> hardware: check module VCC and
the I2C pull-up voltage on the connector with a meter.

## 7. Files

| File | |
|---|---|
| `dbg.h` | memory map, parameter block, log header, op and record ids (shared with `dbg.py`) |
| `mon.h` | internal helpers, register addresses with references |
| `start.S`, `dbg.lds` | FEL entry / return, link map |
| `dbg_main.c` | entry, Timer2 time base, log, pins, clocks, snapshot, op dispatch |
| `dbg_at32.c` | `OP_AT32` and the AT32 link used by `OP_UNPLUG` |
| `dbg_pins.c` | line timeline, `OP_LINES`, `OP_WATCH`, `OP_PINSET` |
| `dbg_i2c.c` | `OP_TWI`, `OP_TWI_RETRY`, `OP_BB`, transaction scripts, in-payload sensor ID |
| `dbg_unplug.c` | `OP_UNPLUG` |
| `start_lcd.S`, `dbg_lcd.lds`, `dbg_lcd.c` | standalone LCD build (reuses `fw/src/lcd.c fb.c font.c gpio.c clk.c`) |
| `dbg.py` | host tool |
| `../tests/emu_dbg.py` | offline tests (Unicorn), run by `../tests/run_tests.sh` |

Operation arguments are documented at the top of each op's function in the C files; `dbg.py`
has one encoder per op (`at32_args`, `lines_op`, `twi_pinarg`, `unplug_args`, ...).
