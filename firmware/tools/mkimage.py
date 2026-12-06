#!/usr/bin/env python3
"""mkimage.py - the first-time install image for the ET15C SD card.

  out/et15c-sd.img  (64 MiB):
    LBA 0          MBR, partition 1 = FAT32 (LBA, type 0C) from LBA 2048 (1 MiB) to the end of the image, label ET15C
    LBA 16..       SPL (eGON.BT0, out/spl.sunxi) - the only thing the BROM can boot from the card
    LBA 64..       LOADER (out/loader.app): mounts the FAT partition and starts 0:/ET15C/OS.BIN
    LBA 256..      raw copy of the OS (out/m3.app), used when OS.BIN is missing or damaged
    LBA 2040..2047 palette cache, settings (blank)
    partition      /ET15C/OS.BIN (= m3.app), /ET15C/EXPAND.FLG (first-boot expand marker), /README.TXT

Writing the image ERASES the whole card (balenaEtcher / Rufus in DD mode / dd). After the first boot the OS grows the partition to the
card size when the marker file is present (see fw/src/store.c, store_expand). Updates afterwards: copy a new OS.BIN to /ET15C/.

Usage: tools/mkimage.py [--spl out/spl.sunxi] [--loader out/loader.app] [--os out/m3.app] [-o out/et15c-sd.img] [--mib 64]
"""
import argparse
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.abspath(os.path.join(HERE, ".."))
sys.path.insert(0, os.path.join(FW, "tests"))
sys.path.insert(0, os.path.join(FW, "spl"))
import fatimg as F                                        # noqa: E402  (FAT32 writer shared with the offline tests)
import mkapp                                              # noqa: E402

LOADER_LBA, OS_LBA, PART_LBA = 64, 256, 2048
EXP_SLOT_LBA = 1024                                     # src/store.c: the expand parks a newer OS.BIN here - the raw copy must end below it
README = """ET15C thermal camera - custom firmware
======================================

INSTALL (first time, ERASES the whole SD card)
  Write et15c-sd.img to the card with balenaEtcher, Rufus (DD image mode) or:  dd if=et15c-sd.img of=/dev/sdX bs=1M
  Put the card in the camera and switch it on. The first start enlarges the partition to the size of the card.

UPDATE
  Copy the new OS.BIN to the folder ET15C on the card (card reader, or the camera's USB disk mode), replacing the old file.
  If OS.BIN is missing or damaged the camera starts the copy stored in the raw area of the card.

Файл ET15C/OS.BIN - система камери. Оновлення: скопіюйте новий OS.BIN у папку ET15C на картці.
"""


def dot_entries(fat, cl, parent):
    fat.add_entry(cl, b".          ", 0x10, cl, 0, nt=0)
    fat.add_entry(cl, b"..         ", 0x10, 0 if parent == 2 else parent, 0, nt=0)


def build(spl, loader, osapp, mib=64):
    total_sect = mib * 2048
    part_sect = total_sect - PART_LBA
    nclus = (part_sect - F.RESERVED) * 128 // 130
    while F.RESERVED + 2 * ((nclus + 2 + 127) // 128) + nclus > part_sect:
        nclus -= 1
    assert nclus >= 65525, "too small for FAT32"
    F.NCLUS = nclus
    F.FATSZ = (nclus + 2 + 127) // 128
    F.DATA0 = F.RESERVED + 2 * F.FATSZ
    F.TOTAL = part_sect
    d = F.new_card(0x4554_3135)
    b = bytearray(d[PART_LBA * 512:(PART_LBA + 1) * 512])
    b[71:82] = b"ET15C      "
    d[PART_LBA * 512:(PART_LBA + 1) * 512] = b
    # backup boot sector (BPB_BkBootSec = 6) like every formatter writes it
    d[(PART_LBA + 6) * 512:(PART_LBA + 7) * 512] = b
    fat = F.Fat(d)
    fat.add_entry(2, b"ET15C      ", 0x08, 0, 0, nt=0)         # volume label
    et = fat.mkdir(2, b"ET15C      ")
    dot_entries(fat, et, 2)
    fat.add_file(et, b"OS      BIN", osapp)
    fat.add_file(et, b"EXPAND  FLG", b"expand the partition to the card on the first start\r\n")
    fat.add_file(2, b"README  TXT", README.encode("utf-8"))
    assert len(spl) <= 8192 and spl[4:12] == b"eGON.BT0", "spl.sunxi is not an eGON image <= 8 KiB"
    d[16 * 512:16 * 512 + len(spl)] = spl
    ld = mkapp.decode_header(loader[:64])
    assert ld["hdr_crc_ok"] and ld["load"] == 0x80010000 and len(loader) <= (OS_LBA - LOADER_LBA) * 512, "loader image"
    d[LOADER_LBA * 512:LOADER_LBA * 512 + len(loader)] = loader
    od = mkapp.decode_header(osapp[:64])
    assert od["hdr_crc_ok"] and od["load"] == 0x80080000 and len(osapp) <= (EXP_SLOT_LBA - OS_LBA) * 512, "OS image: header + payload at most %d blocks (the first-boot expand parks a newer OS.BIN from LBA %d, R4)" % (EXP_SLOT_LBA - OS_LBA, EXP_SLOT_LBA)
    d[OS_LBA * 512:OS_LBA * 512 + len(osapp)] = osapp
    assert F.check_fs(d)
    return d


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    out = os.path.join(FW, "out")
    ap.add_argument("--spl", default=os.path.join(out, "spl.sunxi"))
    ap.add_argument("--loader", default=os.path.join(out, "loader.app"))
    ap.add_argument("--os", default=os.path.join(out, "m3.app"))
    ap.add_argument("-o", "--output", default=os.path.join(out, "et15c-sd.img"))
    ap.add_argument("--mib", type=int, default=64)
    a = ap.parse_args()
    d = build(open(a.spl, "rb").read(), open(a.loader, "rb").read(), open(a.os, "rb").read(), a.mib)
    open(a.output, "wb").write(d)
    print("%s: %d MiB, loader %d B, OS %d B" % (a.output, a.mib, os.path.getsize(a.loader), os.path.getsize(a.os)))


if __name__ == "__main__":
    main()
