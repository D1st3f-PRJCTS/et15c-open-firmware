# fw/spl - boot the firmware from the microSD card

`out/spl.sunxi` (eGON.BT0, 8192 B, placed at byte 8192 = LBA 16 of the card) is what the F1C100s BROM loads from the
SD card instead of starting the SPI-flash stock firmware. It then loads the application image from LBA 64.
With the card removed the BROM falls through to the stock flash: nothing on the flash is ever touched.

## What the SPL does (spl.c)
1. DRAM init + clock raise 408/204/102 MHz: `fw/stage_a/dram_init.c` is `#include`d unchanged (same order as stock boot0).
2. Timer2 (stale-CUR safe start, as fw/sdw), UART0 115200 (divisor 55).
3. The stock AT32 handshake, as proven by sdboot: PE4 high, 0x16, 0x12, 0x14, 0x26, wait for 0x23, 0x25(01), PE4 no pull,
   30 ms, 0x21(01), PE4 low 5 ms, PE4 high (the launch always happens, never 0x21(00)).
4. **FEL escape**: any AT32 key frame (short/long/hold) whose button byte has the **OK bit (0x04)** set, seen during the
   handshake or the following 300 ms -> return to the BROM FEL routine without touching the card.
   **Hold OK while powering on** (together with Power; the combined code is e.g. 0x0644).
5. SD: SMHC0 PF0-PF5, CMD0/8/ACMD41/2/3/9/7/16, 400 kHz -> 12 MHz, 1 bit, PIO (fw/sdw code). Header at LBA 64, payload at 65...
6. Header checks, payload CRC32, jump to the entry (r0..r3 undefined, SVC mode, IRQ/FIQ masked, MMU/caches off, DRAM up,
   CPU 408 MHz). On any failure -> BROM FEL (same epilogue as fel-sdboot) with the error code in the results block.
   No LCD output at all in the SPL.

## App image (`out/m3.app`, tools: spl/mkapp.py, sdw/sdw.py)
512-byte header + payload (zero padded to 512). Header: `"ET15APP1"`, version 1, load address, entry, payload length,
payload CRC32 (zlib), header CRC32 over bytes 0x00..0x1B + 0x20..0x3F, 32-byte build string. Limits: payload in
LBA 65..2047 (1983 blocks, 1015296 B; the host tools mkapp/sdw only write up to LBA 2039 = 1975 blocks, LBA 2040..2047 are reserved for the settings copies at 2044 and 2046), load 0x80010000.. with load+length <= 0x81800000, entry word aligned inside the payload.
`m3.bin` detects at run time that the SPL started it (results block valid, stage "jump", error 0): then it skips its own handshake
and launch and imports the AT32 results; started over FEL it does the handshake itself as before. One binary for both.

## Results block (SRAM 0xAC00, 0x880 B; read it over FEL with `sdboot/read_result.py` or `sunxi-fel read 0xAC00 0x880`)
sdboot's `struct res` offsets: +0x00 "SDB1", +0x08 status (1 = jumped, 2 = fell back to FEL, 0xAA = running),
+0x0C flags (bit 9 status byte valid, bit 15 launched, bit 19 no 0x23 seen), +0xB0 first 0x23 reason, +0xB4 reason as latched,
+0xB8 after clear, +0xD4 AT32 status byte S, +0xD8 AT32 version, +0xE0.. rx counters, +0xEC key frames, +0xF0 last key code.
SPL fields: +0x120 "SPL1", +0x124 stage (1 entry, 2 DRAM, 3 clocks, 4 UART, 5 handshake, 6 key listen, 7 SD, 8 header,
9 payload, 10 CRC, 11 jump), +0x128 error (0 ok, 1 DRAM, 4 SD init (+0x150 step), 5 header read, 6 no magic, 7 header CRC,
8 range, 9 payload read, 10 payload CRC, 11 FEL key, 12 timer), +0x12C FEL key seen, +0x130/134/138 app load/entry/length,
+0x13C computed CRC, +0x140 header CRC value, +0x144 DRAM MiB, +0x148 OCR, +0x14C RCA, +0x150 SD init step reached,
+0x154 last RINT, +0x158 us at handshake end, +0x15C us at jump. The app clears +0x120 after importing.

## Install (after Stage A, over FEL, from fw/)
```
python dbg/dbg.py stage-a
python sdw/sdw.py info
python sdw/sdw.py install-app out/m3.app        # first the app ...
python sdw/sdw.py info-app --verify
python sdw/sdw.py install-spl out/spl.sunxi     # ... then the SPL (replaces fel-at32.sunxi at LBA 16; backup kept)
```
Undo: `python sdw/sdw.py restore-boot0 sdw/session/boot0_backup_<time>.bin`. If the SPL itself ever hangs (it has no FEL
fallback for a hang before the handshake), the only ways back are removing the card (stock boots) or a card reader.

## Card layout used by the application (m3.app)
| LBA | content |
|---|---|
| 0 | MBR (partition 1 = FAT32 at LBA 2048) |
| 64 | app header ("ET15APP1") |
| 65..2039 | app payload (host limit 1975 blocks) |
| 2044, 2046 | settings copy A / B (one block each: "ES01", seq, length, struct settings, CRC32; the older copy is rewritten) |
| 2048.. | FAT32 partition: photos in `PicS61234/ir<N>.bmp` (stock radiometric BMP), FatFs R0.15 (`third_party/fatfs`) |
The application never formats or writes to the partition table, the FAT is only touched through FatFs (file create/delete).
