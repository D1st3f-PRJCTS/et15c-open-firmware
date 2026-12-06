# fw/sdw - write the service microSD from inside the device, over FEL

`out/sdw.bin` (fw/sdw/sdw.c) is a FEL payload (DRAM 0x80100000, returns to FEL like fw/dbg): after Stage A
it initialises SMHC0 (card on PF0-PF5, function 2, pull-up), brings the card up in 1-bit mode
(400 kHz init, then 12 MHz) and runs one command from the parameter block at 0x80140000:
info / read N blocks / write N blocks + read back + compare. Status block at 0x80141000
(magic, result = stage<<24|error type, OCR/RCA/CID/CSD, capacity, per-stage results, last 16 commands).
Buffers: 0x80200000 (read dest / write source), 0x80300000 (write read-back). Max 2048 blocks per exe,
exe budget 6 s (max 7.5 s). Writes need the confirm word in the parameter block (sdw.py sets it).

Host: `python sdw/sdw.py ...` (sunxi-fel from `--fel`, `$SUNXI_FEL`, `../sunxi-fel.exe`, `../sunxi-fel`).

```
cd fw
python dbg/dbg.py stage-a                         # DRAM up, 408 MHz (check "DRAM" status 1 in its output)
python sdw/sdw.py info                            # OCR / CID / CSD / capacity
python sdw/sdw.py read 16 16 boot0_current.bin    # what is on the card now (LBA 16..31 = 8192 B boot0)
python sdw/sdw.py write-boot0 ../sdboot/out/fel-at32.sunxi
        # backs LBA 16..31 up to fw/sdw/session/boot0_backup_<time>.bin, refuses unless the image is
        # exactly 8192 B with eGON.BT0 at offset 4, length field 8192 and a valid checksum, writes it,
        # reads it back (payload compare + a second exe with a re-initialised card), prints OK
python sdw/sdw.py restore-boot0 sdw/session/boot0_backup_<time>.bin     # undo
```
Register facts (Linux sunxi-mmc.c layout, FIFO at +0x200, CCU 0x088/0x060/0x2C0, pins) are listed with their
sources in the header of sdw.c; the SD protocol path is only verified against the Unicorn model
(tests/emu_sdw.py), not yet on the device.
