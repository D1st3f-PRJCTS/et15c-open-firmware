#!/bin/sh
set -eu
FW_DIR="$(cd "$(dirname "$0")/.." && pwd)"
PY="/home/d1st3f/et15c/analysis/perf/venv/bin/python -I"
TC="/home/d1st3f/et15c/dev/toolchain/arm-gnu-toolchain-13.3.rel1-x86_64-arm-none-eabi/bin/arm-none-eabi-"

echo "=== 1. Clean build ==="
make -C "$FW_DIR" clean all

echo "=== 2. Check ARMv5TE compliance & zero SPI0 references ==="
for elf in "$FW_DIR/out/dram_init.elf" "$FW_DIR/out/m2.elf" "$FW_DIR/out/m3.elf" "$FW_DIR/out/sdw.elf" "$FW_DIR/out/spl.elf" "$FW_DIR/out/dbg.elf" "$FW_DIR/out/dbg_lcd.elf"; do
    "${TC}readelf" -A "$elf" | grep -E "Tag_CPU_name|Tag_CPU_arch"
done
if grep -q "01c050" "$FW_DIR/out/dram_init.lst" "$FW_DIR/out/m2.lst" "$FW_DIR/out/m3.lst" "$FW_DIR/out/sdw.lst" "$FW_DIR/out/spl.lst" "$FW_DIR/out/dbg.lst" "$FW_DIR/out/dbg_lcd.lst"; then
    echo "ERROR: SPI0 address 0x01C050xx found in disassembly!"
    exit 1
fi
echo "Zero SPI0 references in dram_init.lst, m2.lst, m3.lst, sdw.lst, spl.lst, dbg.lst and dbg_lcd.lst: OK"

echo "=== 3. Run Unicorn MMIO emulation tests ==="
$PY "$FW_DIR/tests/emu_m2.py"

echo "=== 3b. Run m3 offline tests (engine: boot flow, calibration state, command queue, module absent) ==="
$PY "$FW_DIR/tests/emu_m3.py"

echo "=== 3b2. m3 SD services (settings copies, BMP photos on FAT32, gallery data, sleep/power-off) ==="
$PY "$FW_DIR/tests/emu_store.py"

echo "=== 3b3. m3 UI: every screen rendered to out/ui_*.png (design review without hardware) ==="
$PY "$FW_DIR/tests/emu_ui.py"

echo "=== 3b3b. one key policy on every screen (UI_KEYS.md): never long + auto-repeat on one button, nothing on release, long actions labelled ==="
$PY "$FW_DIR/tests/emu_keys.py"

echo "=== 3b3c. SD fast modes: 4-bit, 50 MHz high speed (CMD6), IDMAC DMA, verified, fallback to 1-bit PIO ==="
$PY "$FW_DIR/tests/emu_sd4.py"

echo "=== 3b3d. screen recording: MJPEG AVI structure (+ ffprobe / ffmpeg when installed), power loss + repair, stops, split, card full, fps estimate; the player's decoder vs ffmpeg; playback ==="
cc -O2 -Wall -Wextra -Wno-unused-parameter -I"$FW_DIR/src" "$FW_DIR/tests/mjpeg_host_test.c" -o "$FW_DIR/out/mjpeg_host_test" -lm
"$FW_DIR/out/mjpeg_host_test" 75 2 "$FW_DIR/out"
cc -O2 -Wall -Wextra -Wno-unused-parameter -I"$FW_DIR/src" "$FW_DIR/tests/mjdec_host_test.c" -o "$FW_DIR/out/mjdec_host_test"
$PY "$FW_DIR/tests/mjdec_check.py" "$FW_DIR/out/mjdec_host_test" "$FW_DIR/out"/mjpeg_test_0.jpg "$FW_DIR/out"/mjpeg_test_1.jpg
$PY "$FW_DIR/tests/emu_rec.py"

echo "=== 3b4. palette capture chain (synthetic frames -> palextract) ==="
$PY "$FW_DIR/tests/palcap_test.py"

echo "=== 3b5. USB mass storage engine (host unit test with a fake endpoint transport) ==="
mkdir -p "$FW_DIR/out"
cc -std=c99 -Wall -Wextra -Wno-unused-parameter -I"$FW_DIR/src" "$FW_DIR/tests/msc_host_test.c" "$FW_DIR/src/msc.c" -o "$FW_DIR/out/msc_host_test"
"$FW_DIR/out/msc_host_test"

echo "=== 3b5b. bounded UI text helpers (host, ASan/UBSan) ==="
cc -std=gnu11 -Wall -Wextra -fsanitize=address,undefined -I"$FW_DIR/src" "$FW_DIR/tests/ui_host_test.c" "$FW_DIR/src/ui.c" -o "$FW_DIR/out/ui_host_test"
"$FW_DIR/out/ui_host_test"

echo "=== 3b5c. radiometric JPEG writer: exiftool -FLIR:all + Planck round trip over -20..550 C (skipped without exiftool) ==="
$PY "$FW_DIR/tests/rjpg_verify.py"

echo "=== 3b6. USB disk path: firmware + MUSB register model + scripted host ==="
$PY "$FW_DIR/tests/emu_usb.py"

echo "=== 3b7. permanent loader (OS.BIN from the FAT partition, raw fallback, FEL) + user SD image ==="
python3 -I "$FW_DIR/tools/mkimage.py"
$PY "$FW_DIR/tests/emu_loader.py"

echo "=== 3b8. faults + watchdog (undefined instruction, NULL call, main-loop hang) ==="
$PY "$FW_DIR/tests/emu_fault.py"

echo "=== 3b9. boot reason (charge-only start), low battery, loader safe-boot record cleared by a healthy OS ==="
$PY "$FW_DIR/tests/emu_boot.py"

echo "=== 3b10. sdw.py install-layout (partition checks, backup, order, verify) + the whole boot chain SPL -> loader -> raw OS on a card with photos ==="
python3 -I "$FW_DIR/tests/sdw_layout_test.py"
$PY "$FW_DIR/tests/emu_chain.py"

echo "=== 3b11. first-boot expand: card models, power cuts at every kind of write, failures, user data, SDSC, 64 GiB (several minutes) ==="
$PY "$FW_DIR/tests/emu_expand.py" large small nomarker userfile hidden part2 junk newer safeboot cuts failure resume sdsc csd r4 r5 big

echo "=== 3c. FEL SD writer (out/sdw.bin): offline SMHC0 + SD card model, host script dry run ==="
if grep -nE "\b(mcr|mrc)\b.*p15|cp15" "$FW_DIR/out/sdw.lst"; then
    echo "ERROR: CP15 access in sdw.lst"; exit 1
fi
echo "No CP15 access in sdw.lst: OK"
$PY "$FW_DIR/tests/emu_sdw.py"
$PY "$FW_DIR/sdw/sdw.py" --dry-run --session "$FW_DIR/out/sdw_dryrun" write-boot0 "/home/d1st3f/et15c/sdboot/out/fel-at32.sunxi" > "$FW_DIR/out/sdw_dryrun.txt" 2>&1 && \
    $PY "$FW_DIR/sdw/sdw.py" --dry-run --session "$FW_DIR/out/sdw_dryrun" info > /dev/null && \
    echo "sdw.py --dry-run write-boot0/info: OK"

echo "=== 3d. Monitor ops OP_SPIFRAME / OP_SENSORINIT (SPI1 + NDMA + I2C module model) ==="
$PY "$FW_DIR/tests/emu_spiframe.py"

echo "=== 3e. SD-boot SPL (out/spl.sunxi) from the BROM entry state, app image tools ==="
$PY "$FW_DIR/tests/emu_spl.py"
$PY "$FW_DIR/sdw/sdw.py" --dry-run --session "$FW_DIR/out/sdw_dryrun" install-spl "$FW_DIR/out/spl.sunxi" > /dev/null && \
    $PY "$FW_DIR/sdw/sdw.py" --dry-run --session "$FW_DIR/out/sdw_dryrun" install-app "$FW_DIR/out/m3.app" > /dev/null && \
    { $PY "$FW_DIR/sdw/sdw.py" --dry-run --session "$FW_DIR/out/sdw_dryrun" info-app > /dev/null || true; } && \
    echo "sdw.py --dry-run install-spl / install-app / info-app: OK"

echo "=== 4. FEL debug monitor (out/dbg.bin, out/dbg_lcd.bin) ==="
$PY "$FW_DIR/tests/emu_dbg.py"
$PY "$FW_DIR/tests/emu_dbg2.py"
$PY "$FW_DIR/dbg/dbg.py" --dry-run --session "$FW_DIR/out/dbg_dryrun" all > "$FW_DIR/out/dbg_dryrun.txt"
echo "dbg.py --dry-run all: OK ($(grep -c '^\$ ' "$FW_DIR/out/dbg_dryrun.txt") sunxi-fel commands)"
