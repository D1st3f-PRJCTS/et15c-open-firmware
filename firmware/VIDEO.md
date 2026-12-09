# Screen recording (video)

`src/rec.c` (recorder, AVI writer, repair), `src/mjpeg.c` (encoder), `src/sd.c` (4-bit / 50 MHz / DMA), `src/vplay.c` +
`src/mjdec.c` (player, decoder), tests `tests/emu_rec.py`, `tests/emu_sd4.py`, `tests/mjpeg_host_test.c`, `tests/mjdec_host_test.c` +
`tests/mjdec_check.py`, `tests/avi_check.py`.

## Using it

* **MARK held** on the live screen starts a recording (three rising beeps), **MARK held** again stops it (two falling beeps,
  toast `Відео збережено · VID_0012.avi · 0:42 · 9.8 к/с`). The soft key says `утр.: відео` / `утр.: стоп`.
* While recording the status pill shows a red dot and `mm:ss`. Photos (MARK short) still work; the recording just loses the
  frames of the save time.
* The recording stops by itself (the file is always finalised first): low battery (the same 60 s rule that refuses photos), card
  nearly full (8 MiB left), a write error, a USB disk session, power-off (hold / auto-off / low battery), screen off (Power short),
  opening the gallery. Recording counts as activity: no auto-sleep / auto-off while it runs.
* Files: `0:/DCIM/ET15C/VID_<NNNN>.avi`, the number shared with the photos (`IR_<NNNN>.jpg`, `ir<N>.bmp`). Gallery: videos have
  the first frame as thumbnail with a play badge and the duration; MENU held deletes (asks).
* **Playback** (`src/vplay.c`, `src/mjdec.c`): opening a video in the gallery shows its first frame, paused. MENU plays / pauses
  (at the end: again from the start), MARK / HOLD seek -5 s / +5 s (held: repeated), the side buttons step one frame back / forward
  (pausing), SAVE goes back to the grid. A bar at the bottom shows `m:ss / m:ss` and the position; the file's top pill and the play
  badge show while paused and for 3 s after a key. Frames are decoded straight onto the thermal layer at the recorded rate (from
  idx1, or from the chunks of a file without index), a few MCU rows per main-loop pass so keys are never held up; when decoding is
  slower than the recording, frames are skipped to stay on time.
* The points (MENU held on live) are now cleared from Settings: the row `Стерти точки (N)` is on top while there are points.

## What is recorded

What the screen shows, rows 0..427 (320 x 428): the thermal picture with every overlay (status pill incl. the REC chip, hot / cold
spots with their values, the colour scale, the centre readout card, toasts and plates). The soft-key bar is left out: it only
explains the buttons and would sit in every frame. No radiometric data.

Each frame is composed in one pass right after a new thermal frame (`compose()`), so a frame never mixes two thermal pictures:
the DEFE's output (the thermal layer exactly as the screen shows it) is converted straight into Y / Cb / Cr 4:2:0 planes, two rows
and two columns at a time. The UI layer is only read and alpha-blended in the 16 x 16 blocks (MCUs) that a UI component touches:
the renderer keeps the rectangle of every component on the screen (`gfx_rects()`), and every UI pixel outside them is transparent,
so most of the picture never touches the UI buffer. The JPEG encoder then works on the planes two MCU rows (32 picture rows) at a
time with ~3 ms of CPU per main-loop pass; the live picture is shown by the VBlank interrupt and never waits for it, the UI keeps
drawing between the slices. A capture slot that finds the encoder busy is dropped (counted), never a live frame.

Why not encode straight from the module's YUV422 (192 x 256 at +0x19600 of the raw frame)? The picture on the screen is that YUV
scaled by the DEFE's 4-tap / 32-phase polyphase filter to 320 x 427. Doing that filter in software costs more than converting the
DEFE's result: a vertical 4-tap pass over the 192-wide rows for every output row plus a horizontal 4-tap pass per output pixel and
the range expansion come to ~23 instructions per pixel even with two rows per register, against ~19 for the conversion of the
already scaled ARGB picture (`run_th`), and the hardware's exact rounding / edge handling is not documented, so the recording would
only look *nearly* like the screen. Its one advantage is memory traffic (96 KiB read instead of 534 KiB per frame, ~2 ms at the
DRAM's speed).

## File format

RIFF AVI 1.0, one video stream `vids` / `MJPG`, every frame a complete baseline JPEG (4:2:0, quality 75, standard Huffman tables
in every frame so every decoder takes it), `idx1` index. No OpenDML: a file ends at 1 GiB and the recording goes on in the next
file (next number).

| Offset | Content |
|---|---|
| 0 | `RIFF` size `AVI ` |
| 12 | `LIST hdrl`: `avih` (56), `LIST strl`: `strh` (56: vids / MJPG, scale / rate, length), `strf` (BITMAPINFOHEADER 320 x 428, MJPG) |
| 212 | `JUNK`: `ET15PREV`, w, h, 565, then the first frame as RGB565 (274 KB, for the gallery), padding |
| 274420 | `LIST movi`, from 274432 (512-aligned) the `00dc` chunks |
| end | `idx1`: `00dc`, AVIIF_KEYFRAME, offset from the `movi` fourcc, size |

`avih.dwReserved[4]` = `ET15`, 1 while the file is open / 0 when finalised, the offset of the first chunk, the duration in ms.

**Frame rate.** The capture interval adapts to the encoder (1.2 x its measured CPU time per frame, at most the 25 Hz of the
thermal module), the slots are on a fixed grid. The header carries the achieved average: `dwRate / dwScale = frames * 1000 /
duration_ms` (`duration` = time of the last frame - time of the first + one interval), `dwMicroSecPerFrame` the same.

## Power loss

The byte stream is buffered in DRAM and goes to the card in 512-byte aligned pieces of >= 64 KiB (DMA). Every 2 s the recording is
made consistent on the card: everything buffered is written, the header is patched (frame count, rate, RIFF and movi sizes,
*without* AVIF_HASINDEX), the new index entries are appended to the journal `VID_<NNNN>.TMP`, both files are `f_sync`'ed. The
settings block remembers the open recording (`settings.rec_open`).

**A file cut by a power loss** (card taken out before the camera started again) is a valid AVI without `idx1`, up to the last sync
(at most ~2 s lost), plus a `.TMP` file next to it:

* ffmpeg / ffprobe read it as it is (tested: every synced frame decodes);
* VLC shows "Broken or missing AVI index" and offers *Build index then play* / *Play as is*; with Preferences -> Input / Codecs ->
  "Damaged or incomplete AVI file" = *Fix when necessary* it plays directly;
* Windows players may refuse a file without an index.

**The next start repairs it** (`rec_recover`, before the camera is used): the journal (or, without one, a walk over the chunks that
checks every `00dc` header and JPEG start) gives the index, anything past the last synced chunk is cut off, `idx1` and the final
header are written, the journal is removed, the toast says `Відео відновлено`. Tested in the emulator: power gone after two syncs
with the journal, without the journal, and with the card refusing writes in the middle of a flush.

## SD card speed (src/sd.c)

The OS switches the card, after the proven 1-bit 12 MHz attach, to the 4-bit bus (ACMD6), then to high speed (CMD6 check +
switch, 50 MHz from PLL_PERIPH 600 MHz / 12 with the stock sample / output phases, CCU `0x8140030B`, only when that PLL really
runs at 600 MHz), and moves 32-byte aligned buffers with the SMHC's IDMAC (chained descriptors of <= 4 KiB, caches cleaned /
invalidated around it). Every step is verified by reading LBA 0 again and comparing with the 1-bit read; a step that fails is
undone. Any later transfer error drops back to 1-bit 12 MHz PIO and retries once (Settings -> About -> Diagnostics shows the mode
and the number of fallbacks). The loader and the SPL keep the 1-bit PIO path. A data CRC error that arrives together with "data
over" is now an error (it was accepted before, in every mode).

Tested in the emulator (`tests/emu_sd4.py`): a good card (4-bit + 50 MHz + DMA), an SD 1.0 card without CMD6 (4-bit + DMA at
12 MHz), DAT1..3 not connected (back to 1-bit), 50 MHz unusable (back to 12 MHz), an IDMAC that never finishes (PIO), a transient
CRC error (fallback + retry, the photo intact); every existing card test runs on the fast path.

## Performance (measured instruction counts, ESTIMATED times)

Counted in the emulator (`emu_rec.py perf`, a function and everything it calls; `FLAT=1` adds a per-function profile), per recorded
frame of the live screen (the same emulated scene, ~15 KB per frame at quality 75):

| Stage | before (33da823) | now | what changed |
|---|---|---|---|
| compose + colour conversion | 4.87 M | 3.43 M | UI read / blend only in the MCUs a component touches (`run_ui` 2.15 M, ~45 % of the MCUs on the live screen: pill, readout card, scale, spots), the rest `run_th` 1.27 M; a fused 2 x 2 kernel (Y with one multiply for R and B, chroma from B - Y / R - Y); one D-cache flush instead of a 534 KiB range invalidate |
| JPEG encode (3240 blocks) | 8.40 M | 5.59 M | the quantiser compares each coefficient with the smallest value that gives a non-zero level before it multiplies (unrolled, constant zig-zag positions); the Huffman coder jumps between the non-zero coefficients with CLZ on a 63-bit mask; code and value bits in one shift; output space checked once per block. Bit-exact with the old encoder (host test: quality 1..100, smooth / noise / edges) |
| card writes (FatFs + driver) | 0.35 M | 0.35 M | |
| total per frame | 13.6 M | 9.4 M | -31 % |

The forward DCT is unchanged (~3.45 M; the compiler's shift-add constants are already as short as the multiply form).

**Estimates.** The device recorded 12.9 fps at 408 MHz with the old code (VID_0010: 119 frames / 9.20 s); the recorder takes a slot
every 1.2 x its CPU time, so that rate means ~1.94 cycles per counted instruction on the real scene (thermal noise makes the real
frames ~20 KB, the extra Huffman work is inside that figure). With the same factor:

| CPU | instructions per frame | expected rate |
|---|---|---|
| 408 MHz, old code | 13.6 M | 12.9 fps (measured) |
| 408 MHz, now | 9.4 M | ~18.7 fps |
| 600 MHz, now | 9.4 M | ~27 fps -> 25 fps (the module's rate, the cap) |

At 600 MHz the DRAM stalls do not shrink with the CPU clock, so the real figure lies between ~21 fps (all extra time stall-bound)
and the 25 fps cap.

Card bandwidth: 10-25 fps x 15-30 KB = 0.15-0.75 MB/s; the 4-bit 50 MHz DMA path moves ~20 MB/s, so writing costs ~1-5 % of the
time (plus card programming waits); 1-bit 12 MHz PIO would still carry it but costs ~20-60 % of the CPU in the FIFO loop.

**CPU clock.** 600 MHz exactly like the stock application (PLL_CPU 0x90001800; AHB = CPU / 2 = 300 MHz, APB = 150 MHz with boot0's
AHB_APB 0x00012110), set before the UARTs, SPI1 and TWI derive their dividers (SPI1 to the module 50 MHz as stock). SD (PLL_PERIPH),
timers (24 MHz), PWM and audio do not depend on it.

## Video player (src/vplay.c, src/mjdec.c)

The decoder is a baseline JPEG decoder for what the recorder writes (8-bit, 3 components, 4:2:0 / 4:2:2 / 4:4:4, tables from the
stream, no restart markers): Huffman with a 9-bit lookahead table, the AAN integer IDCT (libjpeg jidctfst) with the scaling folded
into the dequantisation, JFIF YCbCr -> RGB by tables, straight into an ARGB frame buffer of the thermal layer (two of them, flipped
at VBlank). Against ffmpeg: 42-50 dB PSNR (the IDCTs differ in rounding). Decoding: 11.3 M instructions per
frame (`emu_rec.py play`), ~13 M with the card read: ~16 fps at 408 MHz, ~23 fps at 600 MHz; faster recordings skip frames.

## Hardware JPEG encoder: not used

The F1C100s product brief lists "MJPEG 1280x720@30fps encoding, JPEG encode size up to 8192x8192"
([Allwinner F1C100s brief](https://www.allwinnertech.com/uploads/pdf/201812181725033b.pdf)), but there is no public register
documentation of that encoder, and no code that uses it on this chip:
* the linux-sunxi register notes of the video engine are incomplete; a JPEG *encoding* proof of concept existed for the A10 VE in
  2014 ("jepoc", [CedarX/Reverse Engineering](https://linux-sunxi.org/CedarX/Reverse_Engineering),
  [A10/VE](https://linux-sunxi.org/A10/VE));
* the mainline `cedrus` driver has no JPEG encoder (a JPEG *decoder* was proposed in 2024:
  [LKML](https://lkml.iu.edu/hypermail/linux/kernel/2407.3/08969.html));
* the only F1C100s bare-metal question about it found ([whycan.com t_10632](https://whycan.com/p_95864.html), 2024) has no answer.

Bringing it up would mean reverse-engineering the VE blind, with nothing to test it against here. The software encoder above reaches
the module's 25 fps at 600 MHz by the estimate; the VE stays a possible later project (it would also need the frames as YUV in DRAM,
which compose() already produces).

## To check on the device

1. Settings -> About -> Diagnostics: the line `SD: 4-bit 50 MHz DMA fallbacks:0` on the owner's card(s); a photo and a USB disk
   session still work; repeat with an older / slower card.
2. Record 30 s on the live screen: the picture stays smooth, the keys respond; the toast's fps (and `ffprobe` on the PC) gives the
   real rate; play the file in VLC and in the Windows player.
3. Pull the battery during a recording (after > 5 s): on the PC the file is readable without index (ffprobe / VLC "play as is");
   after switching the camera on: toast "Відео відновлено", the file plays with an index.
4. Record until the card is nearly full (or a small card): stops with "картка повна", file valid.
5. A long recording (> 10 min) for heat and for the card's write pauses (the UI may hitch when a card stalls a write for long).
6. A recording at 600 MHz: `ffprobe` should show ~20-25 fps.
7. Gallery -> a video: MENU plays at the recorded speed (compare with a stopwatch), MARK / HOLD jump 5 s, the side buttons step
   frames while paused, SAVE goes back; the live picture is normal afterwards.
