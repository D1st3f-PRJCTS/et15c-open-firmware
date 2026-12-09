# Screen recording (video)

`src/rec.c` (recorder, AVI writer, repair), `src/mjpeg.c` (encoder), `src/sd.c` (4-bit / 50 MHz / DMA), tests `tests/emu_rec.py`,
`tests/emu_sd4.py`, `tests/mjpeg_host_test.c`, `tests/avi_check.py`.

## Using it

* **MARK held** on the live screen starts a recording (three rising beeps), **MARK held** again stops it (two falling beeps,
  toast `Відео збережено · VID_0012.avi · 0:42 · 9.8 к/с`). The soft key says `утр.: відео` / `утр.: стоп`.
* While recording the status pill shows a red dot and `mm:ss`. Photos (MARK short) still work; the recording just loses the
  frames of the save time.
* The recording stops by itself (the file is always finalised first): low battery (the same 60 s rule that refuses photos), card
  nearly full (8 MiB left), a write error, a USB disk session, power-off (hold / auto-off / low battery), screen off (Power short),
  opening the gallery. Recording counts as activity: no auto-sleep / auto-off while it runs.
* Files: `0:/DCIM/ET15C/VID_<NNNN>.avi`, the number shared with the photos (`IR_<NNNN>.jpg`, `ir<N>.bmp`). Gallery: videos have
  the first frame as thumbnail with a play badge and the duration; the viewer shows the first frame, the duration and the frame
  rate; MENU held deletes (asks). There is no playback on the camera.
* The points (MENU held on live) are now cleared from Settings: the row `Стерти точки (N)` is on top while there are points.

## What is recorded

What the screen shows, rows 0..427 (320 x 428): the thermal picture with every overlay (status pill incl. the REC chip, hot / cold
spots with their values, the colour scale, the centre readout card, toasts and plates). The soft-key bar is left out: it only
explains the buttons and would sit in every frame. No radiometric data.

Each frame is composed in one pass right after a new thermal frame (`compose()`: UI layer alpha-blended over the thermal layer,
straight into Y / Cb / Cr 4:2:0 planes), so a frame never mixes two thermal pictures. The JPEG encoder then works on the planes
two MCU rows (32 picture rows) at a time with ~3 ms of CPU per main-loop pass; the live picture is shown by the VBlank interrupt
and never waits for it, the UI keeps drawing between the slices. A capture slot that finds the encoder busy is dropped (counted),
never a live frame.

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

Counted in the emulator (`emu_rec.py perf`, a function and everything it calls), per recorded frame of the live screen:

| Stage | Instructions |
|---|---|
| compose + colour conversion (320 x 432, 4:2:0) | 4.8 M |
| JPEG encode (3240 blocks) | 8.4 M |
| card writes (FatFs + driver, per frame share) | 0.36 M |
| UI drawing while recording | ~1.1 M per second |

Frames are ~15 KB (quality 75) on the emulated scene; real thermal noise may make them bigger (20-30 KB).

**Estimates** (the emulator has no cycle model: CPI 1.5 .. 2.2 assumed for this ARM926 code, DRAM stalls included in the upper
value):

| CPU | CPI | CPU time per frame | expected rate |
|---|---|---|---|
| 408 MHz (current) | 1.5 | 50 ms | ~15 fps |
| 408 MHz | 2.2 | 73 ms | ~10 fps |
| 600 MHz | 1.5 | 34 ms | ~22 fps |
| 600 MHz | 2.2 | 50 ms | ~15 fps |

Card bandwidth: 10-25 fps x 15-30 KB = 0.15-0.75 MB/s; the 4-bit 50 MHz DMA path moves ~20 MB/s, so writing costs ~1-5 % of the
time (plus card programming waits); 1-bit 12 MHz PIO would still carry it but costs ~20-60 % of the CPU in the FIFO loop.

**CPU clock.** The CPU stays at 408 MHz: 600 MHz (stock) would give ~1.5 x the frame rate but needs a stability test on the device
(temperature, battery voltage, hours of running), which the emulator cannot give. Switching is one PLL value in `src/clk.c` once
that test is done.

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
the estimated 10-15 fps at 408 MHz; the VE stays a possible later project (it would also need the frames as YUV in DRAM, which
compose() already produces).

## To check on the device

1. Settings -> About -> Diagnostics: the line `SD: 4-bit 50 MHz DMA fallbacks:0` on the owner's card(s); a photo and a USB disk
   session still work; repeat with an older / slower card.
2. Record 30 s on the live screen: the picture stays smooth, the keys respond; the toast's fps (and `ffprobe` on the PC) gives the
   real rate; play the file in VLC and in the Windows player.
3. Pull the battery during a recording (after > 5 s): on the PC the file is readable without index (ffprobe / VLC "play as is");
   after switching the camera on: toast "Відео відновлено", the file plays with an index.
4. Record until the card is nearly full (or a small card): stops with "картка повна", file valid.
5. A long recording (> 10 min) for heat and for the card's write pauses (the UI may hitch when a card stalls a write for long).
