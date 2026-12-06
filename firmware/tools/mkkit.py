#!/usr/bin/env python3
"""mkkit.py - collect everything `sdw.py install-layout` needs into one flat folder (out/install-kit/ + out/et15c-install-kit.zip) for a PC that only
has Python 3 (standard library) and sunxi-fel(.exe): sdw.py, sdw.bin, dram_init.bin, spl.sunxi, loader.app, m3.app and INSTALL-LAYOUT.txt."""
import os
import shutil
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.abspath(os.path.join(HERE, ".."))
OUT = os.path.join(FW, "out")
FILES = [(os.path.join(FW, "sdw", "sdw.py"), "sdw.py"), (os.path.join(OUT, "sdw.bin"), "sdw.bin"), (os.path.join(OUT, "dram_init.bin"), "dram_init.bin"),
         (os.path.join(OUT, "spl.sunxi"), "spl.sunxi"), (os.path.join(OUT, "loader.app"), "loader.app"), (os.path.join(OUT, "m3.app"), "m3.app")]
README = """ET15C - install the file-based boot layout on a card that already holds photos
==============================================================================
Needs: Python 3 (standard library only), sunxi-fel.exe in this folder (or --fel PATH), the camera in FEL mode (switch off, hold OK + Power, USB cable to the PC).

  python sdw.py stage-a                 DRAM + clocks (must end with "DRAM OK")
  python sdw.py info                    the card answers? capacity
  python sdw.py install-layout --check  prints the partition table and the images, writes NOTHING
  python sdw.py install-layout          backs up LBA 0..2047 (1 MiB, session\\layout_backup_*.bin), writes + verifies: raw OS copy (LBA 256), loader (LBA 64),
                                        clears the boot record (LBA 2047), SPL (LBA 16) last. The FAT partition with the photos is never written.
Every step is repeatable: after an error just run install-layout again. Refuses (writes nothing) unless partition 1 starts at LBA >= 2048 and no partition overlaps LBA 16..2047.
Then switch the camera on without the cable: SPL -> loader -> the raw OS copy. Holding SAVE (rightmost button) at power-on starts the raw copy directly; OK + Power at power-on = FEL.
Later updates: copy m3.app as ET15C\\OS.BIN onto the card (camera USB-disk mode or a card reader).
"""


def main():
    kit = os.path.join(OUT, "install-kit")
    shutil.rmtree(kit, ignore_errors=True)
    os.makedirs(kit)
    for src, name in FILES:
        shutil.copy(src, os.path.join(kit, name))
    with open(os.path.join(kit, "INSTALL-LAYOUT.txt"), "w", newline="\r\n") as f:
        f.write(README)
    z = os.path.join(OUT, "et15c-install-kit.zip")
    with zipfile.ZipFile(z, "w", zipfile.ZIP_DEFLATED) as zf:
        for name in sorted(os.listdir(kit)):
            zf.write(os.path.join(kit, name), "install-kit/" + name)
    print("%s (%d files), %s" % (kit, len(os.listdir(kit)), z))


if __name__ == "__main__":
    main()
