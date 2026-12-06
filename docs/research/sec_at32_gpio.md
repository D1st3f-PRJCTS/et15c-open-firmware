# AT32F425 protocol (UART0) and GPIO map

Markers: **[V]** = verified in the disassembly, **[G]** = guess/inference.
Application addresses: `VA (off)`, where off = VA − 0x80080000 in the decrypted application image (`app_decrypted_0x80080000.bin`, extracted from your stock flash dump). Bootloader addresses: `bl:VA`, where off = VA − 0x80000000 in the bootloader image (`bl.bin`, from your stock flash dump).
Scripts (`tools/stock-analysis/hwspec/`): `gpio_callargs.py` (constant r0..r3 at each call), `at32_keyconsts.py` (all constants the key code is compared against), `at32_fieldref.py` (accesses to fields of the global struct).

## 1. UART driver

| What | Where | Details |
|---|---|---|
| `uart_init(n, clk_hz, baud, irq_en)` | 0x80089B38 (0x9B38) [V] | n=0 → 0x01C25000, pins **PE0/PE1 func5**; n=1 → 0x01C25400, **PA2/PA3 func5**; n=2 → 0x01C25800, PE7/PE8 func3. Enables CCU gate 0x01C20068 and reset 0x01C202D0 (bit 20+n). Then IER=3, FCR=0x37, MCR=0, 8N1 frame, divisor = (clk/4)/baud/16. If irq_en=1, registers the ISR (IRQ 1/2/3) via 0x80086D28 |
| UART0 = AT32, 115200 8N1, with IRQ | Device_Thread 0x80085950: call @0x800859B0 (0x59B0) [V] | clk passed as 600 MHz. Right after init the thread sends **64 bytes of 0x00** (@0x800859E4) [V]. [G] Probably resets the parser in the AT32 |
| UART1 = rt_kprintf console, **460800**, no IRQ | rt_hw_board_init @0x800D7900 (0x57900) [V] | TX only. PA2 is later switched to PWM0 (§4), so console RX is lost [V] |
| UART2 | — | ISR 0x8008A20C exists, but nobody calls `uart_init(2,…)` [V]. Unused |
| UART0 ISR | 0x8008A130 (0xA130) [V] | When IIR reports RX data, the byte goes into the ring buffer 0x801A2C5C of size 10000 (push 0x8008ACD4) |
| `putc0(byte)` (polls USR.TFNF) | 0x8008A164 (0xA164) [V] | All TX frames are sent byte by byte through this function |
| RX parser | 0x800AA4D0 (0x2A4D0), called from GUI_Thread on every iteration (@0x80086358) [V] | State at 0x801701C8, buffer at 0x801A2BD8 |

**Frame [V]** (@0x800AA544…0x800AA6D0): `H0 H1 cmd len data[len] sumH sumL`. The parser accepts H0 ∈ {AA, 5A} and H1 ∈ {55, A5}; the application itself only sends `AA 55`. Checksum: `sum = (cmd + len + Σdata) & 0xFFFF`, compared with `sumH<<8 | sumL` (big-endian). A frame with a bad sum is silently dropped. `len` is not checked against buffer overflow [G: risk].

## 2. Command table

### F1C100s → AT32 (TX)

| cmd | len, data | Sender, VA (off) | Meaning |
|---|---|---|---|
| 0x12 | 1, `00` | GUI_Thread at startup 0x800A76E8 (0x276E8, call @0x8008614C); status-bar timer 0x800DC530, **every ~6 s** (@0x800DC568) [V] | Status/battery request. Reply: rx 0x02 [V per bootloader and handler] |
| 0x13 | 1, `00` | main before the 1 s loop 0x800A7564 (@0x800D1E18), settings screen @0x8009ECD0 [V] | Time/date request. Reply: rx 0x03 [V per handler] |
| 0x14 | 1, `00` | GUI_Thread twice: 0x800A6684 (@0x80086150, @0x80086170, second time after the RX ring is reset) [V] | In the bootloader this is the UUID request. The application **has no case for a 0x14 reply** (it falls to default) [V]. Why the application sends it is unknown |
| 0x21 | 1, `00` | 0x800D5ABC (0x55ABC) and inlined copies @0x800AA91C, @0x800AA97C, @0x800AA9D4 [V] | **Power off.** Bytes: `AA 55 21 01 00 00 22` |
| 0x22 | 1, `00` or `64` | 0x800AFED8 (0x2FED8); calls @0x800939F0/0x80093A00 (live screen, key 0x02 held), @0x800A8910…0x800A8C40 (menu) [V] | Off/on (100) of a peripheral on the AT32 side; state kept in cfg+0x1D [V]. [G] Flashlight/LED light ("LED alarm"/"Alarme lumineuse" in the strings). Sum: `0x23+val` |
| 0x24 | 6, `YY MM DD hh mm ss` (YY = year−2000) | 0x800DAFE4 (0x5AFE4), call @0x8009ECC4 (settings) [V] | Write RTC in the AT32 |
| (64×`00`) | raw bytes | @0x800859E4 [V] | Not a frame; sent once after init |

The application **never sends** 0x16, 0x25, 0x26, or 0x21 with `01` [V: there are no other putc0 calls].

### AT32 → F1C100s (RX, switch @0x800AA6D4)

| cmd | data | Handling, VA (off) | Meaning |
|---|---|---|---|
| 0x01 | 2 bytes, code u16 BE | @0x800AA73C (0x2A73C) [V] | Key event (§3) |
| 0x02 | 1 byte S | @0x800AAA34 (0x2AA34) [V] | `S&0x0F` → battery level (0x801A2B56); bit5 (0x20) → "charging/charger connected" (0x801A2B57); bit6 (0x40) → 0x801A2B58 (no readers found) |
| 0x03 | 6: `YY MM DD hh mm ss` | @0x800AAA98 (0x2AA98) [V] | Sets the software clock (0x800DAF78 time, 0x800DAEF4 date; year = YY+2000). The SoC hardware RTC is not used [V] |
| 0x04 | (ignored) | @0x800AAB18 [V] | Copies the internal 12 bytes 0x801A2BDC→0x801A2B9C. Purpose unknown |
| 0x08 | ≥13 | @0x800AAA60 [V] | data[1..12] → 0x801A2BCC (12 bytes). Purpose unknown [G: UUID/identifier] |
| 0x09 | 1 | @0x800AAA74 [V] | If data[0]≠0xFD, copies 0x801A2BDC→0x801A2BCC. Unknown |
| 0x15, 0x16 | — | @0x800AA710 [V] | Ignored, parser moves on |
| 0x19 | — | @0x800AA71C [V] | Exits without resetting the parser state (odd) [G: minor bug] |
| 0x22 | — | @0x800AAB2C [V] | **Disables IRQs and hangs in an infinite loop** [G: the AT32 announces it is about to cut power] |
| 0x23 | 2 bytes u16 | application: default, ignored [V]; bootloader: stores to 0x800149C4 (bl:0x80003DCC) [V] | Power-on reason (§5) |
| 0x00, 0x05–0x07, others | — | default [V] | Ignored |

### Battery → icon [V] (0x800A9718, 0x800DC56C)
Level L = low nibble (0..5). Example: **0x24 → L=4, charging=1**.
* Not charging: bar width `L*5` px (20 px if L≥4). If **L≤1**, the icon is red-orange (0xFF4500) and blinks.
* Charging: if L=5, "full" (20 px); otherwise a growing animation in green 0x3CB371.
* **Power-off on discharge [V]**: the status-bar timer (1000 ms, registered @0x800A9BE0) sends 0x12 every 6 ticks. Counter 0x801702D1 sits at 15 in the "OK" state; when L≤1 and not charging, it decrements by 1 each 6 s cycle. After about 90 s [G] it reaches 0, and then the same power-off sequence as auto-off runs (@0x800DC7DC…0x800DC820).

There are no percentages in the code: only levels 0..5 [V]. In the bootloader L≤1 means "low battery" (bl:0x80000A78), and L=5 means "fully charged" in the charging animation (bl:0x80000B78) [V].

## 3. Key codes (rx 0x01) [V; button names are G]

Code u16: **high byte = event type, low byte = button mask.**

| High byte | Meaning [G from usage] |
|---|---|
| 0x01 | short press |
| 0x04 | long press (once) |
| 0x06 | hold; repeats while the button is pressed (counter 0x640, @0x800AA848) |
| 0x10 | release (0x1001/0x1002 @0x80093930, 0x1040 @0x800AA83C) |

| Bit | Use in code | Name [G] |
|---|---|---|
| 0x01 | 0x101 → nav=1, "previous/up" in menus (0x800A2DA4); on the live screen, a dot counter 0..4 (@0x8009397C) | Up |
| 0x02 | 0x102 → nav=2, "next/down"; on the live screen, toggles cfg+0x7C; **0x602 → toggle 0x22 (0/100)** | Down (hold → LED) |
| 0x04 | 0x104 → nav=3; confirm in dialogs (17 places) | OK |
| 0x08 | 0x108 → nav=4; 0x800E1FAC → exit (0x800D5680) | Back |
| 0x10 | 0x110/0x420 → palette +1, 0x410 → palette −1 (cfg+0x1C, 0..14, sensor command 0x78/0x20); 0x410 in the startup wizard closes it (@0x800AAA10) | Left / Right? |
| 0x20 | 0x120 → palette +1 | — |
| 0x40 | **power**: 0x640 ×151 → power off; 0x1040 → finishes the power-off; 0x140 → 0x800D5700(0x15) if flag 0x801A2B50 = 1 | Power |

* The LVGL mapping is **not via indev**. The parser stores the raw code in 0x801701B4 (u16) and, for 0x101/0x102/0x104/0x108, also a "nav code" 1..4 in 0x801701CC. Then it calls `rt_event_send(0x801A2248, 1)` [V: 0x800D8380] [G: this is an event]. Screens (20 ms LVGL timer 0x80092BB8 etc.) compare 0x801701B4 against constants themselves and clear it [V].
* If the backlight has been dimmed by the timer (0x801A2B4A≠0), the first key press only turns the backlight on (brightness cfg+0x22) and is "eaten"; exception: codes with bit 0x1000 (release) [V, @0x800AA7DC].
* Also 0x430 → screen 0x800E1FCC (service info [G]).

## 4. Power, backlight, power-off: what a replacement firmware must do

**Bootloader (already done before the application starts) [V]:** PE4 is configured as output with pull-up and set to "1" (bl:0x80000CAC). Then requests 0x16, 0x12, 0x14 (UUID) and 0x26, after which everything depends on the code from **rx 0x23** (bl:0x80000D7C…):
* `0x1998` → application start path bl:0x80000A00: **0x25(01)**; PE4=1; 30 ms; **0x21(01)**; PE4=0 for 5 ms; PE4=1; load app.
* `0x0108` → 0x21(01), another mode (screen 0x80007948(1), loop 600×100 ms), then 0x21(00) [G: USB/MSC].
* `0` → **0x21(00)** and hang.
* If S&0x20 (charging) at startup, the charging screen comes first (bl:0x80000AD8): PE4=0; exit from it by a long press of key 0x40 (code from 0x01) → 0x21(01) + PE4 pulse → app start.

**Application:**
* **No keep-alive needed** [V: only 0x12 is sent periodically, every 6 s, and only while the status-bar timer is alive; the application never sends 0x21/0x25 with `01`]. The application does not touch PE4, so the line stays "1" from the bootloader [V].
* [G] A firmware replacing **only the app** does not need to send anything to hold power. It is advisable to keep PE4=1 and send 0x12 periodically to get battery status. A replacement of the **whole bootloader** must repeat the sequence `0x25(01)` → PE4 high/30 ms → `0x21(01)` → PE4 low pulse 5 ms → high. Whether the AT32 has a power timeout **cannot** be determined statically.
* **Power-off [V]:** send `AA 55 21 01 00 00 22` (stock sends it 2–3 times), then stop feeding the WDT or hang.

| Power-off path | VA (off) | Sequence [V] |
|---|---|---|
| Power hold | 0x800AA848…0x800AA964 (0x2A848) | ≥151 consecutive 0x0640 frames: save settings (CRC16, flash 0x44000), event 3, power-off screen (0x800D5B20), 1.5 s pause, backlight PWM=0, `21 00`. On release 0x1040: 2× more `21 00`, flag 0x801A2B61=1 (WDT is no longer fed), `b .` |
| Auto-off (main, 1 s loop) | 0x800D1F54…0x800D213C (0x51F54) | cfg+0x26: 1/2/3 → 300/600/1200 s of inactivity (any key resets the counter). Event 3, screen, 800 ms, backlight 0, save (0x80094F14), `21 00`, WDT flag, `21 00`, `b .` |
| Discharge | 0x800DC7D4 (0x5C7D4) | Like auto-off, with a 1.5 s pause |
| "shutdown..." (strings @0x800D1C94/0x51C94, 0x800D79EC/0x579EC) | 0x800D1C80, 0x800D79C8 | **Not a power-off**, but `rt_hw_cpu_shutdown` from the CPU-exception handlers (calls 0x800D7D0C…0x800D7EB4): print, disable IRQs, infinite loop, then **WDT reset** [V] |

* **WDT [V]:** main @0x800D1D10 calls 0x8008AD84(5,1,0) (WDT_CFG=system reset, interval 5, i.e. 5 s [G per the Allwinner table]), then enable @0x8008ADFC. Feeding 0x8008ADE0 (0x01C20CB0 ← 0xA57<<1|1) is done from Device_Thread every 500 ms, only if 0x801A2B5E has bits 0x20 (main), 0x01 (Device) and 0x08 (GUI, or always if 0x801A2BB0=1) set, and 0x801A2B61≠1. So if the AT32 has not cut power after `21 00`, the SoC reboots in about 5 s.
* **Backlight [V]:** PWM0 (0x800878AC, always called as ch=0, 30 000 Hz) on **PA2 func3**. Brightness comes from cfg+0x22. Auto-dim by cfg+0x24: 1/2/3/4 → 20/60/120/240 s, after which PWM=0 (@0x800D1F2C). In the bootloader PA2 is a plain GPIO output "backlight on" (bl:0x80007948) [V].
* **Sound:** this is the SoC audio codec (Audio_Thread 0x80083554), not the AT32. PD0 is set as output =1 (see §6) [G: amplifier enable]. There is no separate "buzzer" command to the AT32 [V].
* **Laser/flashlight:** no separate GPIO found in the code; only the AT32 cmd 0x22 toggle [G].

## 5. Unsolicited frames (in the bootloader) [V]
* **0x01**: u16 key code → 0x800149C2 (bl:0x80003DB8); used in the charging loop (bit 0x40 = Power).
* **0x23**: u16 → 0x800149C4, printed as `k:%02x` (bl:0x80003DCC). [G] Power-on reason: `0x1998` = normal button power-on, `0x0108` = another source (USB?), `0` = no reason, so power off.

## 6. Application GPIO helpers [V]

| Function | Signature | What it does |
|---|---|---|
| 0x80085F64 (0x5F64) | `pio_cfg(port_base, pin, func, pull)` | CFGn[(pin%8)*4] = func (0 = input, 1 = output, ≥2 = alt function); PULL[(pin%16)*2] = pull (0 = none, 1 = up, 2 = down) |
| 0x80086094 | `pio_drv(port_base, pin, level≤3)` | DRV+0x14/0x18 |
| 0x800860DC | `pio_get(port_base, pin)` → 0/1 | reads DATA |
| 0x800860F0 | `pio_set(port_base, pin)` | DATA \|= bit (the application has no "clear" function) |
| 0x80085FF8 | `eint_cfg(port_idx, pin, mode)` | port_idx: 0=PD, 1=PE, 2=PF; field @0x01C20A00+idx*0x20+(pin/8)*4; mode 0 = rising edge |
| 0x80086034 | `eint_enable(port_idx, pin)` | CTL(+0x10) \|= 1<<pin; DEB(+0x18) \|= 1 |
| 0x800878AC | `pwm_set(ch, freq_hz, duty, en)` [G from arguments] | ch0 → PA2 func3, ch1 → PE6 func3; registers 0x01C21000 |

Bootloader: 0x80005964 = pio_cfg, 0x800059E8 = set, 0x800059FC = clear, 0x80005A10 = get [V].

## 7. GPIO map (application + bootloader)

| Pin | Function / direction | Pull/Drv | Configured by (VA) | Purpose |
|---|---|---|---|---|
| PA0 | input | pull-down | Device_Thread @0x800859D8 [V] | **SD detect**: 1 = card present (0x800DAA60, 0x800AADB8) [V] |
| PA1 | output | pull-up | bl:0x800078EC [V] | **LCD reset** (1→50 ms→0→100 ms→1, bl:0x80007984…) [V] |
| PA2 | app: PWM0 (func3); bl: output; UART1-RX func5 at console init | — | @0x80087904 [V], bl:0x80007948 [V] | **Backlight** (PWM 30 kHz) [V]. Conflicts with UART1-RX [V] |
| PA3 | UART1-TX func5 | — | @0x80089BCC [V] | Console 460800 |
| PC0–PC3 | SPI0 func2 | drv3 | 0x800DB7F4(0) [V from code; no call with n=0 in the app] | SPI flash (boot0/bootloader) |
| PD0 | output, =1 | — | Audio_Thread @0x800835B0, 0x800835BC, 0x80083680 [V] | [G] audio amplifier enable |
| PD1, PD9, PD12 | GPIO output (bl, pull-up) | — | bl:0x800078EC…0x80007944, bit-bang 0x8000706C… [V] | 3-wire SPI for LCD init [G: CS=PD12]. Details in the LCD section |
| PD1–PD21 | LCD func2 (mode dependent) | — | 0x80087374 [V] | TCON RGB bus (LCD section) |
| PE0 / PE1 | UART0 func5 | — | @0x80089B90/0x80089BA4 [V] | **AT32 RX/TX** |
| PE3 | input | no pull | Audio_Thread @0x80083610 [V] | No read found in the visible code [G: headphone/USB detect?] |
| PE4 | output =1 | bl: pull-up | bl:0x80000CC0 (+ pulses bl:0x80000A2C…0x80000A60, bl:0x80000B14) [V]; app does not touch it [V] | Line to the AT32 [G: "SoC alive"/handshake]. Keep =1 |
| PE5 | first **output** (Device_Thread @0x800859C4), then **EINT func6**, rising edge, IRQ 39 (ISR 0x8008717C) | — | @0x80086E90, @0x80086EA0, @0x80086EC0 [V] | **Sensor VSYNC / data-ready** → semaphore [V]. Output at startup: [G] leftover or bug |
| PE6 | PWM1 func3 (only if ch=1) | — | 0x80087908 [V]; no calls with ch=1 | unused |
| PE7–PE10 | **SPI1 func4** | drv3 | 0x800DB7F4(1) @0x80086E4C [V] | Thermal sensor (sensor section) |
| PE7/PE8 | (UART2 func3) | — | only in `uart_init(2)` code [V], never called | — |
| PE11 / PE12 | **TWI0 func3** | pull-up | 0x800867A4(0) @0x80086E2C, 400 kHz @0x80086E3C [V] | Sensor I²C |
| PF0–PF5 | **SDC0 func2** | pull-up | 0x8008831C(0) from 0x8009683C/0x8009DEE0/0x800AADC8 [V] | microSD |
| (PC0–PC2) | SDC1 func3 | pull-up | only the n=1 branch in 0x8008831C [V], never called | — |

IRQs registered via 0x80086D28 [V]: 1 = UART0, 2 = UART1, 3 = UART2 (code only), 14 (Timer1, OS tick [G]), 26 (USB-OTG), 29 (TCON), 39 (PIO-E: PE5). KEYADC 0x01C23400 is enabled from main (0x800871A4(0) @0x800D1CF4), but its DATA register is not read in the visible code [V]; the battery is measured by the AT32.

## 8. What could not be determined
* Physical button names and placement (only masks 0x01…0x40 and behavior are known) and the repeat period of 0x06xx frames.
* Purpose of bit 6 in status 0x02, of rx commands 0x04/0x08/0x09/0x19, and of rx 0x22 (only that the SoC hangs); why the application sends 0x14 and ignores the reply.
* Exact meaning of 0x21(01), 0x25(01) and PE4 on the AT32 side; whether the AT32 has a power watchdog. A UART0 log or the AT32 firmware is needed.
* What exactly 0x22 enables (flashlight, LED or laser). The strings point to an LED.
* Purpose of PE3 and of PE5 being set as an output first.
