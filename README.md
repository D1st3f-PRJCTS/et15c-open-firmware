# ET15C Open Firmware

Open-source firmware for the **Tooltop ET15C** thermal camera (256×192, Allwinner F1C100s + AT32F425).
It boots from the microSD card; the stock firmware in SPI flash is never touched. Remove the card → stock device again.

<p>
<img src="docs/img/ui_en_live.png" width="160" alt="Live view">
<img src="docs/img/ui_calibrating.png" width="160" alt="Shutter calibration">
<img src="docs/img/ui_palette.png" width="160" alt="Palette picker">
<img src="docs/img/ui_en_settings.png" width="160" alt="Settings">
<img src="docs/img/ui_gallery.png" width="160" alt="Gallery">
</p>

*Renders from the firmware itself (emulator, synthetic thermal image). UI languages: Ukrainian, English.*

**Status: alpha.** Runs on real hardware: live 25 Hz image, centre/max/min spots, colour scale, 15 palettes, emissivity / distance / compensation, radiometric snapshots, gallery, USB mass storage, sleep, power-off, over-temperature alarm, sound. Tested on one unit (board `FR02E V2.5 2025.03.03`, module `HM-TM32-3RG`).

## Install

1. Download `et15c-sd.img` from the [latest release](https://github.com/D1st3f-PRJCTS/et15c-open-firmware/releases/latest) *(first release coming soon)*.
2. Flash it once with [balenaEtcher](https://etcher.balena.io/) or [Rufus](https://rufus.ie/) — this erases the card. Any card ≥ 64 MB; the photo partition grows to the full card on first boot.
3. Put the card in (slot is under the battery), power on.
4. Update later: copy `OS.BIN` from a newer release to `ET15C/OS.BIN` on the card (camera's USB-disk mode or a card reader).

Why the one-time image: the SoC boot ROM loads the bootloader from a raw sector at 8 KiB, not from a file.

Until the release: install over USB with FEL, see [firmware/RUNBOOK.md](firmware/RUNBOOK.md).
Developer mode: hold **MENU + Power** while switching on → FEL.

## Buttons

| Button | Live view | Menus |
|---|---|---|
| MENU | menu · hold: record point | select |
| MARK/REMOVE | snapshot · hold: clear points | ▲ / − |
| HOLD | freeze · hold: torch | ▼ / + |
| SAVE | next palette · hold: range | back |
| Side keys | palette −/+ | −/+ |
| Power | short: screen off/on · 2 s: power off | |

## Hardware notes

Full notes with stock-firmware addresses: [docs/research](docs/research).

- **Boot:** BROM tries SD before SPI flash, so the card always wins and nothing is overwritten.
- **AT32F425** controls power, keys, RTC, battery and the LED. UART0 (PE0/PE1) 115200, frames `AA 55 cmd len data… sum16`. Unless the stock handshake runs within ~0.2 s of power-on (`0x16, 0x12, 0x14, 0x26 01..0F 00, 0x25 01`, PE4 high, 30 ms, `0x21 01`, PE4 low 5 ms), the AT32 treats the unit as "off/charging" and **does not power the thermal module**.
- **Thermal module** (VOx 256×192, 25 Hz): I²C 0x70 control (IRay/Xcore-style frames tunnelled via registers `AA`/`BB`/`CC`), frames over SPI1 (mode 3, ~50 MHz) after a ~15 µs strobe on PE5. Frame = 0x31600 B: header (min/max + coordinates), u16 temperature plane (T = raw/64 − 50 °C), palette-coloured YUV422 192×256.
  - Stretches SCL up to ~20 ms before answering; needs ~400 ms between commands.
  - Unreliable on I²C while streaming: configure first, then start frames.
  - Shutter calibration every ~10 s stalls the stream for 1–3 s.
- **Video:** DEFE scales 192×256 → 320×427 with YUV→RGB; DEBE blends a translucent ARGB UI layer on top. SPI1 FCR bit 8 = RX DMA request.
- **Stock app encryption:** XOR 0xBD plus AES-128-CBC on the first 256 B of every 4 KiB, key derived from the AT32 UUID — a stock image only fits its own unit.

## Snapshots

Stock-compatible radiometric BMP (`ir<N>.bmp`: 320×480 image + 60 B `FR03E` metadata + 256×192 temperature plane), readable by the stock IR-DMM tool. FLIR-style radiometric JPEG (for [Blackbody](https://flathub.org/apps/eu.nimmerfort.blackbody), [ThPP](https://github.com/rodan/thpp), exiftool) is in progress.

## Repository

| Path | Contents |
|---|---|
| `firmware/src` | OS: camera, UI, SD/FAT, USB MSC, audio, settings |
| `firmware/spl` | SD bootloader: clocks, DRAM, AT32 handshake, OS loader |
| `firmware/sdw`, `firmware/dbg` | FEL tools: write the card in-device, debug monitor |
| `firmware/tests` | Unicorn-based offline tests |
| `tools/sdboot-handshake` | standalone "handshake → FEL" SD image for research |
| `tools/stock-analysis` | scripts to unpack and analyse **your own** stock dump |
| `docs/research` | reverse-engineering notes |

Build: `arm-none-eabi-gcc` (13.3 tested), Python 3 (`unicorn` for tests, Pillow for fonts). `cd firmware && make && ./tests/run_tests.sh`.

## Stock firmware

Not included (copyrighted, and per-unit encrypted). Dump your own read-only: `sunxi-fel spiflash-read 0 0x400000 stock.bin`.

## Known issues

- UI overlay in saved BMPs shows stripes on a PC (fine on the device).
- USB link drops after leaving USB-disk mode until replugged.
- ~13 s from power-on to live image (the module needs time after power-up).

## License

MIT. Third party: FatFs (FatFs license), IBM Plex Sans (SIL OFL 1.1). Not affiliated with Tooltop.
