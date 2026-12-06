#!/usr/bin/env python3
"""verify_stock.py - machine-check the stock-bootloader facts our image copies, against
analysis/perf/bl.asm / bl.bin (base 0x80000000).  Every row: VA, expected disassembly text, meaning.
Prints one line per fact; exit status 1 if any fact does not match."""
import re
import sys

ASM = "/home/d1st3f/et15c/analysis/perf/bl.asm"
BIN = "/home/d1st3f/et15c/analysis/perf/bl.bin"

FACTS = [
    # --- main sequence (bl:0x80000C70..0x80000DB0)
    (0x80000C70, "bl #0x80003ef8", "UART0 init: 0x80003EF8(port 0, clk, 115200, irq)"),
    (0x80000CC0, "bl #0x80005964", "PE4 pio_cfg(PE,4,func=r2,pull=r3)"),
    (0x80000CB0, "mov r3, #1", "PE4 pull = 1 (pull-up)"),
    (0x80000CB4, "mov r2, r3", "PE4 func = 1 (output)"),
    (0x80000CB8, "mov r1, #4", "PE4 pin number 4"),
    (0x80000CCC, "bl #0x800059e8", "PE4 set (DATA |= 1<<4)"),
    (0x80000D14, "bl #0x80000744", "queries 0x16 then 0x12"),
    (0x80000D18, "bl #0x80000500", "query 0x14"),
    (0x80000D20, "bl #0x80000678", "query 0x26"),
    (0x80000D34, "bl #0x80000a78", "battery gate"),
    (0x80000D78, "bl #0x80000ad8", "charge screen (only if S&0x20)"),
    (0x80000D8C, "mov r0, #0x32", "reason: delay_ms(50) after clearing"),
    (0x80000D94, "bl #0x8000444c", "delay_ms"),
    (0x80000D9C, "cmp r0, #0x108", "reason 0x108 -> USB path"),
    (0x80000DA4, "sub r1, r0, #0x1800", "reason 0x1800 + ..."),
    (0x80000DA8, "subs r1, r1, #0x198", "... + 0x198 = 0x1998 -> launch"),
    (0x80000DAC, "bleq #0x80000a00", "launch on 0x1998"),
    (0x80000E00, "mov r0, #0", "reason 0 -> 0x21(0) + hang"),
    (0x80000E04, "bl #0x800006f4", "send 0x21(r0)"),
    # --- frame senders
    (0x80000460, "mov r0, #0x16", "cmd 0x16"),
    (0x8000045C, "mov r1, #1", "len 1"),
    (0x800004C4, "mov r0, #0x12", "cmd 0x12"),
    (0x8000051C, "mov r0, #0x14", "cmd 0x14"),
    (0x80000690, "mov r1, #0x10", "0x26 len 16"),
    (0x80000694, "mov r0, #0x26", "cmd 0x26"),
    (0x8000069C, "mov r0, #0xa", "0x26: delay_ms(10) before waiting"),
    (0x80000710, "mov r0, #0x21", "cmd 0x21"),
    (0x80000738, "mov r0, #0x25", "cmd 0x25"),
    (0x80000330, "strb r1, [sp, #3]", "len byte"),
    (0x80000374, "bic r3, r3, #0x10000", "checksum is a 16-bit sum"),
    # --- reply wait (bl:0x800003BC)
    (0x800003C4, "mov r4, #0x32", "50 polls"),
    (0x800003C8, "mov r0, #2", "delay_ms(2) per poll"),
    # --- retry counts
    (0x800005F0, "cmp r5, #5", "0x14: 5 tries"),
    (0x80000DB4, "mov r0, #1", "USB path (0x108): 0x21(1) argument"),
    (0x80000DB8, "bl #0x800006f4", "USB path (0x108): send 0x21(1)"),
    # --- launch path bl:0x80000A00
    (0x80000A04, "mov r0, #1", "0x25(1) argument"),
    (0x80000A08, "bl #0x8000071c", "send 0x25"),
    (0x80000A10, "mov r3, #0", "PE4 pull = 0 (removed)"),
    (0x80000A14, "mov r2, #1", "PE4 func = 1"),
    (0x80000A20, "bl #0x80005964", "PE4 pio_cfg"),
    (0x80000A2C, "bl #0x800059e8", "PE4 set"),
    (0x80000A30, "bl #0x80006fb8", "WDT feed"),
    (0x80000A34, "mov r0, #0x1e", "30"),
    (0x80000A38, "bl #0x8000444c", "delay_ms(30)"),
    (0x80000A3C, "mov r0, #1", "0x21(1) argument"),
    (0x80000A40, "bl #0x800006f4", "send 0x21"),
    (0x80000A4C, "bl #0x800059fc", "PE4 clr"),
    (0x80000A50, "mov r0, #5", "5"),
    (0x80000A54, "bl #0x8000444c", "delay_ms(5)"),
    (0x80000A60, "bl #0x800059e8", "PE4 set"),
    # --- UART setup 0x80003EF8
    (0x80003F50, "bl #0x80005964", "PE0 cfg (func 5, pull 0)"),
    (0x80003F44, "mov r2, #5", "func 5"),
    (0x80003FE8, "mov r0, #0xa", "reset low for delay_ms(10)"),
    (0x80004014, "mov r2, #3", "IER = 3"),
    (0x80004024, "mov r2, #0x37", "FCR = 0x37"),
]
# the one fact that is data, not code: the 0x26 payload
PAYLOAD_OFF = 0x12E9C
PAYLOAD = bytes([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0])


def main():
    asm = {}
    for line in open(ASM):
        m = re.match(r"([0-9a-f]{8}) \[[0-9a-f]+\] [0-9a-f]{8} (.*)$", line.strip())
        if m:
            asm[int(m.group(1), 16)] = re.sub(r"\s+", " ", m.group(2).split(";")[0]).strip()
    bad = 0
    for va, text, why in FACTS:
        got = asm.get(va)
        ok = got == text
        print("%s %08x  %-26s %s" % ("ok  " if ok else "FAIL", va, text, why if ok else "%s (found %r)" % (why, got)))
        bad += not ok
    data = open(BIN, "rb").read()
    ok = data[PAYLOAD_OFF:PAYLOAD_OFF + 16] == PAYLOAD
    print("%s %08x  %-26s 0x26 payload 01..0F 00 in bl.bin@0x12E9C" % ("ok  " if ok else "FAIL", 0x80000000 + PAYLOAD_OFF, PAYLOAD.hex()))
    bad += not ok
    print("%d facts, %d mismatches" % (len(FACTS) + 1, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
