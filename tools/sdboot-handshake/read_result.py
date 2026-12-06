#!/usr/bin/env python3
"""read_result.py - read and decode the results block written by the ET15C SD-boot image.

Online (device in FEL, the image has returned to FEL):
    python3 -I read_result.py                 # prints the exact commands first, then runs them
    python3 -I read_result.py --print-only    # only print the commands, run nothing
Offline:
    python3 -I read_result.py --dump result.bin   # decode a saved dump (0x880 bytes)

The block lives at SRAM 0xAC00..0xB47F (0x880 bytes).  Nothing here ever writes to the device:
only `sunxi-fel ver` and `sunxi-fel read`.
"""
import os
import struct
import subprocess
import sys

ADDR = 0xAC00
SIZE = 0x880
MAGIC = 0x31424453  # "SDB1"
HERE = os.path.dirname(os.path.abspath(__file__))
FEL = os.environ.get("SUNXI_FEL", "/home/d1st3f/et15c/sunxi-fel")

FLAGS = [
    (0, "TIMER_HW"), (1, "TIMER_SOFTWARE_FALLBACK"), (2, "APB_FROM_PLL_PERIPH(uncertain x2)"),
    (3, "BAUD_REFUSED"), (4, "TX_TIMEOUT"), (5, "EVENT_LOG_OVERFLOW"), (6, "FRAME_TABLE_OVERFLOW"),
    (7, "TXLOG_OVERFLOW"), (8, "BUDGET_EXCEEDED"), (9, "STATUS_BYTE_VALID"), (10, "CHARGING(S&0x20)"),
    (11, "LOW_BATTERY(S&0xF<=1)"), (12, "LAUNCH_FORCED(reason!=0x1998)"), (13, "WDT_WAS_ENABLED"),
    (14, "PE4_SET"), (15, "LAUNCH_SEQUENCE_RUN"), (16, "STOCK_WOULD_SHUT_DOWN(0x21(00))"),
    (17, "STOCK_WOULD_SHOW_CHARGE_SCREEN"), (18, "STRICT_SKIPPED_LAUNCH"), (19, "NO_0x23_SEEN"),
    (20, "CLOCKS_RAISED_BY_US"), (21, "PLL_LOCK_FAILED"),
]
STATUS = {0xAA: "RUNNING (never finished!)", 1: "DONE", 2: "ERR_BAUD (nothing transmitted)"}
BRANCH = {0: "not evaluated", 1: "LAUNCH (0x1998)", 2: "USB mode (0x0108)",
          3: "SHUTDOWN (no/zero 0x23)", 4: "OTHER"}
VARIANT = {0: "rec (listen only)", 1: "pe4 (PE4 high + listen)", 2: "queries (no launch)",
           3: "no21 (0x25 only)", 4: "full"}
MARKS = ["start", "uart_ready", "pe4_high", "q0x16_done", "q0x12_done", "q0x14_done", "q0x26_done",
         "reason_decided", "tx_0x25", "pe4_high_2", "tx_0x21", "end"]
STOCK_TX_FULL = bytes.fromhex(
    "aa551601000017"                      # 0x16(00)
    "aa551201000013"                      # 0x12(00)
    "aa551401000015"                      # 0x14(00)
    "aa552610" "0102030405060708090a0b0c0d0e0f00" "00ae"   # 0x26 challenge
    "aa552501010027"                      # 0x25(01)
    "aa552101010023")                     # 0x21(01)


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def s32(b, o):
    return struct.unpack_from("<i", b, o)[0]


def us(t):
    return t / 24.0


def decode(b):
    if len(b) < SIZE:
        raise ValueError("need %d bytes, got %d" % (SIZE, len(b)))
    if u32(b, 0) != MAGIC:
        raise ValueError("bad magic %08x (block not written, or overwritten by FEL?)" % u32(b, 0))
    d = {}
    g = lambda o: u32(b, o)
    d["version"], d["status"], d["flags"] = g(4), g(8), g(12)
    d["variant"], d["policy"], d["timing_pm"], d["reason_wait_ms"] = g(0x10), g(0x14), g(0x18), g(0x1C)
    d["cpu_hz"], d["ahb_hz"], d["apb_hz"], d["divisor"], d["baud_err_ppm"] = g(0x20), g(0x24), g(0x28), g(0x2C), s32(b, 0x30)
    names = ["pll_cpu", "pll_periph", "cpu_cfg", "ahb_apb", "gate2", "rst2", "pe_cfg0", "pe_pull0", "pe_data",
             "wdt_ctrl", "wdt_cfg", "wdt_mode", "e_sp", "e_lr", "e_cpsr", "e_sctlr", "x_fel_target", "t_total"]
    d["regs"] = {n: g(0x34 + 4 * i) for i, n in enumerate(names)}
    d["marks"] = [g(0x80 + 4 * i) for i in range(12)]
    d["reason"] = dict(first=g(0xB0), pre=g(0xB4), post=g(0xB8), count=g(0xBC), t_first=g(0xC0),
                       t_last=g(0xC4), int_min=g(0xC8), int_max=g(0xCC))
    d["branch"], d["stat_byte"], d["ver_u16"] = g(0xD0), g(0xD4), g(0xD8)
    d["rx_bytes"], d["rx_frames"], d["rx_badsum"], d["lsr_err"], d["key_frames"] = g(0xDC), g(0xE0), g(0xE4), g(0xE8), g(0xEC)
    d["last_key"], d["tx_bytes"], d["tx_frames"], d["ev_total"] = g(0xF0), g(0xF4), g(0xF8), g(0xFC)
    d["txlog_total"], d["frames_total"], d["ev_rx_dropped"] = g(0x100), g(0x104), g(0x108)
    d["post"] = dict(pll_cpu=g(0x110), pll_periph=g(0x114), cpu_cfg=g(0x118), ahb_apb=g(0x11C))
    d["slots"] = []
    for i in range(4):
        o = 0x180 + 0x40 * i
        req, tries, result, rcmd = b[o:o + 4]
        ln = g(o + 12)
        d["slots"].append(dict(req=req, tries=tries, result=result, reply_cmd=rcmd, t_tx=g(o + 4),
                               t_rx=g(o + 8), len=ln, frame=bytes(b[o + 16:o + 16 + min(6 + ln, 0x30)])))
    d["txlog"] = bytes(b[0x280:0x280 + min(d["txlog_total"], 0x80)])
    d["frames"] = []
    for i in range(min(d["frames_total"], 16)):
        o = 0x300 + 0x20 * i
        ln = b[o + 5]
        d["frames"].append(dict(ts=g(o), cmd=b[o + 4], len=ln, data=bytes(b[o + 8:o + 8 + min(ln, 24)])))
    d["events"] = []
    for i in range(min(d["ev_total"], 112)):
        o = 0x500 + 8 * i
        d["events"].append(dict(ts=g(o), type=b[o + 4], a=b[o + 5], b=b[o + 6], c=b[o + 7]))
    return d


def split_frames(stream):
    """split a byte stream into AA 55 frames; returns list of bytes"""
    out, i = [], 0
    while i + 6 <= len(stream):
        if stream[i] == 0xAA and stream[i + 1] == 0x55:
            n = 6 + stream[i + 3]
            out.append(bytes(stream[i:i + n]))
            i += n
        else:
            i += 1
    return out


def fmt(d):
    L = []
    P = L.append
    r = d["regs"]
    P("== ET15C SD-boot result ==  status=%s  variant=%s  policy=%s  timing=%d permille" % (
        STATUS.get(d["status"], hex(d["status"])), VARIANT.get(d["variant"], d["variant"]),
        "force" if d["policy"] else "strict", d["timing_pm"]))
    P("flags 0x%x: %s" % (d["flags"], ", ".join(n for bit, n in FLAGS if d["flags"] >> bit & 1) or "-"))
    P("clocks (used for the UART, after our raise if any): cpu=%d ahb=%d apb=%d Hz  uart divisor=%d  baud error=%+d ppm" % (
        d["cpu_hz"], d["ahb_hz"], d["apb_hz"], d["divisor"], d["baud_err_ppm"]))
    P("regs at entry: PLL_CPU=%08x PLL_PERIPH=%08x CPU_CFG=%08x AHB_APB=%08x GATE2=%08x RST2=%08x" % (
        r["pll_cpu"], r["pll_periph"], r["cpu_cfg"], r["ahb_apb"], r["gate2"], r["rst2"]))
    P("                  PE_CFG0=%08x PE_PULL0=%08x PE_DATA=%08x WDT ctrl/cfg/mode=%08x/%08x/%08x" % (
        r["pe_cfg0"], r["pe_pull0"], r["pe_data"], r["wdt_ctrl"], r["wdt_cfg"], r["wdt_mode"]))
    if d["flags"] >> 20 & 1:
        q = d["post"]
        P("regs after our clock raise: PLL_CPU=%08x PLL_PERIPH=%08x CPU_CFG=%08x AHB_APB=%08x" % (
            q["pll_cpu"], q["pll_periph"], q["cpu_cfg"], q["ahb_apb"]))
    P("entry: sp=%08x lr=%08x cpsr=%08x sctlr=%08x (V=%d) -> returned to FEL at %08x" % (
        r["e_sp"], r["e_lr"], r["e_cpsr"], r["e_sctlr"], r["e_sctlr"] >> 13 & 1, r["x_fel_target"]))
    P("total time inside the image: %.1f ms" % (us(r["t_total"]) / 1000))
    P("-- timeline (ms since start) --")
    for n, t in zip(MARKS, d["marks"]):
        if t or n == "start":
            P("   %-15s %9.3f" % (n, us(t) / 1000))
    P("-- 0x23 boot reason --  branch=%s" % BRANCH.get(d["branch"], d["branch"]))
    rs = d["reason"]
    P("   first=0x%04x  before-clear=0x%04x  after 50 ms re-read=0x%04x  frames=%d" % (
        rs["first"], rs["pre"], rs["post"], rs["count"]))
    if rs["count"]:
        P("   first at %.3f ms, last at %.3f ms" % (us(rs["t_first"]) / 1000, us(rs["t_last"]) / 1000))
        if rs["count"] > 1:
            P("   interval min/max = %.3f / %.3f ms" % (us(rs["int_min"]) / 1000, us(rs["int_max"]) / 1000))
    if d["flags"] >> 9 & 1:
        s = d["stat_byte"]
        P("-- 0x12 status byte 0x%02x: battery level %d, charging=%d, bit6=%d, bit7=%d" % (
            s, s & 15, s >> 5 & 1, s >> 6 & 1, s >> 7 & 1))
    P("-- queries --")
    res = {0: "not run", 1: "OK", 2: "TIMEOUT", 3: "reply rejected (value 0)"}
    for s in d["slots"]:
        if not s["req"]:
            continue
        P("   cmd 0x%02x: tries=%d %s  t_tx=%.3f ms t_rx=%.3f ms reply=%s" % (
            s["req"], s["tries"], res.get(s["result"], s["result"]), us(s["t_tx"]) / 1000,
            us(s["t_rx"]) / 1000, s["frame"].hex(" ") if s["len"] or s["result"] in (1, 3) else "-"))
    P("-- RX: %d bytes, %d valid frames, %d bad checksum, %d UART line errors, %d key frames --" % (
        d["rx_bytes"], d["rx_frames"], d["rx_badsum"], d["lsr_err"], d["key_frames"]))
    for f in d["frames"]:
        P("   %9.3f ms  cmd=0x%02x len=%d data=%s" % (us(f["ts"]) / 1000, f["cmd"], f["len"], f["data"].hex(" ")))
    if d["frames_total"] > 16:
        P("   ... %d more frames not stored (counts above are complete)" % (d["frames_total"] - 16))
    P("-- TX: %d frames, %d bytes --" % (d["tx_frames"], d["tx_bytes"]))
    for fr in split_frames(d["txlog"]):
        P("   " + fr.hex(" "))
    if d["variant"] == 4 and not d["flags"] >> 12 & 1 and d["txlog"] == STOCK_TX_FULL:
        P("   => TX stream equals the derived stock sequence 0x16,0x12,0x14,0x26,0x25(01),0x21(01) exactly")
    pe4 = [(e["ts"], e["a"]) for e in d["events"] if e["type"] == 3]
    if pe4:
        P("-- PE4 transitions --")
        for t, lv in pe4:
            P("   %9.3f ms  PE4=%d" % (us(t) / 1000, lv))
    if d["ev_rx_dropped"]:
        P("(event log: %d raw RX byte events dropped to keep room for TX/PE4/mark events; frames are in the table above)" % d["ev_rx_dropped"])
    return "\n".join(L)


def commands(out):
    return ["%s ver" % FEL, "%s read 0x%X 0x%X %s" % (FEL, ADDR, SIZE, out)]


def main(argv):
    out = "result.bin"
    if "--dump" in argv:
        path = argv[argv.index("--dump") + 1]
        print(fmt(decode(open(path, "rb").read())))
        return 0
    if "--out" in argv:
        out = argv[argv.index("--out") + 1]
    cmds = commands(out)
    print("commands:")
    for c in cmds:
        print("  " + c)
    if "--print-only" in argv:
        return 0
    for c in cmds:
        rc = subprocess.call(c.split())
        if rc:
            print("failed (%d): %s" % (rc, c), file=sys.stderr)
            return rc
    print(fmt(decode(open(out, "rb").read())))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
