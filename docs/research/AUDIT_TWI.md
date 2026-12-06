# AUDIT_TWI — thermal module I²C (TWI0, PE11/PE12) on ET15C, build c02494a

Read-only audit. No source edited, no device/USB touched. All diffs below are *proposals*.

Legend for every claim:
- **[REF]** confirmed by an authoritative reference (URL in §9)
- **[STOCK]** confirmed against the stock firmware disassembly in `analysis/hwspec/app.asm` (it runs on this very hardware and works)
- **[CODE]** read directly from our source
- **[INF]** my inference — not proven by any document or measurement

---

## 0. TL;DR

1. **The register-level TWI driver is correct and is a near-copy of stock.** Offsets, CNTR bits, STAT codes, CCR formula/field positions, CCU gate/reset bit 16, PE11/PE12 = func 3, the "write 0 to clear INT_FLAG" pattern: all match the F1C200s manual (same IP as F1C100s), XBOOT and the stock `app.asm`. I found **no register-address / bit-definition bug** that explains the failure. (Details §2.)
2. **`LCR = 0x0A` is not a software-driven state.** It is exactly the reset value `0x3A` with the two *read-only line-state bits* (5 = SCL_STATE, 4 = SDA_STATE) at 0. The manual-control enables (bits 2, 0) are 0 and nothing in our code ever writes `TWI_LCR`. So the block **sees both lines low** — and that is not an artefact of a manual-drive bit. [REF][CODE]
3. **The bit-bang phase carries almost no new information, and `R:1/0000` is mis-read.** `resp_last_len` is only assigned after a *successful* `twi0_read` (sensor.c:70). `0000` is its initial value, not "the module returned zero". And "all addresses ACK" is simply "SDA reads 0 at every ACK clock", i.e. the same stuck-low condition. The only real datum from that phase is: **with PE11/PE12 as GPIO *inputs* (all SoC output drivers off) the lines still read low.** [CODE]
4. **Evidence favours "something outside the SoC pad is holding both lines low from some point after the first 1/1 sample"** (module power/reset/boot state, PE5 side-effect, or a slave hung mid-byte) over a software bug. But two facts say the lines are **not statically clamped**: they read 1/1 at the start of `sensor_init` (with pull-up *and* without), and an earlier build ended with `STAT=0x08`, which can only happen if the block actually emitted a START (⇒ both lines were seen high at that moment). So the condition is **time- or action-dependent**, and the current instrumentation (single samples) cannot tell which. A time-resolved line log + one scope probe will decide it (§7, E1/E2/E6).
5. **Real bugs found (secondary, will not fix the root cause but make every diagnosis unreliable):**
   - After a `twi_start` timeout we never reset the block. `M_STA` is "cleared automatically after a START was sent; writing 0 has no effect" [REF], so the START request stays *pending* and fires later whenever the bus frees (this is almost certainly the old `T:1/08`). Needs `TWI_SRST`.
   - Bit-bang never checks that the bus is free before `bb_start`, never propagates SCL-stretch timeout, so a stuck bus yields **false ACKs for every address** instead of an error.
   - `pio_set/pio_clr` do read-modify-write of the whole port DATA register; on input/function pins the read value is pad state / "undefined" [REF] and gets written into their output latches. Harmless today (every pin is `clr`-ed before it becomes an output) but it is a latent trap.
6. **PE5-as-output-low is the same as stock [STOCK]**, so it is unlikely to be the *difference* vs. stock, but it is an unverified assumption about a pin that RE says is a module *output*. It is cheap to A/B (E4).

---

## 1. What the HUD fields literally mean

`T:20/F8 L:0A P:11/110 R:1/0000` and `I:8 D:0 E5:0 AT:36 S:08,09` (main.c:172-235, fields set in sensor.c).

| Field | Source | Value | Literal meaning |
|---|---|---|---|
| `T:20` | `twi_start` step 20 (twi.c:158) | 20 | After `CNTR \|= STA`, the **STA bit never self-cleared** within 500 000 reads, i.e. **the START condition was never generated** |
| `/F8` | `TWI_STAT` at that time | 0xF8 | "no relevant state / INT_FLAG=0" — block idle, nothing happened [REF: F1C200s §7.2.7.5] |
| `L:0A` | `rd(TWI_LCR)` right after `twi0_init` (sensor.c:218) | 0x0A | bit5 SCL_STATE=0, bit4 SDA_STATE=0, bit3 SCL_CTL=1, bit1 SDA_CTL=1, bits 2/0 (CTL_EN)=0. Reset value is 0x3A ⇒ only the two state bits differ [REF] |
| `P:11/110` | scl_in, sda_in / scl_nopull, sda_nopull, pe5_in | 1,1 / 1,1,0 | GPIO-input samples, taken **before** PE5 is driven and **before** TWI is initialised |
| `R:1/0000` | `resp_diag` / `resp_last_len` | 1 / 0 | `resp_diag` = diag of the **last** `sensor_resp` iteration of the **last** probe: `twi0_bus_idle()` failed. `resp_last_len` is **never written unless a read succeeded** ⇒ 0 means "no read ever completed", not "module answered 0" [CODE] |
| `I:8` | `init_errs` | 8 | 4 probes in HW + 4 in BB, each failed once |
| `S:08,09` | `i2c_found[]` | 0x08,0x09 | list is capped at 4 (sensor.c:259) and the scan walks 0x08..0x77 in order ⇒ the first four addresses ACKed; consistent with "every address ACKs" but also with *only* those four (never checked) |
| `E5:0` | PE5 EINT count | 0 | no frame-sync edges (module not streaming / not powered / not configured) |

LCR layout [REF F1C200s manual §7.2.7.9, p.280; same layout in H616 manual §9.1.6.9 as secondary]:

```
bit5 SCL_STATE (R)   bit4 SDA_STATE (R)   -- current line level seen by the block
bit3 SCL_CTL  (R/W, reset 1)  level driven when SCL_CTL_EN=1
bit2 SCL_CTL_EN (R/W, reset 0) 1 = manual drive of SCL from bit3
bit1 SDA_CTL  (R/W, reset 1)
bit0 SDA_CTL_EN (R/W, reset 0)
reset = 0x3A
```
Our code never writes LCR (`grep TWI_LCR`: only `rd` in sensor.c:218). So **nothing in our init can leave the manual-control bits driving the lines low.** [CODE][REF]

---

## 2. Register / bit audit

| Item | Our code | Reference | Verdict |
|---|---|---|---|
| TWI0 base | `0x01C27000` | dtsi `i2c@1c27000` [R4]; F1C200s manual §7.2.6 | OK [REF] |
| TWI offsets ADDR 0, XADDR 4, DATA 8, CNTR 0xC, STAT 0x10, CCR 0x14, SRST 0x18, EFR 0x1C, LCR 0x20 | soc.h:89-97 | XBOOT enum [R7]; mv64xxx `regs_sun4i` [R3]; manual reg list | OK [REF] |
| CNTR bits ACK=2, INT=3, STP=4, STA=5, EN=6 (INTEN=7 unused) | twi.c:7-11 | manual CNTR table; mv64xxx defs [R3] | OK [REF] |
| INT_FLAG clear semantics | `rd & ~INT` (write 0) | **F1C200s manual: INT_FLAG is R/W; "SCL is stretched until '0' is written to INT_FLAG"** [R1]. XBOOT-on-F1C100s writes 0 [R7]. **Stock does `CNTR &= ~8`** (app.asm 0x8009FB5C, 0x8009FD18…) [STOCK]. | **OK for F1C100s/F1C200s.** Caveat: mainline Linux and U-Boot treat every `sun6i-a31`-compatible/`SUNXI_GEN_SUN6I` part (suniv included) as **write-1-to-clear** [R3 `irq_clear_inverted`, R8 `MVTWSI_CONTROL_CLEAR_IFLG`]; H616 manual says W1C [R9]. Linux's pattern (write command with IFLG=0 *then* write IFLG=1) works under either semantic, which is why it is not contradicted by working Linux on suniv. Do **not** switch our driver to W1C — stock and the F1C200s manual say write-0. |
| STA clear / "bus free" | wait STA self-clear | manual: "transmit a START **when the bus is free** … M_STA cleared automatically after START sent; writing 0 has no effect" [R1] | Logic OK. **STA not clearing ⇒ the block believes the bus is busy** (or its sampling/baud clock is dead). Consistent with LCR=0x0A. [REF + INF] |
| CNTR RMW can retrigger STA/STP? | `rd \| STA`, then `rd & ~INT` | STA/STP are self-clearing, "0 has no effect" [R1] | Writing back a still-set STA/STP just re-requests the same action; benign. One race: between the two writes in `twi_start`, INT can set (START done) and the second RMW then clears it before we look → we would wait for an INT that already happened. At 408 MHz CPU vs ≥2.5 µs START at 400 kHz this is practically won, and stock/XBOOT-style code has the same shape, but a **single combined write** (as XBOOT/U-Boot do) removes it. [INF] |
| STAT codes 0x08/0x10/0x18/0x28/0x40/0x50/0x58/0xF8 | twi.c | manual STAT table; mv64xxx [R3] | OK [REF] |
| CCR: `CLK_M` = bits [6:3], `CLK_N` = bits [2:0]; `F = Fin / (2^N · (M+1) · 10)` | twi.c:210-227 | F1C200s manual §7.2.7.6 "Foscl = Fin/(2^CLK_N·(CLK_M+1)·10)" [R1]; XBOOT [R7]; stock 0x80086928: `r1 = N&7 \| (M&0xF)<<3` [STOCK] | OK. At APB 102 MHz the search yields M=12, N=1 → 392 kHz (≤400 kHz). No CLK_DUTY bit on F1C (bit 7 absent in F1C200s CCR table; H616 has it). [REF] |
| EFR | `0` | manual: DBN field, 0 = no extra bytes | OK |
| SRST | write 1, wait for self-clear | manual: "write 1, cleared when done" [R1] | OK. (Stock writes 1 without waiting, XBOOT writes 1 then 0.) |
| Clock gate | `CCU+0x68` bit 16 | Linux `bus_i2c0_clk {0x068, BIT(16)}` [R5]; manual BUS_CLK_GATING_REG2 bit16 TWI0_GATING [R1]; stock 0x800867EC [STOCK] | OK [REF] |
| Reset | `CCU+0x2D0` bit 16, 1 = de-assert | Linux `RST_BUS_I2C0 {0x2d0, BIT(16)}` [R5]; manual BUS_SOFT_RST_REG2 bit16 TWI0_RST "0 assert, 1 de-assert" [R1]; stock sets it with a plain OR [STOCK] | OK. Our extra assert-then-deassert is harmless. TWI is clocked from **APB** (`bus-i2c0` parent `apb`) [R5]; APB divider table {2,2,4,8} at 0x54[9:8] [R5] = clk.c [REF]. |
| Stock init order | gate, reset, delay, **CNTR \|= 0x40, SRST \|= 1**, CCR | app.asm 0x800867EC–0x80086940 | Ours is a superset (re-writes EN after SRST). [STOCK] |
| Pin function | PE11 = func 3 `i2c0 SCK`, PE12 = func 3 `i2c0 SDA` | Linux pinctrl-suniv lines `PIN(E,11)`, `PIN(E,12)` [R2]; manual PE_CFG1 [R1] | OK [REF] |
| **Other TWI0 pin group** | – | **PD0 func 3 = TWI0_SDA, PD12 func 3 = TWI0_SCK** [R2][R1]; dtsi `i2c0_pd_pins` [R4]. TWI1/TWI2 are on other pins. | Two groups exist. The manuals do **not** say how the block resolves two simultaneously-selected groups or what it sees from the unselected one (**not documented — cannot be decided from references**). In our firmware PD12 is a GPIO **output high** (lcd.c: skipped in the func-2 loop, `pio_set(PIN_SPI_CS)`), PD0 is never touched (reset state). Neither is func 3, so by ordinary pinmux behaviour they do not contribute. [CODE][INF] |
| PIO layout | cfg 4-bit fields @ +0x00.., DATA +0x10, DRV +0x14, PULL +0x1C, stride 0x24, port E = +0x90 | Linux `pinctrl-sunxi.h`: `BANK_MEM_SIZE 0x24, DATA_REGS_OFFSET 0x10, DLEVEL_REGS_OFFSET 0x14, PULL_REGS_OFFSET 0x1c`, 2-bit fields [R6]; stock `gpio_cfg(0x01C20890,…)` [STOCK] | OK [REF]. CFG fields are 4 bits wide with 3 significant bits; masking with 0xF is fine. Pull: 1 = up, 2 = down [R6/stock]. |
| Reading DATA | `pio_get` = DATA bit | manual PE_DAT: *input → pin state; output → "the read bit value is the value set up by software"; **functional pin → undefined value read*** [R1] | `pio_get` is valid **only** for GPIO input/output pins. Never use it to observe a pin that is in func 3 — it is undefined. (We don't.) |
| `pio_set/pio_clr` RMW on DATA | `wr(a, rd(a) \| bit)` | same manual text | **Can corrupt other pins' latches:** every non-output PE pin (PE0/1 UART func 5, PE7–10 SPI func 4, PE11/12 when input) has its latch overwritten with pad-level/undefined. Visible only when such a pin is later switched to output **without** writing its latch first. PE4/PE5 (outputs) read back their latch → safe. In the bit-bang every `*_lo()` does `pio_clr` **before** `pio_cfg(...,1)` → safe. [CODE][REF] |
| PE EINT block | PE base 0x01C20A20, CTL +0x10, STA +0x14, DEB +0x18, CFG0 4 bits/pin, PE5 func 6 | Linux: PE is irq bank 1, func 6 `SUNXI_FUNCTION_IRQ_BANK(0x6,1,5)` [R2]; dtsi pio irqs 38/39/40 = PD/PE/PF ⇒ IRQ 39 [R4]; EINT bank stride 0x20 from 0x200 (inference from sunxi layout) | OK [REF/INF] |
| Timer for `udelay` | TMR2 @ +0x30/0x34/0x38, bit2 = OSC24M | sun4i timer layout (ctl 0x10+0x10n, intv +4, cur +8, src bits[3:2]=01 → 24 MHz); you report it works | OK [INF] |
| MMU for MMIO | `SEC_NCNB` for everything outside 0x80000000–0x81FFFFFF | mmu.c | Strongly-ordered, uncached — polling loops cannot read stale cache. OK [CODE] |

**Conclusion of §2:** nothing in soc.h/twi.c/gpio.c/clk.c/timer.c is wrong at the register level. The failure is in *what the block sees on the pads*, not in how we program it.

---

## 3. What the stock firmware does that we do not (and vice-versa)

| | Stock `IR_CMD_Thread` | Ours |
|---|---|---|
| TWI0 init | gate, reset, 1 ms delay, `CNTR\|=0x40`, `SRST\|=1`, CCR | same (+ extra reset pulse, re-write EN) |
| First I²C access | **after 1000 ms**, status check `STAT==0xF8` | after ~1.5 s, same checks |
| START | `CNTR\|=0x20; CNTR&=~8; wait STA clear; wait INT` (app.asm 0x8009FB44) | identical sequence |
| STOP | `CNTR\|=0x10; &=~8; wait STP clear` | identical |
| PE5 | `gpio_cfg(PE,5,func1,pull0)` in `Device_Thread` (app.asm 0x800859B4–0x800859C4) → output, latch = reset value 0 → **driven low**, until EINT setup after module init | same (explicit `pio_clr`+output) |
| CPU/AHB/APB | 600/300/150 MHz [notes] | 408/204/102 MHz — only affects CCR, which we recompute |
| Module power/reset | "not found in app" [notes sec_sensor §1.2] | – |
| AT32 power sequence | done by the **stock bootloader**: `0x25(01)`, PE4, 30 ms, `0x21(01)`, PE4 pulse, depending on AT32's `0x23` boot-reason code (0x1998 → normal start; charging screen if `S&0x20`) [notes sec_at32_gpio §4] | replicated *unconditionally* in `at32_init` (at32.c:229-255); we ignore AT32's reply/boot reason/charge flag |

So the software-visible difference to stock is **only** the environment that stock's boot0+bootloader created before the app: clocks (replicated), DRAM (replicated), **and the AT32 power/handshake state**. Whether the AT32 gates the thermal module's power (or reset) on that handshake or on USB/charge state **cannot be determined from the code** — the RE notes explicitly list it as unknown ("whether the AT32 has a power timeout … cannot be determined statically").

Important context: the device is necessarily **USB-connected** during a FEL session. The stock bootloader has a distinct *charging* path (`S&0x20`) in which the app is not started until a long key press. [INF] If the AT32 only powers the module in "normal run" mode, a USB-powered FEL run may leave it off. This is testable by unplugging USB after the payload is running (E5).

---

## 4. Bit-bang audit (twi.c:19-139, 249-375)

Correct as written: START/STOP sequencing, MSB-first, ACK sampled after SCL rise, `bb_*_hi` = input + pull-up (open-drain emulation), `bb_*_lo` = latch 0 *then* output, 9-clock recovery + STOP. Pull-up field indexing and CFG shifts are right (pin 11: CFG1 sh 12; pin 12: CFG1 sh 16; PUL0 sh 22/24). [CODE]

Defects:

1. **No bus-free check before START** (`bb_start`). With SDA stuck low every `bb_write_byte` samples 0 at the ACK clock ⇒ *every address ACKs*, every status looks successful, and `twi0_probe` is meaningless. This is a **diagnostic bug, not the root cause**: it converts "bus stuck" into "everything ACKs". [CODE]
2. **`bb_scl_hi` swallows a stuck-low SCL** (200×2 µs = 400 µs, then silently continues). With SCL held low externally the "clocks" do nothing and all samples happen at a static level. Must return an error. [CODE]
3. `twi0_bus_idle` in BB mode only samples once; fine, but when it fails the caller just `continue`s 75×20 ms — the 1.5 s of retries add no information.
4. Output latch / RMW (see §2): no bug today. Residual hazard noted.
5. **Not bugs** (checked): switching input↔output leaves the latch at 0 because `pio_clr` precedes `pio_cfg(1)`; `bb_stop` ends with SDA released; `bb_read_byte` ends with SCL low then SDA released, and every caller reaches `bb_stop`; probe/write error paths all call `bb_stop`. There is **no path in which our software leaves PE11/PE12 as output-low after returning**. Therefore "lines read low while configured as *inputs*" cannot be explained by our own drivers. [CODE]

False-ACK / zero-read / not-idle therefore all collapse to one physical statement: **PE11 and PE12 read low while the SoC is not driving them.** (§6)

---

## 5. PE5 as output-low before talking to the module

- Stock does the same (output, latch 0) [STOCK], so it is not *the* difference to stock.
- RE says PE5 is the module's **frame-sync/data-ready output** (rising edge → EINT) [notes]. Driving it low push-pull while the module may drive it high is a contention: bounded by the module's driver (typically a few mA–tens of mA) and only while the module is actually streaming. Before configuration the module is probably quiet (reads 0 as input now). Risk to hardware: **low but not zero**; risk of confusing the module: unknown (if PE5 is also a sync-*input* or a boot-strap on the module, holding it low could matter). Nobody has verified PE5's direction at the module.
- Because `P:…0` shows PE5 reads **0** as input with no pull, the module either holds it low or it is pulled low on the board / module is unpowered. That also argues the pin is quiet, so holding it low is benign *in that state*.
- Cheap A/B: leave PE5 as a plain input (no output drive) during I²C (E4). Costs nothing.

---

## 6. Scenarios per observation

Legend: **SW** = our software, **HW** = board/module state. "Favoured?" is my judgement of how well it fits *all* the evidence, not just that one observation.

### Obs. 1 — `LCR=0x0A` (block sees SCL=0, SDA=0) while GPIO read 1/1 **earlier**; `STA` never clears, STAT=F8

| # | Scenario | Type | Fits? |
|---|---|---|---|
| 1a | Lines were pulled low **between the 1/1 sample and the LCR read** (≈ a few ms apart in code: PE5→output-low, CCU gate/reset, pads→func 3). Culprits: module powering up/booting (AT32 `0x21(01)` was sent only ~100 ms earlier), module reacting to PE5 low, module in reset with low-impedance I/O, slave hung mid-byte. | HW | **Yes — strongest.** It also explains why GPIO-input reads *later* (bit-bang phase) are low. |
| 1b | Block itself drives pads low in func 3 (e.g. stuck open-drain output) | SW/silicon | **Weak.** After we switch pads back to GPIO the lines were *still* low (Obs. 3), so something other than the block holds them. |
| 1c | LCR state bits are artefacts (sampler not clocked, so bits read 0) | SW | **Weak.** CCR/EN were written ≥ 100 µs before the read (CCR search loop), the clock gate is on (registers read back), and Obs. 3 is independent confirmation that lines are really low. |
| 1d | Input to the block comes from the *other* group (PD0/PD12) or is gated | HW/SW | **Cannot be decided from refs** (routing between PD and PE groups is undocumented). Implausible a priori because neither PD pin is func 3 and stock has the same mapping. Cheap check: E2 (LCR manual-control self-test) + dump `PD_CFG0/1`. |
| 1e | Block wrongly believes "bus busy" from a *pending STA from a previous aborted attempt* | SW | Explains `T:20` repeating, **not** the LCR=0 itself (LCR is a raw line sample) — so at most secondary. |

### Obs. 2 — bit-bang scan: every address ACKs; `resp_last_len`=0

| # | Scenario | Type | Fits? |
|---|---|---|---|
| 2a | SDA physically low at every 9th clock (bus stuck or SDA clamped low) ⇒ false ACK. Zero length is *not* evidence of a read, the read never ran. | HW | **Yes** (same root cause as Obs. 1/3). |
| 2b | A *real* slave ACKs everything / a hung slave drives SDA low continuously | HW | Same observable; **indistinguishable without a scope or a bus-free pre-check.** |
| 2c | Our bit-bang drives SDA low itself (latch/direction bug) | SW | **Not supported by code review** (§4.5). Falsifiable with the pre-check in §7/E3: if the bus is free before `bb_start`, the ACK results become meaningful. |
| 2d | DATA read returns wrong bit (offset/semantics) | SW | **Excluded:** same `pio_get` returned 1/1 at start; layout confirmed [R6][R1]. |

### Obs. 3 — `resp_diag=1`: `twi0_bus_idle()` (both lines high) fails, repeatedly, **after** switching to GPIO

| # | Scenario | Type | Fits? |
|---|---|---|---|
| 3a | Lines held low by something external (module, clamp, hung slave) | HW | **Yes.** |
| 3b | Module unpowered and pull-ups go to the module rail (so lines sink to 0 once the internal pull-up can't compete) | HW | Possible, but then the **initial 1/1 with pull disabled** contradicts a static state unless the rail state changed after sampling (e.g. AT32 switched something at the `0x21` command). |
| 3c | Pins still output-low from our own `bb_*_lo` | SW | **Excluded by code review** (every path ends released). Falsifiable: log `PE_CFG1` nibbles for pins 11/12 at the end of the scan. |
| 3d | Missing external pull-ups and internal pull-up too weak vs. leakage | HW | **Contradicted:** with pull disabled it read 1/1 at start. |

### Which does the evidence favour?
**HW state (a time- or action-dependent external low on both lines), not a software bug.** Reasoning: (i) the register driver matches stock/XBOOT/manual; (ii) the "low" reading survives removal of every SoC driver (Obs. 3), and a software explanation must make *our* pad drivers hold a level after we disabled them — code review finds no such path; (iii) the lines **did** read high at least twice (initial sample; the earlier build's `STAT=0x08`).

### What cannot be decided from code alone
- *When* the lines go low and whether they ever recover (single samples only).
- Whether it is the **module** (powered? in reset? booting? hung) or the **board** (clamp, missing rail) — needs a scope/logic analyser on PE11/PE12 or at least a multimeter on the module's VCC.
- Whether the AT32 (UART link works) gates module power on its handshake/USB-charging state.
- How the TWI0 input mux treats PD0/PD12 vs PE11/PE12.
- Whether PE5 is purely a module output, and the module's reset/enable pin(s), if any (stock RE found none).
- Whether F1C100s INT_FLAG is W0C (manual F1C200s + stock + XBOOT: yes; U-Boot/Linux generic: W1C-compatible pattern). We use W0C like stock; it is not the failing step anyway (the failure is *before* the first INT).

---

## 7. Prioritised fixes / experiments

Order = information gained per effort, safest first. Nothing here is applied.

### E1 (diagnostic, zero risk): time-resolved line log — **do this first**
Replace the single-shot samples by a log of PE11/PE12/PE5 (as **GPIO inputs**) at fixed points and for the first seconds. Decides 1a vs. others and shows whether the lines ever return high.

```diff
--- a/src/sensor.c
+++ b/src/sensor.c
@@
+static uint8_t line_log[40];           /* bit0=SCL bit1=SDA bit2=PE5 */
+static void log_lines(uint32_t i)
+{
+	if (i < sizeof(line_log))
+		line_log[i] = (uint8_t)(pio_get(PORT_E, 11u) | (pio_get(PORT_E, 12u) << 1) |
+		                        (pio_get(PORT_E, 5u) << 2));
+}
@@ void sensor_init(void)
 	pio_pull(PORT_E, 12u, 1u);
 	mdelay(1u);
 	sst.scl_in = ...
 	sst.sda_in = ...
+	log_lines(0);                       /* before PE5 drive / TWI */
+	for (i = 1; i < 20; i++) { mdelay(100u); log_lines(i); }   /* 2 s of line history, pins still GPIO inputs */
 
-	/* Match stock Device_Thread: hold PE5 low ... */
-	pio_clr(PORT_E, 5u);
-	pio_cfg(PORT_E, 5u, 1u);
+	pio_clr(PORT_E, 5u);
+	pio_cfg(PORT_E, 5u, 1u);
+	mdelay(1u); log_lines(20);          /* right after PE5 low */
+	mdelay(100u); log_lines(21);
```
and add a `line_log` copy into `struct sensor_state` + two HUD lines (3 bits/sample, hex). If samples 1–19 are already 0 ⇒ the lines go low on their own (module/AT32 timeline, *not* our action). If they change exactly at 20/21 ⇒ PE5. If they stay 1 until the TWI init ⇒ TWI/func-3 related (E2).

### E2 (diagnostic, low risk): LCR manual-control loopback — tests pad↔block path without any transfer
After `twi0_init`, with pads in func 3:

```c
/* 0x0F: SCL_CTL_EN=1 SCL_CTL=1 SDA_CTL_EN=1 SDA_CTL=1  => block forces both lines released */
wr(TWI_LCR, 0x0Fu); udelay(50u); sst.lcr_rel = (uint8_t)rd(TWI_LCR);   /* expect 0x3F if bus free */
/* pull SDA low through the block (SCL stays high) */
wr(TWI_LCR, 0x0Du); udelay(50u); sst.lcr_sdalo = (uint8_t)rd(TWI_LCR); /* expect SDA_STATE=0 => 0x2D */
wr(TWI_LCR, 0x0Fu); udelay(50u);
wr(TWI_LCR, 0x0Au);                  /* back to reset-like state, manual control off */
```
(bit meanings [R1 §7.2.7.9]). Interpretation: `lcr_rel` still 0x0A/0x0x with state bits 0 ⇒ the pads are low *externally* (or input path dead); `lcr_rel==0x3F` ⇒ the block itself was the thing holding them low. `lcr_sdalo` having SDA_STATE=0 and SCL_STATE=1 proves the pad **drive** and **sense** paths work and also tells you SCL is not externally clamped. Note this emits a START-like edge on SDA while SCL is high — harmless for a slave that is merely idle.

### E3 (fix, low risk): make the bit-bang honest (bus-free check, stretch timeout, no false ACKs)
```diff
--- a/src/twi.c
+++ b/src/twi.c
-static void bb_scl_hi(void)
+static int bb_scl_hi(void)          /* returns 0 on success, -1 if SCL held low > ~2 ms */
 {
-	uint32_t n = 200u;
+	uint32_t n = 1000u;
 	pio_cfg(PORT_E, BB_SCL_PIN, 0u);
 	pio_pull(PORT_E, BB_SCL_PIN, 1u);
 	while (!pio_get(PORT_E, BB_SCL_PIN) && --n)
 		udelay(2u);
+	return n ? 0 : -1;
 }
@@
-static void bb_start(void)
+static int bb_start(void)
 {
 	bb_sda_hi();
-	bb_scl_hi();
+	if (bb_scl_hi() < 0) { last_fail_step = 36u; last_fail_stat = 0x01u; return -1; }  /* SCL stuck low */
 	udelay(20u);
+	if (!pio_get(PORT_E, BB_SDA_PIN)) { last_fail_step = 36u; last_fail_stat = 0x02u; return -1; } /* SDA stuck low */
 	bb_sda_lo();
 	...
+	return 0;
 }
```
and in `twi0_write/read/probe`: `if (bb_start() < 0) return -1;` / `return 0` for probe. Result: a stuck bus is reported as step 36 (stat 1 = SCL low, 2 = SDA low) and **the 0x08/0x09 "ACKs" disappear**. Also let `sensor_resp` stop after the first `resp_diag==1` run of ~5 tries instead of 75×20 ms.

### E4 (A/B, low risk): stop driving PE5 during I²C
```diff
-	pio_clr(PORT_E, 5u);
-	pio_cfg(PORT_E, 5u, 1u);
+#ifdef SENSOR_DRIVE_PE5_LOW
+	pio_clr(PORT_E, 5u);
+	pio_cfg(PORT_E, 5u, 1u);
+#endif   /* default: PE5 stays a floating GPIO input (already set by the sampling code) */
```
If the lines' history (E1) changes with this flag, PE5 is involved.

### E5 (no code): unplug USB after the payload is running (battery only), and/or hold the camera in the stock "normal run" state
Tests the "AT32 gates module power on USB/charge state" hypothesis. Also capture the **AT32 UART traffic and the stock UART1 console (PA3, 460800)** during a *normal* stock boot and diff against what `at32_init` sends/receives; the stock console prints the module ID and every I²C wait error (`I2C Wait_Ir…` strings at app.asm 0x8009F88C+). Extend the HUD with AT32's `0x23` boot-reason code and the `S&0x20` charging bit that `at32.c` currently ignores.

### E6 (no code, decisive): one probe on PE11/PE12 test pads / module connector with a scope or logic analyser; multimeter on the module VCC
Answers "who holds the lines low and when" (module vs. board vs. us) in one measurement. Without it, E1/E2 narrow it down but cannot name the culprit.

### F1 (fix, low risk, do regardless): abort a failed START with a soft reset, add STP at init
`M_STA` cannot be cleared by writing 0 [R1], so after a timeout it stays pending and later produces a surprise START (old `T:1/08`).
```diff
--- a/src/twi.c
+++ b/src/twi.c
+static uint32_t ccr_saved;
+static void twi_abort(void)             /* kill pending STA/STP, return block to idle */
+{
+	uint32_t n = 100000u;
+	wr(TWI_SRST, 1u);
+	while ((rd(TWI_SRST) & 1u) && --n) ;
+	wr(TWI_CCR, ccr_saved);
+	wr(TWI_EFR, 0u);
+	wr(TWI_CNTR, TWI_CNTR_EN);
+}
@@ static int twi_start(void)
-	wr(TWI_CNTR, rd(TWI_CNTR) | TWI_CNTR_STA);
-	wr(TWI_CNTR, rd(TWI_CNTR) & ~TWI_CNTR_INT);
+	wr(TWI_CNTR, TWI_CNTR_EN | TWI_CNTR_STA | TWI_CNTR_ACK);   /* single write, INT=0 (XBOOT/U-Boot style) */
@@  (timeout branch)
 			last_fail_stat = (uint8_t)rd(TWI_STAT);
+			last_fail_lcr  = (uint8_t)rd(TWI_LCR);             /* new: sample lines at the moment of failure */
+			twi_abort();
 			return -1;
@@ void twi0_init(...)
 	wr(TWI_CCR, (best_m << 3) | best_n);
+	ccr_saved = (best_m << 3) | best_n;
 	wr(TWI_EFR, 0u);
+	/* mv64xxx/XBOOT/U-Boot all issue a STOP right after reset to force the FSM to idle */
+	wr(TWI_CNTR, TWI_CNTR_EN | TWI_CNTR_STP);
+	{ uint32_t t = 100000u; while ((rd(TWI_CNTR) & TWI_CNTR_STP) && --t) ; }
```
(Recording `last_fail_lcr` at the moment of the timeout is the single most useful new HUD byte.) `twi_stop()` callers after a failed `twi_start` should skip the stop (nothing to stop) — otherwise `STP` is queued behind the pending `STA`.

### F2 (optional hygiene): make the PIO latch writes non-destructive
```diff
--- a/src/gpio.c
+++ b/src/gpio.c
+/* Latch shadow: DATA reads return pad state / undefined for non-output pins [R1],
+ * so RMW copies junk into their latches. Keep our own copy of what we intend to drive. */
+static uint32_t shadow[6];
+static uint32_t shadow_init;
 void pio_set(uint32_t port, uint32_t pin)
 {
-	uint32_t a = PORT_BASE(port) + 0x10u;
-	wr(a, rd(a) | (1u << pin));
+	shadow[port] |= (1u << pin);
+	wr(PORT_BASE(port) + 0x10u, shadow[port]);
 }
```
(and the mirror for `pio_clr`; seed `shadow[]` once from the DATA registers before any pin is made an output). Low priority: no current code path is wrong, but the first person to `pio_cfg(pin,1)` without a prior `pio_write` on a PE pin will get a stale-level glitch.

### F3 (only if E1/E2 point at PD0/PD12 or at the mux): record PD CFG
Log `rd(PIO_BASE+3*0x24+0x00)` (PD_CFG0 → PD0 nibble) and `+0x04` (PD_CFG1 → PD12 nibble) next to `L:`; if either nibble is `3` something selected TWI0 on the other group.

### Not recommended
- Do **not** switch INT clearing to write-1: F1C200s manual, XBOOT and stock all use write-0 [R1][R7][STOCK].
- Do **not** retune CCR/APB: formula and fields are right; the failure is before the first clock edge.
- Do not add more retries/delays: the first START already fails at the *physical* level.

---

## 8. Suggested decision tree after E1+E2(+E6)

```
E1 log: lines low already during the first 2 s (before PE5/TWI touched)?
 ├─ yes → module/board state. Look at AT32 handshake / USB / module power (E5, E6). Software is not involved.
 └─ no  → low appears after:
        ├─ PE5 drive (sample 20/21)  → PE5 involved (E4), then check module datasheet/RE on PE5 direction.
        └─ only after pads → func 3 / TWI enable → run E2:
              ├─ lcr_rel has state bits 1 (0x3F)  → block (or pad in func 3) was holding the lines;
              │     look at pad/DRV/pull and PD0/PD12 interaction (F3).
              └─ lcr_rel still low                → external low appears when the block enables; module reacts
                    to TWI/pad glitch → scope (E6).
```

---

## 9. References

| ID | Reference | What was used |
|---|---|---|
| R1 | Allwinner **F1C200s User Manual V1.2** (F1C100s-family; same TWI/CCU/PIO IP; F1C100s manual itself was not downloadable — linux-sunxi hosts returned 521/Cloudflare) — https://widora.cn/_media/allwinner_f1c200s_user_manual_v1_2.pdf — §7.2 TWI (CNTR p.277-278, CCR, SRST, EFR, LCR p.280), BUS_CLK_GATING_REG2 / BUS_SOFT_RST_REG2 (TWI0 = bit 16), PD/PE configure & PE_DAT register text | register offsets, bit meanings, INT_FLAG write-0, M_STA auto-clear/no-effect-on-0, LCR layout, CCR formula, DAT read semantics |
| R2 | Linux `pinctrl-suniv-f1c100s.c` — https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/drivers/pinctrl/sunxi/pinctrl-suniv-f1c100s.c | PE11/PE12 func 3 `i2c0` SCK/SDA; **PD0/PD12 func 3 `i2c0` SDA/SCK**; PE5 IRQ bank 1 func 6; PE4/PE5 other functions |
| R3 | Linux `i2c-mv64xxx.c` — https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/drivers/i2c/busses/i2c-mv64xxx.c | sun4i register layout, control bits, `irq_clear_inverted` for `sun6i-a31` (the compatible suniv uses) |
| R4 | Linux `suniv-f1c100s.dtsi` — https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/arch/arm/boot/dts/allwinner/suniv-f1c100s.dtsi | `i2c@1c27000`, compatible `allwinner,suniv-f1c100s-i2c` + `sun6i-a31-i2c`, `i2c0_pd_pins` = PD0/PD12, pio irqs 38/39/40 |
| R5 | Linux `ccu-suniv-f1c100s.c` — https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/drivers/clk/sunxi-ng/ccu-suniv-f1c100s.c | `bus-i2c0` gate 0x68 bit 16 (parent apb), reset 0x2d0 bit 16, APB divider table |
| R6 | Linux `pinctrl-sunxi.h` — https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/drivers/pinctrl/sunxi/pinctrl-sunxi.h | bank stride 0x24, DATA 0x10, DLEVEL 0x14, PULL 0x1c, 2-bit fields |
| R7 | XBOOT `i2c-f1c100s.c` — https://github.com/xboot/xboot/blob/master/src/arch/arm32/mach-f1c100s/driver/i2c-f1c100s.c | reference F1C100s bare-metal driver: register map, CCR formula, INT cleared by writing 0, single-write START, STP at init |
| R8 | U-Boot `drivers/i2c/mvtwsi.c` — https://source.denx.de/u-boot/u-boot/-/blob/master/drivers/i2c/mvtwsi.c and `arch/arm/mach-sunxi/Kconfig` (`MACH_SUNIV` selects `SUNXI_GEN_SUN6I`) | U-Boot's W1C IFLG handling for sun6i-gen incl. suniv; STOP after reset |
| R9 | Allwinner H616 User Manual (secondary, different generation) — https://www.scs.stanford.edu/~zyedidia/docs/allwinner/h616.pdf §9.1 | LCR layout cross-check; init order; **note: H616 INT_FLAG is W1C, F1C is not** |
| – | Stock firmware (local) `analysis/hwspec/app.asm`: TWI init 0x800867A4–0x80086940, CCR 0x80086864, START/STOP/wait 0x8009FB34–0x8009FD20, PE5 cfg 0x800859B4–0x800859C4; RE notes `analysis/hwspec/sec_sensor.md`, `sec_at32_gpio.md` | [STOCK] claims |
| – | RT-Thread F1C100s I²C BSP: **not consulted** (no reachable source in the time available); XBOOT + stock + manual already agree. | – |

Limitations: R1 is the F1C200s manual, assumed identical to F1C100s for TWI/PIO/CCU (same die family; Linux treats them as one `suniv-f1c100s` family). The DATA-read statement and the manual's "functional pin → undefined" text were read from the PE_DAT / generic port register descriptions; R9 was used only as a secondary cross-check.
