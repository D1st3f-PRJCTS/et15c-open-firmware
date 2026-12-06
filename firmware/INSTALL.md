# ET15C OS — installation and updates (user steps)

The camera starts from the microSD card: the BROM can only boot an 8 KiB loader from raw sector 16, everything else is a plain file on the card.

## First-time installation (ERASES the whole card)
1. Build the image: `make` then `python3 tools/mkimage.py` -> `out/et15c-sd.img` (64 MiB: MBR, SPL at 8 KiB, loader at LBA 64, raw copy of the OS at LBA 256,
   one FAT32 partition from 1 MiB labelled ET15C with `/ET15C/OS.BIN` and `/README.TXT`).
2. Write it to the card **with a tool that writes a raw image** — this destroys everything on the card:
   - balenaEtcher: select `et15c-sd.img`, select the card, Flash;
   - Rufus: select the image, "DD Image" mode;
   - Linux: `sudo dd if=out/et15c-sd.img of=/dev/sdX bs=1M conv=fsync` (double-check `sdX`!).
3. Put the card into the camera and switch it on. The first start enlarges the partition to the whole card and formats it again (plate «Підготовка картки…» with the seconds, do not switch off), then puts
   `OS.BIN` / `README.TXT` back. It happens only when ALL of these hold: marker file `/ET15C/EXPAND.FLG`; partition 1 starts at LBA 2048 and partitions 2..4 are empty; the volume holds nothing but our files
   (only Windows'/macOS' own hidden entries are tolerated, any other hidden entry counts as your data); the card is at least 32 MiB bigger than the partition and its capacity reads plausibly. A card that is
   not bigger than the image loses the marker; a card without the marker (= your data) is never touched. A power cut at any step is finished by the next start (state block at LBA 2045, bound to the card's
   capacity); if somebody put files on the volume meanwhile the expand is abandoned instead. If a step fails without a power cut the camera says «Картку не підготовлено», refuses saves / deletes / USB until
   the next start repeats it. A newer `OS.BIN` than the raw copy is parked at LBA 1024 first so that it is the one restored; the raw copy is therefore limited to 767 payload blocks (392 KB;
`mkimage.py` and `sdw.py install-layout` refuse a bigger OS) and the expand refuses to park anything when the header of the raw copy claims more. An interrupted expand is resumed by looking at the size
the volume's own boot sector claims: the old size = the content check above, the new size = our own format already started (it is continued, or - when `OS.BIN` there is already the staged image -
only the state block is cleared), any other size = not ours, left alone.

## An existing card with photos (no re-flash)
`python sdw/sdw.py stage-a`, then `install-layout --check`, then `install-layout` (see `sdw/README.md`; `tools/mkkit.py` makes a folder for a Windows PC). Only LBA 0..2047 outside the MBR are touched (backup first);
photos and the FAT partition are never written. The camera then boots SPL -> loader -> the raw OS copy; OS.BIN on the card is optional.

## Updating the OS
Copy the new `OS.BIN` (the file `out/m3.app`, renamed) into the folder `ET15C` on the card, replacing the old one — with a card reader, or with the camera's own USB-disk mode
(plug the cable, MENU -> "USB-диск"). The loader checks the header and the CRC; a missing or damaged `OS.BIN` falls back to the raw copy at LBA 256, then the camera switches off.

## Safe boot
A boot-attempt record at LBA 2047 counts only real crashes: a start by the Power button (AT32 boot reason 0x1998) that never reached a running main loop. The OS clears that count ~2 s into the main loop,
at every orderly power-off (hold, auto-off, low battery) and when the charge screen is left; charge-only starts (charger plugged into a switched-off camera) and reason-0 starts are not counted at all, so
quick on/off cycles and overnight charging never count. Crashes AFTER those 2 s are caught by a DRAM marker: the main loop writes "RUN!" to 0x80001010 and clears it at every orderly power-off; a watchdog or
exception reset keeps the DRAM, so the loader that finds "RUN!" (or the fault handler's "CRAS" block at 0x80001000) knows the previous session crashed or hung - whatever the boot reason says - and counts it in
the record (a power loss leaves other DRAM contents, which never match). The crash count is forgotten after 5 minutes of healthy running or at an orderly power-off. Two counted starts / two crashes of the same
`OS.BIN` in a row -> that file is skipped and the raw copy runs; it is NOT blacklisted for good: after a healthy raw-copy session (5 minutes or an orderly power-off) `OS.BIN` gets one more start (a single
crash, early or late, blacklists it again), and a different `OS.BIN` (other CRC) is tried at once. When the raw copy fails twice as well the camera switches itself off (0x21 00) - never FEL with the power
latched. The SPL does the same when the SD card, the loader header or its CRC fail: it sends 0x21 00 three times and stops, FEL only when OK was held at power-on (OK + Power = the escape for developers);
holding SAVE (rightmost button) at power-on starts the raw copy directly.
The OS arms a 10 s watchdog and every CPU exception resets the system after showing a code bar (red bar at the top: 20 squares = 4 bit type + 16 bit address of the fault).

## Developers (FEL)
`fw/sdw` + `fw/RUNBOOK.md` still work: the raw OS image can be written at LBA 64 (then the SPL starts it directly, without the loader).

## Photos
Default: radiometric JPEG `0:/DCIM/ET15C/IR_NNNN.jpg` (FLIR-style: `exiftool -FLIR:all` shows the Planck tags, `RawThermalImage` is a 16-bit PNG, Emissivity 1.0 / distance 0 because the camera already applied the
settings — the real values are in the private APP2 segment and the JPEG comment). Settings -> "Формат знімків" switches to the stock-compatible BMP (`0:/PicS61234/ir<N>.bmp`). The numbers are shared by both formats.
