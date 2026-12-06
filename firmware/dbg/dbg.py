#!/usr/bin/env python3
"""ET15C FEL debug monitor - host side.

Writes a parameter block to DRAM, runs the monitor with `sunxi-fel exe`, reads the binary
log back and decodes it. Uses only these sunxi-fel commands: ver, write, read, exe,
readl, writel, hexdump, fill. Every command is printed before it runs; --dry-run prints
them without touching the device.

Typical session (see fw/dbg/README.md):
    ./dbg.py ver
    ./dbg.py stage-a
    ./dbg.py load
    ./dbg.py ping
    ./dbg.py all

The module is importable (tests/emu_dbg.py uses build_params() / decode_log() / format_log())
and does nothing on import.
"""
import argparse
import os
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
FW_DIR = os.path.abspath(os.path.join(HERE, ".."))
DEFAULT_FEL = "/home/d1st3f/et15c/sunxi-fel"
DEFAULT_BIN = os.path.join(FW_DIR, "out", "dbg.bin")
DEFAULT_STAGE_A = os.path.join(FW_DIR, "out", "dram_init.bin")
DEFAULT_SESSION = os.path.join(HERE, "session")

# ---- mirror of dbg.h (tests/emu_dbg.py checks these against the header) ----
DBG_CODE_BASE = 0x80100000
DBG_PARAM_ADDR = 0x80140000
DBG_PARAM_SIZE = 0x1000
DBG_LOG_ADDR = 0x80150000
DBG_LOG_MAX = 0x40000
DBG_STACK_TOP = 0x801A0000
DBG_PARAM_MAGIC = 0x50474244
DBG_LOG_MAGIC = 0x4C474244
DBG_IMAGE_MAGIC = 0x47424445
DBG_VERSION = 1
DBG_MAX_OPS = 16
DBG_OP_ARGS = 7
DBG_DATA_SIZE = 0x400
DBG_BUDGET_DEF = 5000
DBG_BUDGET_MAX = 8000
PARAM_DATA_OFF = 0x220
PARAM_LEN = PARAM_DATA_OFF + DBG_DATA_SIZE
STAGE_A_RESULT = 0xA000

OP_NOP, OP_SNAPSHOT, OP_AT32, OP_LINES, OP_TWI, OP_BB, OP_WATCH, OP_DELAY, OP_PINSET, \
    OP_TWI_RETRY, OP_UNPLUG, OP_SPIFRAME, OP_SENSORINIT = range(13)
OP_NAMES = {OP_NOP: "nop", OP_SNAPSHOT: "snapshot", OP_AT32: "at32", OP_LINES: "lines",
            OP_TWI: "twi", OP_BB: "bb", OP_WATCH: "watch", OP_DELAY: "delay",
            OP_PINSET: "pinset", OP_TWI_RETRY: "twi-retry", OP_UNPLUG: "unplug",
            OP_SPIFRAME: "spiframe", OP_SENSORINIT: "sensorinit"}
DBG_LCD_BASE = 0x80600000
DEFAULT_LCD_BIN = os.path.join(FW_DIR, "out", "dbg_lcd.bin")

R_OP_BEGIN, R_OP_END, R_REGBLK, R_SKIP, R_INFO = 0x01, 0x02, 0x03, 0x04, 0x05
R_UART_TX, R_UART_RX, R_AT32_FRAME, R_EVENT = 0x10, 0x11, 0x12, 0x13
R_LINE_STATIC, R_LINE_RISE, R_TL, R_TLCHG = 0x20, 0x21, 0x22, 0x23
R_TWI_STEP, R_TWI_SCAN, R_TWI_TRY = 0x30, 0x31, 0x32
R_BB_SCAN, R_XFER, R_WATCH, R_PINS, R_ERR = 0x40, 0x41, 0x50, 0x60, 0x7F
R_UNPLUG = 0x70
R_SPIFRAME = 0x72
# OP_UNPLUG flags (dbg_unplug.c)
UF_NO_HANDSHAKE, UF_NO_WAIT, UF_ABORT_TMO, UF_KEEP_PULL, UF_APP_PINS, UF_IFLG_W1, UF_KEY, \
    UF_NO_UNPLUG, UF_STOP_AFTER_LAUNCH = [1 << i for i in range(9)]
TRIGGERS = {0: "none (no wait)", 1: "USB unplugged (S&0x20 cleared)", 2: "Power key held",
            3: "TIMEOUT (no trigger)"}

ST_RUNNING, ST_OK, ST_BAD_PARAMS, ST_BUDGET, ST_TIMER_DEAD = 0xAA, 1, 2, 3, 5
STATUS_NAMES = {ST_RUNNING: "RUNNING(!)", ST_OK: "OK", ST_BAD_PARAMS: "BAD_PARAMS",
                ST_BUDGET: "BUDGET_EXCEEDED", ST_TIMER_DEAD: "TIMER2_DEAD"}
HF_LOG_FULL, HF_TIMER_OK = 1, 2
PF_TL_AUTO = 1
TL_MASK_DEF = (1 << 4) | (1 << 5) | (1 << 11) | (1 << 12)

RES_NAMES = {0: "OK", -1: "BAD_ARGS", -2: "BUDGET", -3: "LOG_FULL", -4: "FAIL"}

EV_NAMES = {0x01: "PE4 set", 0x02: "PE4 mode", 0x03: "AT32 step", 0x04: "AT32 no reply",
            0x05: "UART0 divisor", 0x06: "budget stop", 0x07: "UART TX stuck, LSR",
            0x10: "bit-bang recovery", 0x20: "delay ms", 0x30: "UNPLUG TRIGGER"}
SI_NAMES = {0: "answered", 1: "NO ANSWER (tolerated for 7D/02)", 2: "I2C error", 3: "invalid frame",
            4: "only other cls/sub frames came back"}
INFO_NAMES = {1: "cpu_hz", 2: "apb_hz", 3: "twi_hz", 4: "twi_ccr", 5: "bb_half_us"}

# TWI op flags (dbg_i2c.c)
TWI_F_SKIP_INIT, TWI_F_LCR_TEST, TWI_F_PROBE, TWI_F_SCAN, TWI_F_SCRIPT = 1, 2, 4, 8, 16
TWI_F_IFLG_W1, TWI_F_START_ONE, TWI_F_NO_STOPINI, TWI_F_NO_ABORT, TWI_F_KEEP_PINS = \
    32, 64, 128, 256, 512
BB_F_RECOVER, BB_F_SCAN, BB_F_SCRIPT, BB_F_PULL_OFF, BB_F_KEEP_PINS = 1, 2, 4, 8, 16

XS_NAMES = {0: "OK", 1: "ADDR_NACK", 2: "DATA_NACK", 3: "BUS_BUSY(SDA low before START)",
            4: "SCL_STUCK_LOW", 5: "START_FAIL(M_STA stuck)", 6: "INT_TIMEOUT",
            7: "SDA_MISMATCH(someone else drives SDA)", 8: "UNEXPECTED_STAT", 0xFF: "skipped"}

TWI_STAT_NAMES = {0x00: "bus error", 0x08: "START sent", 0x10: "rep. START", 0x18: "addr+W ACK",
                  0x20: "addr+W NACK", 0x28: "data ACK", 0x30: "data NACK", 0x38: "arb lost",
                  0x40: "addr+R ACK", 0x48: "addr+R NACK", 0x50: "rx ACK", 0x58: "rx NACK",
                  0xF8: "idle", 0xEE: "M_STA never cleared", 0xEF: "INT never set",
                  0xFF: "not attempted"}
TWI_STEP_NAMES = {0: "before", 1: "pins->func", 2: "gate+reset", 3: "soft reset",
                  4: "EN+CCR", 5: "STOP@init", 0x10: "LCR<-0x0F release", 0x11: "LCR<-0x0D SDA low",
                  0x12: "LCR<-0x0F release", 0x13: "LCR<-0x07 SCL low", 0x14: "LCR<-0x0F release",
                  0x15: "LCR<-0x0A manual off", 0x20: "START written", 0x21: "START result",
                  0x22: "address", 0x23: "STOP", 0x24: "soft-reset abort", 0x25: "data byte",
                  0x26: "read byte", 0x30: "end"}

AT32_TX_NAMES = {0x12: "status/battery?", 0x13: "time?", 0x14: "uuid?", 0x16: "version?",
                 0x21: "power ctl", 0x22: "led", 0x25: "boot ack", 0x26: "challenge"}
AT32_RX_NAMES = {0x01: "key", 0x02: "status", 0x03: "time", 0x04: "uuid", 0x06: "version",
                 0x23: "boot reason", 0x26: "challenge reply"}
BOOT_REASONS = {0x0000: "0 = no reason -> stock powers OFF (0x21(00))",
                0x1998: "0x1998 = normal power-on -> stock launches the app",
                0x0108: "0x0108 = USB/other mode -> stock does NOT launch the app"}

# PIO function table, Linux drivers/pinctrl/sunxi/pinctrl-suniv-f1c100s.c (v6.12);
# 0 = input, 1 = output, 6 = EINT on PD/PE/PF, 7 = IO disabled (reset state).
PIN_FUNCS = {
    'PA0': {2: 'rtp X1', 4: 'i2s BCLK', 5: 'uart1 RTS'},
    'PA1': {2: 'rtp X2', 4: 'i2s LRCK', 5: 'uart1 CTS'},
    'PA2': {2: 'rtp Y1', 3: 'pwm0', 4: 'i2s IN', 5: 'uart1 RX'},
    'PA3': {2: 'rtp Y2', 3: 'ir0 RX', 4: 'i2s OUT', 5: 'uart1 TX'},
    'PB0': {2: 'dram DQS0', 3: 'i2c1 SCK', 4: 'i2s BCLK', 5: 'uart1 RTS'},
    'PB1': {2: 'dram DQS1', 3: 'i2c1 SDA', 4: 'i2s LRCK', 5: 'uart1 CTS'},
    'PB2': {2: 'dram CKE', 3: 'pwm0', 4: 'i2s IN', 5: 'uart1 RX'},
    'PB3': {2: 'dram DDR_REF_D', 3: 'ir0 RX', 4: 'i2s OUT', 5: 'uart1 TX'},
    'PC0': {2: 'spi0 CLK'}, 'PC1': {2: 'spi0 CS'}, 'PC2': {2: 'spi0 MISO'},
    'PC3': {2: 'spi0 MOSI'},
    'PD0': {2: 'lcd D2', 3: 'i2c0 SDA', 4: 'rsb SDA'},
    'PD1': {2: 'lcd D3', 3: 'uart1 RTS'}, 'PD2': {2: 'lcd D4', 3: 'uart1 CTS'},
    'PD3': {2: 'lcd D5', 3: 'uart1 RX'}, 'PD4': {2: 'lcd D6', 3: 'uart1 TX'},
    'PD5': {2: 'lcd D7', 3: 'i2c1 SCK'}, 'PD6': {2: 'lcd D10', 3: 'i2c1 SDA'},
    'PD7': {2: 'lcd D11', 3: 'i2s MCLK'}, 'PD8': {2: 'lcd D12', 3: 'i2s BCLK'},
    'PD9': {2: 'lcd D13', 3: 'i2s LRCK'}, 'PD10': {2: 'lcd D14', 3: 'i2s IN'},
    'PD11': {2: 'lcd D15', 3: 'i2s OUT'},
    'PD12': {2: 'lcd D18', 3: 'i2c0 SCK', 4: 'rsb SCK'},
    'PD13': {2: 'lcd D19', 3: 'uart2 TX'}, 'PD14': {2: 'lcd D20', 3: 'uart2 RX'},
    'PD15': {2: 'lcd D21', 3: 'uart2 RTS', 4: 'i2c2 SCK'},
    'PD16': {2: 'lcd D22', 3: 'uart2 CTS', 4: 'i2c2 SDA'},
    'PD17': {2: 'lcd D23', 3: 'spdif OUT'}, 'PD18': {2: 'lcd CLK', 3: 'spi0 CS'},
    'PD19': {2: 'lcd DE', 3: 'spi0 MOSI'}, 'PD20': {2: 'lcd HSYNC', 3: 'spi0 CLK'},
    'PD21': {2: 'lcd VSYNC', 3: 'spi0 MISO'},
    'PE0': {2: 'csi HSYNC', 3: 'lcd D0', 4: 'i2c2 SCK', 5: 'uart0 RX'},
    'PE1': {2: 'csi VSYNC', 3: 'lcd D1', 4: 'i2c2 SDA', 5: 'uart0 TX'},
    'PE2': {2: 'csi PCLK', 3: 'lcd D8', 4: 'clk OUT'},
    'PE3': {2: 'csi D0', 3: 'lcd D9', 4: 'i2s BCLK', 5: 'rsb SCK'},
    'PE4': {2: 'csi D1', 3: 'lcd D16', 4: 'i2s LRCK', 5: 'rsb SDA'},
    'PE5': {2: 'csi D2', 3: 'lcd D17', 4: 'i2s IN'},
    'PE6': {2: 'csi D3', 3: 'pwm1', 4: 'i2s OUT', 5: 'spdif OUT'},
    'PE7': {2: 'csi D4', 3: 'uart2 TX', 4: 'spi1 CS'},
    'PE8': {2: 'csi D5', 3: 'uart2 RX', 4: 'spi1 MOSI'},
    'PE9': {2: 'csi D6', 3: 'uart2 RTS', 4: 'spi1 CLK'},
    'PE10': {2: 'csi D7', 3: 'uart2 CTS', 4: 'spi1 MISO'},
    'PE11': {2: 'clk0 OUT', 3: 'i2c0 SCK', 4: 'ir RX'},
    'PE12': {2: 'i2s MCLK', 3: 'i2c0 SDA', 4: 'pwm0'},
    'PF0': {2: 'mmc0 D1', 3: 'jtag MS', 4: 'ir0 MS'}, 'PF1': {2: 'mmc0 D0', 3: 'dgb0 DI'},
    'PF2': {2: 'mmc0 CLK', 3: 'uart0 TX'}, 'PF3': {2: 'mmc0 CMD', 3: 'jtag DO'},
    'PF4': {2: 'mmc0 D3', 3: 'uart0 TX'}, 'PF5': {2: 'mmc0 D2', 3: 'jtag CK', 4: 'pwm1'},
}
PORT_PINS = {'A': 4, 'B': 4, 'C': 4, 'D': 22, 'E': 13, 'F': 6}
PORTS = "ABCDEF"
PIO_BASE = 0x01C20800
CCU_BASE = 0x01C20000


def func_name(pin, f):
    if f == 0:
        return "in"
    if f == 1:
        return "out"
    if f == 7:
        return "off"
    if f == 6 and pin[1] in "DEF":
        return "eint"
    return PIN_FUNCS.get(pin, {}).get(f, "f%d?" % f)


def parse_pin(s):
    s = s.strip().upper()
    if len(s) < 3 or s[0] != 'P' or s[1] not in PORTS:
        raise ValueError("bad pin %r (expected e.g. PE11)" % s)
    port = PORTS.index(s[1])
    pin = int(s[2:])
    if pin >= PORT_PINS[s[1]]:
        raise ValueError("bad pin %r" % s)
    return port, pin


def pin_byte(s):
    port, pin = parse_pin(s)
    return (port << 5) | pin


def pin_str(b):
    return "P%s%d" % (PORTS[b >> 5], b & 31)


def pe_cfg(cfg0, cfg1, pin):
    return ((cfg0 >> (pin * 4)) & 0xF) if pin < 8 else ((cfg1 >> ((pin - 8) * 4)) & 0xF)


def pe_level(dat, cfg0, cfg1, pin):
    """PE level as text; 'n/a' when the pin is not GPIO (DATA undefined, F1C200s manual)."""
    f = pe_cfg(cfg0, cfg1, pin)
    v = (dat >> pin) & 1
    if f == 0:
        return str(v)
    if f == 1:
        return "o%d" % v
    return "n/a(%s)" % func_name("PE%d" % pin, f)


def lcr_text(lcr):
    if lcr == 0xFFFFFFFF:
        return "LCR n/a(TWI gated)"
    return "LCR=%02x(SCL=%d SDA=%d)" % (lcr & 0xFF, (lcr >> 5) & 1, (lcr >> 4) & 1)


# ======================================================================== params
class Params:
    """Builds the parameter block (struct dbg_params in dbg.h)."""

    def __init__(self, seq=1, budget_ms=DBG_BUDGET_DEF, tl_auto=True, tl_mask=0, log_max=0):
        self.seq = seq
        self.budget_ms = budget_ms
        self.flags = PF_TL_AUTO if tl_auto else 0
        self.tl_mask = tl_mask
        self.log_max = log_max
        self.ops = []
        self.data = bytearray()

    def add_data(self, b):
        while len(self.data) % 4:
            self.data.append(0)
        off = len(self.data)
        self.data.extend(b)
        if len(self.data) > DBG_DATA_SIZE:
            raise ValueError("parameter data area overflow (%d > %d bytes)" %
                             (len(self.data), DBG_DATA_SIZE))
        return off

    def op(self, op_id, *args):
        if len(self.ops) >= DBG_MAX_OPS:
            raise ValueError("too many ops in one run (max %d)" % DBG_MAX_OPS)
        a = [int(x) & 0xFFFFFFFF for x in args] + [0] * (DBG_OP_ARGS - len(args))
        if len(a) != DBG_OP_ARGS:
            raise ValueError("too many op args")
        self.ops.append((op_id, a))
        return self

    def pack(self):
        b = bytearray(PARAM_LEN)
        struct.pack_into("<8I", b, 0, DBG_PARAM_MAGIC, DBG_VERSION, self.seq, self.budget_ms,
                         len(self.ops), self.log_max, self.flags, self.tl_mask)
        for i, (op_id, a) in enumerate(self.ops):
            struct.pack_into("<8I", b, 0x20 + 32 * i, op_id, *a)
        b[PARAM_DATA_OFF:PARAM_DATA_OFF + len(self.data)] = self.data
        return bytes(b)


def build_params(ops, seq=1, budget_ms=DBG_BUDGET_DEF, tl_auto=True, tl_mask=0):
    """ops: list of (op_id, [args]) -> packed parameter block bytes."""
    p = Params(seq, budget_ms, tl_auto, tl_mask)
    for op_id, args in ops:
        p.op(op_id, *args)
    return p.pack()


# --- op argument helpers (encode exactly what dbg_*.c expects) ---
AT32_STEP_BITS = {"flush": 0x01, "16": 0x02, "12": 0x04, "14": 0x08, "26": 0x10,
                  "25": 0x20, "21": 0x40, "23": 0x80}
PE4_MODES = {"none": 0, "high": 1, "stock": 2, "launch": 3}


def at32_args(steps=("16", "12", "14", "26", "23"), pe4="stock", timeout_ms=100, tries=5,
              pre_ms=30, wait23_ms=500, listen_ms=200, zeros26=False, m2_tail=False,
              keep_pe4_pull=False, pd0=False, pe3=False, gap_ms=30, pulse_us=5000, div=0):
    sb = 0
    for s in steps:
        sb |= AT32_STEP_BITS[str(s).lower().replace("0x", "")]
    flags = (1 if zeros26 else 0) | (2 if m2_tail else 0) | (4 if keep_pe4_pull else 0) | \
        (8 if pd0 else 0) | (16 if pe3 else 0) | ((div & 0xFFFF) << 16)
    return [sb, PE4_MODES[pe4], (timeout_ms & 0xFFFF) | (tries << 16),
            (pre_ms & 0xFFFF) | (wait23_ms << 16), listen_ms, flags,
            (gap_ms & 0xFF) | (pulse_us << 8)]


PULL_CODES = {"off": 0, "up": 1, "down": 2}


def twi_pinarg(func=3, pull="up"):
    return (func & 0xF) | ({"up": 0, "off": 1, "down": 2}[pull] << 8)


def script_bytes(steps):
    """steps: list of ('W', addr, bytes) / ('R', addr, n) / ('D', ms) / ('U', us)."""
    out = bytearray()
    for st in steps:
        k = st[0]
        if k == 'W':
            data = bytes(st[2])
            if len(data) > 255:
                raise ValueError("write too long")
            out += bytes([ord('W'), st[1], len(data)]) + data
        elif k == 'R':
            out += bytes([ord('R'), st[1], st[2]])
        elif k in ('D', 'U'):
            out += bytes([ord(k), st[1] & 0xFF, (st[1] >> 8) & 0xFF])
        else:
            raise ValueError("bad script step %r" % (st,))
    return bytes(out)


def parse_script_token(tok):
    """'W70:AA F0 05' / 'R70:2' / 'D20' (ms) / 'U500' (us)."""
    tok = tok.strip()
    k = tok[0].upper()
    if k in "DU":
        return (k, int(tok[1:], 0))
    addr_s, _, rest = tok[1:].partition(":")
    addr = int(addr_s, 16)
    if k == 'W':
        data = bytes(int(x, 16) for x in rest.replace(",", " ").split())
        return ('W', addr, data)
    if k == 'R':
        return ('R', addr, int(rest, 0))
    raise ValueError("bad script token %r" % tok)


def sensor_frame(cls, sub, rw, data):
    """Xcore-over-I2C command frame (analysis/hwspec/sec_sensor.md §1.3), without the address."""
    body = bytes([0x36, cls, sub, rw]) + bytes(data)
    return bytes([0xAA, 0xF0, len(body)]) + body + bytes([sum(body) & 0xFF, 0xFF])


# ======================================================================== decode
class Rec:
    __slots__ = ("type", "t_us", "data")

    def __init__(self, t, t_us, data):
        self.type, self.t_us, self.data = t, t_us, data


class Log:
    def __init__(self):
        self.hdr = {}
        self.recs = []
        self.errors = []


def decode_log(buf):
    log = Log()
    if len(buf) < 0x40:
        log.errors.append("log shorter than header")
        return log
    f = struct.unpack_from("<16I", buf, 0)
    keys = ("magic", "version", "seq", "status", "used", "n_records", "ops_done", "elapsed_us",
            "entry_cpsr", "entry_sp", "entry_lr", "sctlr", "midr", "flags", "apb_hz", "cpu_hz")
    log.hdr = dict(zip(keys, f))
    if log.hdr["magic"] != DBG_LOG_MAGIC:
        log.errors.append("bad log magic 0x%08x (payload did not run / wrong address)" %
                          log.hdr["magic"])
        return log
    used = min(log.hdr["used"], len(buf))
    off = 0x40
    while off + 8 <= used:
        w0, t_us = struct.unpack_from("<II", buf, off)
        typ, ln = w0 & 0xFFFF, w0 >> 16
        if off + 8 + ln > used:
            log.errors.append("truncated record at +0x%x" % off)
            break
        log.recs.append(Rec(typ, t_us, bytes(buf[off + 8:off + 8 + ln])))
        off += 8 + ((ln + 3) & ~3)
    if len(log.recs) != log.hdr["n_records"]:
        log.errors.append("record count mismatch: header %d, parsed %d" %
                          (log.hdr["n_records"], len(log.recs)))
    return log


def u32s(b):
    return struct.unpack("<%dI" % (len(b) // 4), b[:len(b) // 4 * 4])


class Facts:
    """Machine-readable results collected while formatting (used by the diagnosis)."""

    def __init__(self):
        self.lines = []        # (label, pin, nopull, up, down)
        self.rise = []         # (label, pin, pull, low_drv, first_us)
        self.lcr = []          # (label, step, lcr)
        self.twi_start = []    # (label, stat)
        self.bb_scan = []      # (label, {code: count}, acks)
        self.xfers = []        # (label, engine, addr, rw, status, data)
        self.watch = []        # (label, mask, per-pin dict)
        self.boot_reason = []
        self.status_bytes = []
        self.at32_rx_frames = 0
        self.at32_timeouts = []
        self.retry = []        # (label, attempt, t_us, stat_start, stat_addr, gpio)
        self.sctlr = None
        self.snap_warnings = []
        self.tl = []           # (label, t_us, tag, pe11, pe12, pe5, pe4, lcr)
        self.unplug = []       # dicts from R_UNPLUG


SPI_REG_NAMES = ["+00", "GCR", "TCR", "+0C", "IER", "ISR", "FCR", "FSR", "WCR", "CCR", "+28", "+2C",
                 "MBC", "MTC", "BCC", "+3C"]


def format_spiframe(t, d):
    """R_SPIFRAME (dbg_spi.c): 24 x u32, hdr rx[32], samples 64 / 32 / 16 / 16 bytes"""
    w = struct.unpack_from("<24I", d, 0)
    o = 96
    hdr, o = d[o:o + 32], o + 32
    s0, o = d[o:o + 64], o + 64
    s1, o = d[o:o + 32], o + 32
    s2, o = d[o:o + 16], o + 16
    s3 = d[o:o + 16]
    tmo = [n for b, n in ((1, "PE5 strobe never came"), (2, "header phase timed out"),
                          (4, "payload receive timed out")) if w[9] & b]
    out = ["  [%s] SPI1 FRAME: %s, len 0x%x, received %d (0x%x), SCLK %.1f MHz (AHB %.0f MHz, n=%d), "
           "FCR RX-DMA bit %s" % (t, "NDMA" if w[0] & 1 else "PIO", w[1], w[2], w[2], w[4] / 1e6,
                                  w[20] / 1e6, w[3],
                                  "24 (TX, old fw)" if w[0] & 4 else "8 (stock)" if w[0] & 1 else "off"),
           "        timing: PE5 strobe after %d us, header phase %d us, payload %d us%s" % (
               w[5], w[7], w[8], ("  -> " + "; ".join(tmo)) if tmo else "  (no timeouts)"),
           "        after: DMA_PEND=%08x NDMA1_CFG=%08x NDMA1_BC=%08x SPI FSR=%08x ISR=%08x TCR=%08x "
           "FCR=%08x GCR=%08x CCR=%08x" % (w[10], w[11], w[12], w[13], w[14], w[15], w[16], w[17], w[18]),
           "        header rx (E1 phase): " + hdr.hex(" "),
           "        data[0x000..0x03F]: " + s0.hex(" "),
           "        data[0x470..0x48F]: " + s1.hex(" "),
           "        data[0x1600..0x160F]: " + s2.hex(" "),
           "        data[0x19600..0x1960F]: " + s3.hex(" ")]
    if w[2] >= 0x48C:
        ta, tb = struct.unpack_from("<ff", s1, 0)
        out.append("        header floats @0x470/0x474: T_A=%.2f T_B=%.2f" % (ta, tb))
    return out


def analyze_frame(buf):
    """quick sanity of a saved frame (sec_sensor.md 1.8)"""
    n = len(buf)
    out = ["  saved frame: %d bytes, %d distinct byte values, %.1f%% zero, %.1f%% 0xFF" % (
        n, len(set(buf)), 100.0 * buf.count(0) / max(n, 1), 100.0 * buf.count(0xFF) / max(n, 1))]
    if n >= 0x1600 + 0xC0C4:
        c = [struct.unpack_from("<H", buf, 0x1600 + o)[0] for o in (0xBF40, 0xBF42, 0xC0C0, 0xC0C2)]
        raw = sum(c) // 4
        out.append("  centre 2x2 raw %s -> T = %.1f C ((raw - 3200) / 64)" % (c, (raw - 3200) / 64.0))
    if n >= 0x48C:
        ta, tb = struct.unpack_from("<ff", buf, 0x470)
        out.append("  header T_A=%.2f T_B=%.2f" % (ta, tb))
    return out


def tl_tag_name(tag):
    k, v = tag & 0xFF00, tag & 0xFF
    if k == 0x0100:
        return "op#%d begin" % v
    if k == 0x0200:
        return "op#%d end" % v
    if k == 0x0300:
        return "before %s" % ("flush" if (tag & 0x1FF) == 0x100 else "0x%02X" % v)
    if k == 0x0400:
        return "after %s" % ("flush" if (tag & 0x1FF) == 0x100 else "0x%02X" % v)
    if k == 0x0500:
        return "PE4:=%d" % v
    if k == 0x0600:
        return {0xD0: "PD0:=1 out", 0xE3: "PE3:=in"}.get(v, "pinset #%d" % v)
    if k == 0x0700:
        return "twi step %d" % v
    if k == 0x0800:
        return "after launch +%dms" % (v * 100)
    return "tag 0x%x" % tag


def fmt_regblk(base, vals, out, facts):
    if base == PIO_BASE and len(vals) >= 54:
        for p in range(6):
            r = vals[p * 9:(p + 1) * 9]
            cfg = r[0:4]
            dat, drv0, drv1, pul0, pul1 = r[4], r[5], r[6], r[7], r[8]
            pins = []
            for n in range(PORT_PINS[PORTS[p]]):
                name = "P%s%d" % (PORTS[p], n)
                fnc = (cfg[n >> 3] >> ((n & 7) * 4)) & 0xF
                pl = ((pul0 if n < 16 else pul1) >> ((n & 15) * 2)) & 3
                pins.append("%s=%s%s%s" % (name, func_name(name, fnc),
                                           {0: "", 1: "^", 2: "v", 3: "?"}[pl],
                                           ":%d" % ((dat >> n) & 1) if fnc in (0, 1) else ""))
                if PIN_FUNCS.get(name, {}).get(fnc, "").startswith("i2c0") and \
                        name not in ("PE11", "PE12"):
                    facts.snap_warnings.append("%s is muxed to %s: a second TWI0 pin group "
                                               "is active" % (name, PIN_FUNCS[name][fnc]))
            out.append("    port %s: CFG=%s DAT=%08x DRV=%08x/%08x PULL=%08x/%08x" %
                       (PORTS[p], " ".join("%08x" % c for c in cfg), dat, drv0, drv1, pul0, pul1))
            out.append("      " + " ".join(pins) + "   (^ pull-up, v pull-down, :level)")
        pe = vals[4 * 9:5 * 9]
        for n in (11, 12):
            f = (pe[1] >> ((n - 8) * 4)) & 0xF
            if f not in (0, 3):
                facts.snap_warnings.append("PE%d function is %s" % (n, func_name("PE%d" % n, f)))
        return
    if base == CCU_BASE and len(vals) >= 27:
        out.append("    PLL_CPU=%08x PLL_PERIPH=%08x CPU_CFG=%08x AHB_APB=%08x" %
                   (vals[0], vals[10], vals[20], vals[21]))
        out.append("    BUS_GATE0=%08x GATE1=%08x GATE2=%08x (TWI0 gate=%d, UART0 gate=%d)" %
                   (vals[24], vals[25], vals[26], (vals[26] >> 16) & 1, (vals[26] >> 20) & 1))
        return
    if base == CCU_BASE + 0x2C0 and len(vals) >= 5:
        out.append("    BUS_RST0=%08x RST1=%08x RST2=%08x (TWI0 out of reset=%d, UART0=%d)" %
                   (vals[0], vals[1], vals[4], (vals[4] >> 16) & 1, (vals[4] >> 20) & 1))
        return
    if base == 0x01C27000 and len(vals) >= 9:
        out.append("    TWI0 ADDR=%x XADDR=%x DATA=%x CNTR=%02x STAT=%02x(%s) CCR=%02x SRST=%x "
                   "EFR=%x %s" % (vals[0], vals[1], vals[2], vals[3], vals[4],
                                  TWI_STAT_NAMES.get(vals[4], "?"), vals[5], vals[6], vals[7],
                                  lcr_text(vals[8])))
        return
    for i in range(0, len(vals), 8):
        out.append("    %08x: %s" % (base + 4 * i, " ".join("%08x" % v for v in vals[i:i + 8])))


def at32_frame_text(cmd, data, facts):
    name = AT32_RX_NAMES.get(cmd, "?")
    s = "cmd 0x%02X (%s) len %d: %s" % (cmd, name, len(data), data.hex(" "))
    if cmd == 0x02 and data:
        S = data[0]
        facts.status_bytes.append(S)
        s += "  -> S=0x%02X battery level %d, CHARGING/USB (S&0x20)=%d, bit6=%d" % (
            S, S & 0x0F, (S >> 5) & 1, (S >> 6) & 1)
    elif cmd == 0x23 and len(data) >= 2:
        r = (data[0] << 8) | data[1]
        facts.boot_reason.append(r)
        s += "  -> BOOT REASON %s" % BOOT_REASONS.get(r, "0x%04X (unknown)" % r)
    elif cmd == 0x06 and len(data) >= 2:
        s += "  -> version 0x%04X" % ((data[0] << 8) | data[1])
    elif cmd == 0x01 and len(data) >= 2:
        s += "  -> key code 0x%04X" % ((data[0] << 8) | data[1])
    return s


def at32_banner(log):
    """One line with the AT32 state seen in this log (printed first, before anything else)."""
    S = reason = None
    asked = False
    for r in log.recs:
        if r.type == R_OP_BEGIN and u32s(r.data)[1] in (OP_AT32, OP_UNPLUG):
            asked = True
        if r.type == R_AT32_FRAME and r.data[4]:
            cmd, data = r.data[2], r.data[8:8 + r.data[3]]
            if cmd == 0x02 and data:
                S = data[0]
            if cmd == 0x23 and len(data) >= 2:
                reason = (data[0] << 8) | data[1]
        if r.type == R_UNPLUG:
            w = struct.unpack_from("<6i", r.data, 0)
            if w[3] >= 0:
                S = w[3]
            if w[5] >= 0:
                reason = w[5]
    if not asked and S is None and reason is None:
        return None
    s = "  >>> AT32: "
    s += ("S=0x%02X battery %d, USB/CHARGING (S&0x20)=%d" % (S, S & 0xF, (S >> 5) & 1)
          if S is not None else "no 0x02 status frame")
    s += " | boot reason " + (BOOT_REASONS.get(reason, "0x%04X (unknown)" % reason)
                              if reason is not None else "NOT RECEIVED (no 0x23 frame)")
    if S is not None and S & 0x20:
        s += "\n  >>> AT32 reports USB/charging: the module is probably unpowered in this state " \
             "(README §6, unplug experiment)"
    return s


def format_log(log, label="", facts=None):
    """Return (text, facts)."""
    facts = facts or Facts()
    out = []
    if log.hdr.get("magic") == DBG_LOG_MAGIC:
        ban = at32_banner(log)
        if ban:
            out.append(ban)
    h = log.hdr
    if log.errors and not h.get("magic") == DBG_LOG_MAGIC:
        return "\n".join("  ERROR: " + e for e in log.errors), facts
    facts.sctlr = h["sctlr"]
    out.append("  header: status=%s ops_done=%d records=%d used=%d B elapsed=%.1f ms%s%s" % (
        STATUS_NAMES.get(h["status"], "0x%x" % h["status"]), h["ops_done"], h["n_records"],
        h["used"], h["elapsed_us"] / 1000.0,
        "" if h["flags"] & HF_TIMER_OK else "  TIMER2 NOT RUNNING",
        "  LOG FULL" if h["flags"] & HF_LOG_FULL else ""))
    out.append("  entry: CPSR=%08x SP=%08x LR=%08x SCTLR=%08x (MMU=%d D$=%d I$=%d V=%d) "
               "MIDR=%08x CPU=%d MHz APB=%d MHz" % (
                   h["entry_cpsr"], h["entry_sp"], h["entry_lr"], h["sctlr"], h["sctlr"] & 1,
                   (h["sctlr"] >> 2) & 1, (h["sctlr"] >> 12) & 1, (h["sctlr"] >> 13) & 1,
                   h["midr"], h["cpu_hz"] // 1000000, h["apb_hz"] // 1000000))
    if h["sctlr"] & 0x1005:
        out.append("  WARNING: BROM runs with MMU/caches on (SCTLR=%08x); re-uploading different "
                   "code to the same address needs a power cycle" % h["sctlr"])
    for e in log.errors:
        out.append("  ERROR: " + e)
    cur_op = None
    for r in log.recs:
        t = "%9.3f ms" % (r.t_us / 1000.0)
        d = r.data
        if r.type == R_OP_BEGIN:
            w = u32s(d)
            cur_op = w[1]
            out.append("  [%s] op#%d %s args=%s" % (t, w[0], OP_NAMES.get(w[1], "?%d" % w[1]),
                                                     " ".join("%x" % a for a in w[2:])))
        elif r.type == R_OP_END:
            w = u32s(d)
            res = struct.unpack("<i", d[8:12])[0]
            out.append("  [%s] op#%d %s -> %s (%.1f ms)" % (
                t, w[0], OP_NAMES.get(w[1], "?"), RES_NAMES.get(res, str(res)), w[3] / 1000.0))
        elif r.type == R_REGBLK:
            w = u32s(d)
            out.append("  [%s] regs @%08x x%d" % (t, w[0], w[1]))
            fmt_regblk(w[0], w[2:2 + w[1]], out, facts)
        elif r.type == R_SKIP:
            w = u32s(d)
            out.append("  [%s] skipped @%08x (bus gate off or held in reset)" % (t, w[0]))
        elif r.type == R_INFO and 0x100 < u32s(d)[0] <= 0x114:
            w = u32s(d)
            code, L, d0, polls = w[1] & 0xFF, (w[1] >> 8) & 0xFF, (w[1] >> 16) & 0xFF, w[1] >> 24
            out.append("  [%s] init step %2d: %-34s L=%d data0=0x%02x polls=%d" % (
                t, w[0] - 0x100, SI_NAMES.get(code, code), L, d0, polls))
        elif r.type == R_INFO and u32s(d)[0] == 0x1FE:
            out.append("  [%s] init stopped by the time budget, next step is %d" % (t, u32s(d)[1]))
        elif r.type == R_SPIFRAME:
            out.extend(format_spiframe(t, d))
        elif r.type == R_INFO:
            w = u32s(d)
            out.append("  [%s] %s = %d (0x%x)" % (t, INFO_NAMES.get(w[0], "info%d" % w[0]),
                                                  w[1], w[1]))
        elif r.type == R_EVENT:
            w = u32s(d)
            name = EV_NAMES.get(w[0], "event 0x%x" % w[0])
            val = w[1]
            if w[0] == 0x03:
                vs = "64x00 flush" if val == 0x100 else "0x%02X %s" % (
                    val, AT32_TX_NAMES.get(val, "wait boot reason" if val == 0x23 else ""))
            elif w[0] == 0x04:
                vs = "0x%02X" % val
                facts.at32_timeouts.append(val)
            elif w[0] == 0x10:
                vs = "before SDA=%d SCL=%d, after SDA=%d SCL=%d, %d clocks" % (
                    (val >> 9) & 1, (val >> 8) & 1, (val >> 1) & 1, val & 1, val >> 16)
            else:
                vs = str(val)
            out.append("  [%s] %s: %s" % (t, name, vs))
        elif r.type == R_UART_TX:
            cmd = d[2] if len(d) > 3 and d[0] == 0xAA else None
            out.append("  [%s] AT32 <- %s%s" % (t, d.hex(" ") if len(d) <= 24 else
                                                "%d bytes (%s...)" % (len(d), d[:8].hex(" ")),
                                                "  (%s)" % AT32_TX_NAMES.get(cmd, "")
                                                if cmd is not None else ""))
        elif r.type == R_UART_RX:
            ents = [struct.unpack_from("<II", d, i) for i in range(0, len(d), 8)]
            bad = [e for e in ents if (e[1] >> 8) & 0x1E]
            out.append("  [%s] AT32 -> %d bytes @%.3f..%.3f ms: %s%s" % (
                t, len(ents), ents[0][0] / 1000.0, ents[-1][0] / 1000.0,
                " ".join("%02x" % (e[1] & 0xFF) for e in ents),
                "  (%d with LSR errors)" % len(bad) if bad else ""))
        elif r.type == R_AT32_FRAME:
            ok = d[4]
            data = d[8:8 + d[3]]
            if ok:
                facts.at32_rx_frames += 1
            out.append("  [%s] AT32 frame %s: %s" % (t, "OK" if ok else "BAD CHECKSUM",
                                                     at32_frame_text(d[2], data, facts)))
        elif r.type == R_TL:
            w = u32s(d)
            tag, dat, c0, c1, lcr = w[0], w[1], w[2], w[3], w[5]
            lv = {p: pe_level(dat, c0, c1, p) for p in (4, 5, 11, 12)}
            facts.tl.append((label, r.t_us, tag, lv[11], lv[12], lv[5], lv[4], lcr))
            out.append("  [%s] TL %-16s PE11=%s PE12=%s PE5=%s PE4=%s %s" % (
                t, tl_tag_name(tag), lv[11], lv[12], lv[5], lv[4],
                lcr_text(lcr) if lcr != 0xFFFFFFFF else ""))
        elif r.type == R_TLCHG:
            for i in range(0, len(d), 8):
                tu, dat = struct.unpack_from("<II", d, i)
                out.append("  [%9.3f ms] TL change: PE11=%d PE12=%d PE5=%d PE4=%d (raw DAT)" % (
                    tu / 1000.0, (dat >> 11) & 1, (dat >> 12) & 1, (dat >> 5) & 1,
                    (dat >> 4) & 1))
        elif r.type == R_LINE_STATIC:
            port, pin = d[0], d[1]
            name = "P%s%d" % (PORTS[port], pin)
            facts.lines.append((label, name, d[2], d[3], d[4]))
            out.append("  [%s] %s static (as GPIO input): pull-off=%d pull-up=%d pull-down=%d"
                       "   [was %s pull=%d]  -> %s" % (
                           t, name, d[2], d[3], d[4], func_name(name, d[5]), d[6],
                           interpret_static(d[2], d[3], d[4])))
        elif r.type == R_LINE_RISE:
            port, pin, pull, low = d[0], d[1], d[2], d[3]
            hold, first, n = struct.unpack_from("<III", d, 4)
            name = "P%s%d" % (PORTS[port], pin)
            first_us = None if first == 0xFFFFFFFF else first / 24.0
            facts.rise.append((label, name, pull, low, first_us))
            samples = [struct.unpack_from("<III", d, 16 + 12 * i) for i in range(n)]
            out.append("  [%s] %s rise, %s, held low %d us (read %d while driven): first '1' "
                       "after %s" % (t, name, "pull-up" if pull else "no pull", hold, low,
                                     "NEVER (>5 ms)" if first_us is None else
                                     "%.2f us" % first_us))
            out.append("        level vs time: " + "  ".join(
                "%gus=%d" % (s[0], s[2]) for s in samples))
        elif r.type == R_TWI_STEP:
            w = u32s(d)
            step = w[0]
            if step in range(0x10, 0x16):
                facts.lcr.append((label, step, w[3]))
            if step == 0x21:
                pass
            fl = []
            if w[9] & 1:
                fl.append("TIMEOUT(bit never self-cleared)")
            if w[9] & 2:
                fl.append("INT TIMEOUT")
            if step in range(0x10, 0x16):
                out.append("  [%s] TWI LCR wrote 0x%02x -> read %s" % (t, w[8], lcr_text(w[3])))
            elif w[1] == 0xFFFFFFFF:
                out.append("  [%s] TWI %-18s (block gated/not yet clocked) PE_DAT=%08x "
                           "PE_CFG1=%08x" % (t, TWI_STEP_NAMES.get(step, step), w[6], w[7]))
            else:
                out.append("  [%s] TWI %-18s CNTR=%02x STAT=%02x(%s) %s CCR=%02x wait=%.1fus %s" % (
                    t, TWI_STEP_NAMES.get(step, "0x%x" % step), w[1], w[2],
                    TWI_STAT_NAMES.get(w[2], "?"), lcr_text(w[3]), w[4], w[8] / 24.0,
                    " ".join(fl)))
        elif r.type == R_TWI_SCAN:
            lo, hi = d[0], d[1]
            res = {}
            for a in range(lo, hi + 1):
                st, sa = d[4 + 2 * (a - lo)], d[5 + 2 * (a - lo)]
                res.setdefault((st, sa), []).append(a)
            out.append("  [%s] TWI scan 0x%02x..0x%02x:" % (t, lo, hi))
            for (st, sa), addrs in sorted(res.items()):
                out.append("        start=%02x(%s) addr=%02x(%s): %s" % (
                    st, TWI_STAT_NAMES.get(st, "?"), sa, TWI_STAT_NAMES.get(sa, "?"),
                    addr_ranges(addrs)))
        elif r.type == R_TWI_TRY:
            w = u32s(d)
            gpio = "SCL=%d SDA=%d" % (w[6] & 1, (w[6] >> 1) & 1) if w[6] != 0xFF else "-"
            facts.retry.append((label, w[0], w[1], w[2], w[3], w[6]))
            out.append("  [%s] TWI try #%d: START=%02x(%s) addr=%02x(%s) GPIO %s, before %s%s" % (
                t, w[0], w[2], TWI_STAT_NAMES.get(w[2], "?"), w[3], TWI_STAT_NAMES.get(w[3], "?"),
                gpio, lcr_text(w[4]), ", at failure " + lcr_text(w[5])
                if w[5] != 0xFFFFFFFF else ""))
        elif r.type == R_BB_SCAN:
            lo, hi = d[0], d[1]
            groups = {}
            acks = []
            maxst = 0
            for a in range(lo, hi + 1):
                e = d[4 + 8 * (a - lo):12 + 8 * (a - lo)]
                code = e[1]
                groups.setdefault(code, []).append(a)
                if code == 0:
                    acks.append(a)
                maxst = max(maxst, e[4] | (e[5] << 8))
            facts.bb_scan.append((label, {k: len(v) for k, v in groups.items()}, acks))
            out.append("  [%s] bit-bang scan 0x%02x..0x%02x (max SCL stretch %d us):" % (
                t, lo, hi, maxst))
            for code, addrs in sorted(groups.items()):
                out.append("        %-40s %s" % (XS_NAMES.get(code, "code %d" % code),
                                                 addr_ranges(addrs)))
            last = d[4 + 8 * (hi - lo):12 + 8 * (hi - lo)]
            out.append("        lines after last STOP: SDA=%d SCL=%d" % (last[6], last[7]))
        elif r.type == R_XFER:
            eng, addr, rw, stt, nreq, ndone, hs, ha = d[0:8]
            nack, stretch = struct.unpack_from("<II", d, 8)
            data = d[16:16 + nreq]
            facts.xfers.append((label, eng, addr, rw, stt, data[:ndone] if rw else data))
            out.append("  [%s] %s %s 0x%02x %s: %s, done %d/%d%s%s stretch=%dus  %s" % (
                t, "TWI" if eng == 0 else "BB ", "R" if rw else "W", addr,
                ("n=%d" % nreq), XS_NAMES.get(stt, stt), ndone, nreq,
                (" hw START=%02x addr=%02x" % (hs, ha)) if eng == 0 else
                (" mismatch-bits=%02x" % ha if stt == 7 else ""),
                (" nack@%x" % nack) if nack else "", stretch,
                data[:ndone].hex(" ") if rw else data.hex(" ")))
        elif r.type == R_WATCH:
            w = u32s(d[:32])
            mask, pull, dur, samples, d0, d1, nchg, nlog = w
            out.append("  [%s] watch PE mask=%04x pull=%s %.1f ms, %d samples (%.2f us/sample), "
                       "%d changes, DAT %08x -> %08x" % (
                           t, mask, {0: "off", 1: "up", 2: "down"}.get(pull, pull), dur / 1000.0,
                           samples, dur / max(samples, 1), nchg, d0, d1))
            off = 32
            per = {}
            for p in range(13):
                if not (mask >> p) & 1:
                    continue
                q = u32s(d[off:off + 28])
                off += 28
                per[q[0]] = q
                fmt = lambda v: "-" if v in (0xFFFFFFFF, 0) else "%.1fus" % (v / 24.0)
                out.append("        PE%-2d start=%d end=%d rises=%d falls=%d high %s..%s "
                           "low %s..%s" % (q[0], (d0 >> q[0]) & 1, (d1 >> q[0]) & 1, q[1], q[2],
                                           fmt(q[3]), fmt(q[4]), fmt(q[5]), fmt(q[6])))
                if q[1] + q[2] >= 2 and q[5] not in (0, 0xFFFFFFFF):
                    period = (q[5] + q[3]) / 24.0 if q[3] != 0xFFFFFFFF else 0
                    if period:
                        out.append("             ~%.1f Hz if periodic" % (1e6 / period))
            facts.watch.append((label, mask, per, d0, d1))
            evs = [struct.unpack_from("<II", d, off + 8 * i) for i in range(nlog)]
            if evs:
                out.append("        first changes: " + "  ".join(
                    "%.1fus:%04x" % (e[0] / 24.0, e[1] & mask) for e in evs[:16]))
        elif r.type == R_PINS:
            w = u32s(d)
            out.append("  [%s] PE after op: PE11=%s PE12=%s PE5=%s PE4=%s (CFG0=%08x CFG1=%08x "
                       "DAT=%08x PULL0=%08x)" % (
                           t, pe_level(w[2], w[0], w[1], 11), pe_level(w[2], w[0], w[1], 12),
                           pe_level(w[2], w[0], w[1], 5), pe_level(w[2], w[0], w[1], 4),
                           w[0], w[1], w[2], w[3]))
        elif r.type == R_UNPLUG:
            w = struct.unpack_from("<2I4i8Ii", r.data, 0)
            keys = ("flags", "trigger", "s_first", "s_last", "r_first", "r_last", "t_trigger_ms",
                    "t_launch_ms", "t_ack_ms", "attempts", "last_start", "last_addr",
                    "lines_end", "pe5_edges", "id_len")
            u = dict(zip(keys, w))
            u["id"] = r.data[60:60 + 48]
            facts.unplug.append(u)
            sx = lambda v: "none" if v < 0 else "0x%02X" % v
            rx = lambda v: "none" if v < 0 else "0x%04X" % v
            out.append("  [%s] UNPLUG SUMMARY: trigger=%s at %.1f s, launched=%s at %.1f s" % (
                t, TRIGGERS.get(u["trigger"], u["trigger"]), u["t_trigger_ms"] / 1000.0,
                "yes" if u["flags"] & 4 else "no", u["t_launch_ms"] / 1000.0))
            out.append("        AT32 S %s -> %s, boot reason %s -> %s" % (
                sx(u["s_first"]), sx(u["s_last"]), rx(u["r_first"]), rx(u["r_last"])))
            out.append("        TWI: %s after %d attempts (last START=%02x addr=%02x); lines at end "
                       "of timeline SCL=%d SDA=%d; PE5 edges in 1 s: %d" % (
                           ("ACK %.1f s after launch" % (u["t_ack_ms"] / 1000.0))
                           if u["flags"] & 8 else "NO ACK", u["attempts"], u["last_start"],
                           u["last_addr"], (u["lines_end"] >> 11) & 1, (u["lines_end"] >> 12) & 1,
                           u["pe5_edges"]))
            if u["flags"] & 16:
                idb = u["id"][:max(0, u["id_len"] - 8)]
                out.append("        MODULE ID: %r (%s)" % (
                    "".join(chr(c) if 32 <= c < 127 else "." for c in idb), idb.hex(" ")))
            elif u["flags"] & 8:
                out.append("        module ID read failed at step %d" % -u["id_len"])
        elif r.type == R_ERR:
            w = u32s(d)
            out.append("  [%s] ERROR code 0x%x a=0x%x b=0x%x" % (t, w[0], w[1], w[2]))
        else:
            out.append("  [%s] record type 0x%x len %d: %s" % (t, r.type, len(d), d.hex(" ")))
    for wmsg in facts.snap_warnings:
        out.append("  WARNING: " + wmsg)
    return "\n".join(out), facts


def addr_ranges(addrs):
    if not addrs:
        return "-"
    rs = []
    s = p = addrs[0]
    for a in addrs[1:]:
        if a == p + 1:
            p = a
            continue
        rs.append((s, p))
        s = p = a
    rs.append((s, p))
    return " ".join("0x%02x" % a if a == b else "0x%02x-0x%02x" % (a, b) for a, b in rs) + \
        " (%d)" % len(addrs)


def interpret_static(nopull, up, down):
    if nopull and up and down:
        return "driven/pulled HIGH externally (strong pull-up, beats the internal pull-down)"
    if nopull and up and not down:
        return "high with no pull, but the internal pull-down wins: WEAK external pull-up " \
               "or leakage only"
    if not nopull and up and not down:
        return "FLOATING (no external pull-up, nothing clamping): follows the internal pull"
    if not nopull and not up and not down:
        return "held LOW by something external (clamp, unpowered device, stuck slave or short)"
    if not nopull and not up and down:
        return "inconsistent (low with pull-up, high with pull-down) - check wiring/noise"
    return "unusual pattern"


# ======================================================================== diagnosis
def diagnose(facts):
    out = ["", "=== DIAGNOSIS (rules in fw/dbg/README.md §5) ==="]
    if facts.boot_reason:
        for r in facts.boot_reason:
            out.append("* AT32 boot reason: " + BOOT_REASONS.get(r, "0x%04X (unknown)" % r))
    if facts.status_bytes:
        S = facts.status_bytes[-1]
        out.append("* AT32 status S=0x%02X: battery level %d, charging/USB bit (S&0x20) = %d%s" % (
            S, S & 0xF, (S >> 5) & 1,
            " -> stock bootloader would show the CHARGING screen (PE4 low) and not launch "
            "the app without a long Power press" if S & 0x20 else ""))
    if facts.at32_timeouts:
        out.append("* AT32 gave no reply to: " + ", ".join("0x%02X" % c for c in
                                                         sorted(set(facts.at32_timeouts))))
    for lab, pin, nopull, up, down in facts.lines:
        if pin in ("PE11", "PE12"):
            out.append("* %s %s: %s" % (lab, pin, interpret_static(nopull, up, down)))
    for lab, pin, pull, low, first in facts.rise:
        if pull == 0 and pin in ("PE11", "PE12"):
            if low:
                out.append("* %s %s: reads 1 while the SoC drives it low -> pad not driven "
                           "(pin mux / pad problem) or a very strong external driver" % (lab, pin))
            elif first is None:
                out.append("* %s %s: never rose with the internal pull OFF -> no external "
                           "pull-up present (module-side pull-ups unpowered?)" % (lab, pin))
            elif first < 5:
                out.append("* %s %s: rose in %.1f us with no internal pull -> real external "
                           "pull-up (~k-ohm), bus wiring OK" % (lab, pin, first))
            else:
                out.append("* %s %s: rose in %.1f us with no internal pull -> weak external "
                           "pull-up or heavy capacitance" % (lab, pin, first))
    lcr_by = {}
    for lab, step, lcr in facts.lcr:
        lcr_by.setdefault(lab, {})[step] = lcr
    for lab, st in lcr_by.items():
        rel = st.get(0x10)
        sdalo = st.get(0x11)
        scllo = st.get(0x13)
        if rel is None:
            continue
        r_scl, r_sda = (rel >> 5) & 1, (rel >> 4) & 1
        msg = "* %s LCR loopback: released -> TWI sees SCL=%d SDA=%d" % (lab, r_scl, r_sda)
        if sdalo is not None:
            msg += "; SDA forced low -> SCL=%d SDA=%d" % ((sdalo >> 5) & 1, (sdalo >> 4) & 1)
        if scllo is not None:
            msg += "; SCL forced low -> SCL=%d SDA=%d" % ((scllo >> 5) & 1, (scllo >> 4) & 1)
        if r_scl and r_sda and sdalo is not None and not ((sdalo >> 4) & 1) and \
                ((sdalo >> 5) & 1):
            msg += " => pad drive + sense path through TWI0 WORKS, bus idle high"
        elif not r_scl and not r_sda:
            msg += " => TWI0 sees both lines LOW even when released: lines held low externally" \
                   " (compare with GPIO samples) or TWI0 input not connected to PE11/PE12"
        out.append(msg)
    for lab, counts, acks in facts.bb_scan:
        total = sum(counts.values())
        if counts.get(3, 0) == total:
            out.append("* %s bit-bang: SDA low before every START -> bus held low; "
                       "earlier 'ACK from every address' was this" % lab)
        elif counts.get(4, 0):
            out.append("* %s bit-bang: SCL held low (stretch timeout) on %d addresses" %
                       (lab, counts[4]))
        elif counts.get(7, 0):
            out.append("* %s bit-bang: SDA mismatch on %d addresses (someone else drives SDA)" %
                       (lab, counts[7]))
        elif acks:
            out.append("* %s bit-bang: real ACK from %s%s" % (
                lab, addr_ranges(acks), " - MODULE ANSWERS at 0x70" if 0x70 in acks else ""))
        elif counts.get(1, 0) == total:
            out.append("* %s bit-bang: bus idle and clean, nobody ACKs -> module not powered, "
                       "in reset or not booted yet" % lab)
    for lab, mask, per, d0, d1 in facts.watch:
        if 5 in per:
            q = per[5]
            if q[1] + q[2] > 2:
                out.append("* %s PE5: %d edges -> module frame sync is RUNNING (module powered)" %
                           (lab, q[1] + q[2]))
            else:
                out.append("* %s PE5: no activity, level %d" % (lab, (d1 >> 5) & 1))
    ok = [r for r in facts.retry if r[4] == 0x18]
    if facts.retry:
        if ok:
            out.append("* TWI late retry: first ACK from 0x70 at attempt %d (%s)" % (
                ok[0][1], ok[0][0]))
        else:
            sts = sorted(set("%02x/%02x" % (r[3], r[4]) for r in facts.retry))
            out.append("* TWI late retry: no ACK in %d attempts (start/addr status seen: %s)" % (
                len(facts.retry), ", ".join(sts)))
    for lab, eng, addr, rw, stt, data in facts.xfers:
        if rw and stt == 0 and data:
            out.append("* %s %s read 0x%02x OK: %s" % (lab, "TWI" if eng == 0 else "BB", addr,
                                                     data.hex(" ")))
    for u in facts.unplug:
        out.append("* unplug experiment: trigger %s; S 0x%s -> 0x%s; %s; PE5 edges %d" % (
            TRIGGERS.get(u["trigger"], u["trigger"]),
            "%02X" % u["s_first"] if u["s_first"] >= 0 else "??",
            "%02X" % u["s_last"] if u["s_last"] >= 0 else "??",
            ("module ACKed %.1f s after the stock launch" % (u["t_ack_ms"] / 1000.0))
            if u["flags"] & 8 else "module never ACKed", u["pe5_edges"]))
    if facts.status_bytes and facts.status_bytes[-1] & 0x20 and not any(
            u["flags"] & 8 for u in facts.unplug):
        out.append("* AT32 says USB/charging. Stock would not launch the app in this state. "
                   "Next: README §6 (keylaunch over FEL, then the LCD unplug run)")
    for wmsg in facts.snap_warnings:
        out.append("* snapshot: " + wmsg)
    return "\n".join(out)


# ======================================================================== device access
class Fel:
    def __init__(self, path, dry_run=False):
        self.path = path
        self.dry = dry_run

    def run(self, *args, capture=False):
        cmd = [self.path] + [str(a) for a in args]
        print("$ " + " ".join(cmd), flush=True)
        if self.dry:
            return ""
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
        txt = r.stdout.decode("utf-8", "replace")
        if r.returncode != 0:
            sys.stdout.write(txt)
            raise RuntimeError("sunxi-fel failed (exit %d): %s" % (r.returncode, " ".join(cmd)))
        if not capture and txt.strip():
            sys.stdout.write(txt)
        return txt

    def ver(self):
        return self.run("ver", capture=False)

    def write(self, addr, path):
        self.run("write", "0x%08x" % addr, path)

    def read(self, addr, n, path):
        self.run("read", "0x%08x" % addr, "0x%x" % n, path)
        if self.dry:
            return None
        with open(path, "rb") as f:
            return f.read()

    def exe(self, addr):
        self.run("exe", "0x%08x" % addr)

    def readl(self, addr):
        txt = self.run("readl", "0x%08x" % addr, capture=True)
        if self.dry:
            return None
        print("  " + txt.strip())
        return int(txt.strip().split()[-1], 16)

    def writel(self, addr, val):
        self.run("writel", "0x%08x" % addr, "0x%08x" % val)

    def hexdump(self, addr, n):
        self.run("hexdump", "0x%08x" % addr, "0x%x" % n)

    def fill(self, addr, n, val):
        self.run("fill", "0x%08x" % addr, "0x%x" % n, "0x%02x" % val)


class Session:
    def __init__(self, args):
        self.fel = Fel(args.fel, args.dry_run)
        self.dry = args.dry_run
        self.dir = args.session
        self.budget = args.budget_ms
        self.tl = not args.no_tl
        self.seq = int(time.time()) & 0xFFFF
        self.facts = Facts()
        self.n = 0
        os.makedirs(self.dir, exist_ok=True)

    def path(self, name):
        return os.path.join(self.dir, name)

    def run(self, name, params):
        """Write params, exe, read log, decode, print. Returns (Log, text)."""
        self.n += 1
        self.seq = (self.seq + 1) & 0xFFFFFFFF
        params.seq = self.seq
        safe = "".join(c if c.isalnum() or c in "-_+" else "_" for c in name).strip("_")
        tag = "%s_%03d_%s" % (time.strftime("%H%M%S"), self.n, safe)
        ppath = self.path(tag + "_params.bin")
        lpath = self.path(tag + "_log.bin")
        with open(ppath, "wb") as f:
            f.write(params.pack())
        print("\n### %s  (seq %d, %d op(s): %s)" % (name, self.seq, len(params.ops), ", ".join(
            OP_NAMES.get(o[0], "?") for o in params.ops)))
        self.fel.write(DBG_PARAM_ADDR, ppath)
        self.fel.exe(DBG_CODE_BASE)
        hdr = self.fel.read(DBG_LOG_ADDR, 0x40, lpath)
        if self.dry:
            return None, ""
        h = struct.unpack_from("<16I", hdr, 0)
        if h[0] != DBG_LOG_MAGIC or h[2] != self.seq:
            time.sleep(0.3)
            hdr = self.fel.read(DBG_LOG_ADDR, 0x40, lpath)
            h = struct.unpack_from("<16I", hdr, 0)
        if h[0] != DBG_LOG_MAGIC:
            print("  ERROR: no log (magic %08x) - is the monitor loaded? run ./dbg.py load" % h[0])
            return None, ""
        if h[2] != self.seq:
            print("  WARNING: log sequence %d != %d (stale log?)" % (h[2], self.seq))
        used = min(max(h[4], 0x40), DBG_LOG_MAX)
        buf = self.fel.read(DBG_LOG_ADDR, (used + 3) & ~3, lpath)
        log = decode_log(buf)
        text, _ = format_log(log, name, self.facts)
        print(text)
        print("  (raw log saved: %s)" % lpath)
        return log, text


# ======================================================================== commands
def cmd_ver(s, a):
    s.fel.ver()


def cmd_stage_a(s, a):
    """fw/RUNBOOK.md step 2, then decode the result block at 0xA000."""
    size = os.path.getsize(a.stage_a)
    rb = s.path("stage_a_readback.bin")
    s.fel.fill(STAGE_A_RESULT, 0x40, 0xEE)
    s.fel.write(0x8800, a.stage_a)
    data = s.fel.read(0x8800, size, rb)
    if not s.dry:
        if data != open(a.stage_a, "rb").read():
            raise SystemExit("Stage A readback MISMATCH - not executing")
        print("  STAGE_A_READBACK_OK")
    s.fel.exe(0x8800)
    if not s.dry:
        time.sleep(0.3)
    res = s.fel.read(STAGE_A_RESULT, 0x40, s.path("stage_a_result.bin"))
    if s.dry:
        return
    w = struct.unpack("<16I", res)
    print("  Stage A: magic=%08x status=%d size=%d MiB ddr=%d col=%d row=%d bw=%d verify=%d" %
          w[:8])
    if w[0] != 0x4D415244 or w[1] != 1 or w[7] != 1:
        raise SystemExit("Stage A FAILED - do not continue (RUNBOOK step 2)")
    s.fel.writel(0x80100000, 0x11223344)
    v = s.fel.readl(0x80100000)
    if v != 0x11223344:
        raise SystemExit("DRAM write/read check failed: %s" % v)
    print("  DRAM OK")


def cmd_load(s, a):
    data = open(a.bin, "rb").read()
    if struct.unpack_from("<I", data, 4)[0] != DBG_IMAGE_MAGIC:
        raise SystemExit("%s is not the debug monitor image" % a.bin)
    s.fel.write(DBG_CODE_BASE, a.bin)
    rb = s.fel.read(DBG_CODE_BASE, len(data), s.path("dbg_readback.bin"))
    if not s.dry:
        if rb != data:
            raise SystemExit("monitor readback MISMATCH")
        print("  DBG_READBACK_OK (%d bytes at 0x%08x)" % (len(data), DBG_CODE_BASE))


def new_params(s, budget=None):
    return Params(budget_ms=budget or s.budget, tl_auto=s.tl)


def cmd_ping(s, a):
    s.run("ping", new_params(s).op(OP_NOP))


def cmd_snapshot(s, a):
    s.run("snapshot", new_params(s).op(OP_SNAPSHOT, 1 if a.force else 0))


def parse_pinspec(spec):
    """PE11=in,up  PE5=out0  PD0=out1,off  PE11=f3,up -> (pin_byte, func, pull, latch)."""
    pin, _, rest = spec.partition("=")
    func = pull = lat = 0xFF
    for t in rest.lower().split(","):
        t = t.strip()
        if t == "in":
            func = 0
        elif t in ("out0", "out1"):
            func, lat = 1, int(t[-1])
        elif t.startswith("f") and t[1:].isdigit():
            func = int(t[1:])
        elif t in ("off", "nopull"):
            pull = 0
        elif t == "up":
            pull = 1
        elif t == "down":
            pull = 2
        elif t:
            raise ValueError("bad pin token %r in %r" % (t, spec))
    return pin_byte(pin), func, pull, lat


def pinset_op(p, specs):
    ents = b"".join(bytes(parse_pinspec(x)) for x in specs)
    off = p.add_data(ents)
    p.op(OP_PINSET, off, len(specs))


def cmd_pins(s, a):
    p = new_params(s)
    pinset_op(p, a.spec)
    p.op(OP_SNAPSHOT, 0)
    s.run("pins", p)


AT32_PRESETS = {
    # stock bootloader, sec_prei2c_audit.md §1.2 rows 1.6-1.17 (+ app-phase PD0/PE3)
    "stock": dict(steps=("16", "12", "14", "26", "23"), pe4="stock", pd0=True, pe3=True),
    # what fw/src/at32.c (m2) does
    "m2": dict(steps=("flush", "16", "12", "14", "26"), pe4="stock", zeros26=True,
               m2_tail=True, keep_pe4_pull=True),
    # read-only queries, PE4 untouched: safe at any time
    "query": dict(steps=("16", "12", "14"), pe4="none"),
    # only listen for the unsolicited boot reason
    "listen": dict(steps=("23",), pe4="none"),
}


def at32_kwargs(a):
    kw = dict(AT32_PRESETS[a.preset])
    if a.steps:
        kw["steps"] = tuple(x.strip() for x in a.steps.split(","))
    if a.pe4:
        kw["pe4"] = a.pe4
    for k in ("timeout_ms", "tries", "pre_ms", "wait23_ms", "listen_ms", "gap_ms", "pulse_us",
              "div"):
        v = getattr(a, k)
        if v is not None:
            kw[k] = v
    for k in ("zeros26", "m2_tail", "keep_pe4_pull", "pd0", "pe3"):
        if getattr(a, k):
            kw[k] = True
    return kw


def cmd_at32(s, a):
    kw = at32_kwargs(a)
    if "21" in kw["steps"] or "25" in kw["steps"] or kw["pe4"] in ("stock", "launch"):
        print("NOTE: this sends 0x25(01)/0x21(01) and/or moves PE4 (power handshake). "
              "0x21(00) (power off) is never sent.")
    s.run("at32-" + a.preset, new_params(s).op(OP_AT32, *at32_args(**kw)))


def lines_op(p, pins, drive, hold_us=50, settle_us=1000, delays=None):
    pb = bytes(pin_byte(x) for x in pins)
    off = p.add_data(pb)
    dmask = 0
    for i, x in enumerate(pins):
        if x.upper() in [d.upper() for d in drive]:
            dmask |= 1 << i
    doff = dn = 0
    if delays:
        doff = p.add_data(struct.pack("<%dI" % len(delays), *delays))
        dn = len(delays)
    p.op(OP_LINES, off, len(pins), dmask, hold_us, settle_us, doff, dn)


def cmd_lines(s, a):
    pins = [x.strip() for x in a.pins.split(",")]
    drive = [x.strip() for x in a.drive.split(",")] if a.drive else []
    if "PE5" in [d.upper() for d in drive]:
        print("NOTE: PE5 is the module's frame-sync output; driving it low is a contention "
              "risk (AUDIT_TWI.md §5). Only do this on purpose.")
    delays = [int(x) for x in a.delays.split(",")] if a.delays else None
    p = new_params(s)
    lines_op(p, pins, drive, a.hold_us, a.settle_us, delays)
    s.run("lines", p)


def watch_mask(pins):
    m = 0
    for x in pins:
        port, pin = parse_pin(x)
        if port != 4:
            raise ValueError("watch supports port E pins only")
        m |= 1 << pin
    return m


def cmd_watch(s, a):
    mask = watch_mask(a.pins.split(","))
    p = new_params(s, budget=max(s.budget, min(DBG_BUDGET_MAX, a.ms + 500)))
    p.op(OP_WATCH, a.ms, PULL_CODES[a.pull], mask, 1 if a.as_is else 0, a.max_events)
    s.run("watch", p)


def twi_flags(a):
    f = 0
    if a.iflg == "w1":
        f |= TWI_F_IFLG_W1
    if a.start == "single":
        f |= TWI_F_START_ONE
    if a.no_stop_init:
        f |= TWI_F_NO_STOPINI
    if a.no_abort:
        f |= TWI_F_NO_ABORT
    if a.keep_pins:
        f |= TWI_F_KEEP_PINS
    if a.skip_init:
        f |= TWI_F_SKIP_INIT
    return f


def parse_range(r):
    lo, _, hi = r.partition("-")
    return int(lo, 0) | (int(hi, 0) << 8)


def cmd_twi(s, a):
    f = twi_flags(a)
    if not (a.probe or a.scan or a.lcr_test):
        a.probe = a.lcr_test = True
    f |= (TWI_F_PROBE if a.probe else 0) | (TWI_F_SCAN if a.scan else 0) | \
        (TWI_F_LCR_TEST if a.lcr_test else 0)
    p = new_params(s)
    p.op(OP_TWI, f, a.hz, a.addr, parse_range(a.range), 0, 0, twi_pinarg(a.func, a.pull))
    s.run("twi", p)


def run_retry(s, a, label="retry"):
    """Chain OP_TWI_RETRY exes to cover --total-s seconds (each exe < budget)."""
    total_ms = int(a.total_s * 1000)
    per = max(1, int(a.chunk_s * 1000) // a.interval_ms)
    f = twi_flags(a) | TWI_F_KEEP_PINS
    t0 = time.time()
    done = 0
    k = 0
    while done < total_ms:
        n = min(per, max(1, (total_ms - done) // a.interval_ms))
        ff = f | (TWI_F_SKIP_INIT if k > 0 else 0)
        p = new_params(s, budget=min(DBG_BUDGET_MAX, n * a.interval_ms + 1500))
        p.op(OP_TWI_RETRY, ff, a.hz, a.addr, a.interval_ms, n,
             (1 if a.all_attempts else 0) | (2 if a.no_gpio_sample else 0),
             twi_pinarg(a.func, a.pull))
        log, _ = s.run("%s-%d (host t=+%.1fs)" % (label, k, time.time() - t0), p)
        k += 1
        done += n * a.interval_ms
        if s.dry:
            print("  (dry-run: would repeat until %d s are covered)" % a.total_s)
            break
        if log and any(r.type == 0x32 and u32s(r.data)[3] == 0x18 for r in log.recs) \
                and not a.all_attempts:
            print("  0x70 ACKed - stopping the retry loop")
            break


def cmd_retry(s, a):
    run_retry(s, a)


def bb_flags(a):
    f = 0
    if a.recover:
        f |= BB_F_RECOVER
    if a.scan:
        f |= BB_F_SCAN
    if a.pull == "off":
        f |= BB_F_PULL_OFF
    if a.keep_pins:
        f |= BB_F_KEEP_PINS
    return f


def bb_pinarg(a):
    if a.scl == "PE11" and a.sda == "PE12":
        return 0
    return pin_byte(a.scl) | (pin_byte(a.sda) << 8)


def cmd_bb(s, a):
    if not (a.scan or a.recover):
        a.scan = a.recover = True
    p = new_params(s)
    p.op(OP_BB, bb_flags(a), a.half_us, a.stretch_us, parse_range(a.range), 0, 0, bb_pinarg(a))
    s.run("bb", p)


def xfer_op(p, engine, steps, a):
    sb = script_bytes(steps)
    off = p.add_data(sb)
    if engine == "bb":
        p.op(OP_BB, bb_flags(a) | BB_F_SCRIPT, a.half_us, a.stretch_us, 0, off, len(sb),
             bb_pinarg(a))
    else:
        p.op(OP_TWI, twi_flags(a) | TWI_F_SCRIPT, a.hz, a.addr, 0, off, len(sb),
             twi_pinarg(a.func, a.pull))


def cmd_xfer(s, a):
    steps = [parse_script_token(t) for t in a.t]
    p = new_params(s)
    xfer_op(p, a.engine, steps, a)
    s.run("xfer-" + a.engine, p)


def last_read(log, addr=0x70):
    if not log:
        return None
    for r in reversed(log.recs):
        if r.type == R_XFER and r.data[1] == addr and r.data[2] == 1:
            st, nd = r.data[3], r.data[5]
            return r.data[16:16 + nd] if st == 0 else None
    return None


def sensor_cmd(s, a, cls, sub, rw, data):
    """sec_sensor.md §1.3: START E0 AA F0 .. FF STOP; 20 ms; (E0 BB / E1 rd 2) until n>=4;
    E0 CC / E1 rd n. Each phase is its own exe so the host can follow the length."""
    frame = sensor_frame(cls, sub, rw, data)
    print("sensor command %02X/%02X %s data=%s -> I2C write 0x70: %s" % (
        cls, sub, "R" if rw else "W", bytes(data).hex(" "), frame.hex(" ")))
    p = new_params(s)
    xfer_op(p, a.engine, [('W', 0x70, frame), ('D', 20), ('W', 0x70, b"\xBB"), ('R', 0x70, 2)], a)
    log, _ = s.run("sensor-%02x%02x-send" % (cls, sub), p)
    if s.dry:
        print("  (dry-run: the next exes depend on the length the module reports)")
        return None
    n = 0
    for k in range(a.polls):
        rb = last_read(log)
        n = (rb[0] << 8 | rb[1]) if rb and len(rb) == 2 else 0
        if n >= 4:
            break
        if rb is None:
            print("  length read failed (see transfer status above) - stopping")
            return None
        p = new_params(s)
        xfer_op(p, a.engine, [('D', a.poll_ms), ('W', 0x70, b"\xBB"), ('R', 0x70, 2)], a)
        log, _ = s.run("sensor-len-poll-%d" % (k + 1), p)
    if n < 4 or n > 255:
        print("  module never reported a response length >= 4 (last %d)" % n)
        return None
    p = new_params(s)
    xfer_op(p, a.engine, [('W', 0x70, b"\xCC"), ('R', 0x70, n)], a)
    log, _ = s.run("sensor-read-%d" % n, p)
    rb = last_read(log)
    if not rb:
        return None
    L = rb[1]
    ok = rb[0] == 0xF0 and L + 4 == n and L > 4 and (sum(rb[2:2 + L]) & 0xFF) == rb[2 + L]
    payload = rb[2:2 + L]
    print("  response %s: %s" % ("VALID" if ok else "INVALID", rb.hex(" ")))
    if ok:
        txt = "".join(chr(c) if 32 <= c < 127 else "." for c in payload[4:])
        print("  class/sub/rw = %02X/%02X/%02X data=%s  ascii=%r" % (
            payload[1], payload[2], payload[3], payload[4:].hex(" "), txt))
    return rb


def cmd_sensor(s, a):
    data = bytes(int(x, 16) for x in a.data.replace(",", " ").split())
    sensor_cmd(s, a, int(a.cls, 16), int(a.sub, 16), a.rw, data)


def cmd_spiframe(s, a):
    """one thermal frame over SPI1 after the next PE5 strobe (module must be initialised:
    ./dbg.py sensorinit). PIO is slow (default ~8 MHz) but simple; --dma uses the m3 NDMA setup."""
    flags = (1 if a.dma else 0) | (2 if a.no_pe5 else 0) | (4 if a.tx_bit else 0) | \
        (8 if a.no_header else 0) | (16 if a.keep_pins else 0) | (32 if a.pty16 else 0)
    wait_ms = a.wait_ms
    rx_ms = a.rx_ms or (600 if a.dma else 3000)
    p = new_params(s, budget=min(DBG_BUDGET_MAX, wait_ms + rx_ms + 1500))
    p.op(OP_SPIFRAME, flags, a.len, wait_ms, a.dst, a.div, rx_ms, a.pre_ms)
    log, _ = s.run("spiframe-" + ("dma" if a.dma else "pio"), p)
    if s.dry:
        s.fel.read(a.dst, a.len, a.save or s.path("spiframe.bin"))
        return
    save = a.save or s.path("spiframe_%s_%s.bin" % ("dma" if a.dma else "pio", time.strftime("%H%M%S")))
    buf = s.fel.read(a.dst, a.len, save)
    print("  frame buffer 0x%08x..+0x%x saved: %s" % (a.dst, a.len, save))
    for ln in analyze_frame(buf):
        print(ln)


def cmd_palcap(s, a):
    """colour ramp capture: for every palette index set 78/20 over I2C, wait for two frames, read one frame over SPI1 and save
    frame_palNN.bin (the module must be running: ./dbg.py sensorinit first). tools/palextract.py turns the files into
    src/palette_lut.c. Point the camera at a scene with a wide temperature spread (hand + cold object)."""
    cap = argparse.Namespace(dma=not a.pio, no_pe5=False, tx_bit=False, no_header=False, keep_pins=a.keep_pins, pty16=False,
                             wait_ms=a.wait_ms, rx_ms=0, len=0x31600, dst=a.dst, div=a.div, pre_ms=0, save=None)
    saved = []
    for idx in range(a.first, a.last + 1):
        print("palette %d (78/20 W %02X)" % (idx, idx))
        sensor_cmd(s, a, 0x78, 0x20, 0, bytes([idx]))
        if not s.dry:
            time.sleep(a.settle_ms / 1000.0)               # two frames at 25 Hz plus host latency
        cap.save = s.path("frame_pal%02d.bin" % idx)
        cmd_spiframe(s, cap)
        saved.append(cap.save)
    print("saved %d frames; next: tools/palextract.py %s" % (len(saved), os.path.dirname(saved[0]) if saved else "<dir>"))


SI_CHUNKS = ((1, 8), (9, 16), (17, 20))


def cmd_sensorinit(s, a):
    """stock 19-step init (+ settings) on the device, 400 ms between commands, in 3 exes"""
    for lo, hi in SI_CHUNKS:
        if hi < a.first or lo > a.last:
            continue
        lo, hi = max(lo, a.first), min(hi, a.last)
        p = new_params(s, budget=DBG_BUDGET_MAX)
        p.op(OP_SENSORINIT, lo, hi, a.gap_ms, a.half_us, a.stretch_ms,
             (1 if a.keep_pins else 0) | (2 if a.save else 0), a.polls)
        s.run("sensorinit-%d-%d" % (lo, hi), p)


def cmd_delay(s, a):
    p = new_params(s, budget=min(DBG_BUDGET_MAX, a.ms + 500))
    p.op(OP_DELAY, a.ms)
    s.run("delay", p)


def unplug_args(wait_s=120, flags=UF_KEY | UF_APP_PINS, settle_ms=3000, tries=40,
                interval_ms=500, poll_ms=500, hz=100000, gap_ms=30, pulse_us=5000):
    return [wait_s, flags, settle_ms, tries | (interval_ms << 16), poll_ms, hz,
            (gap_ms & 0xFF) | (pulse_us << 8)]


def cmd_keylaunch(s, a):
    """FEL-friendly: USB stays plugged; hold Power when told, the monitor then does the stock
    handshake + launch and returns. The host continues with timeline / retry exes."""
    s.facts = Facts()
    p = new_params(s)
    pinset_op(p, BASE_PINS)
    s.run("K1-pins", p)
    print("\n*** HOLD THE POWER BUTTON NOW (keep holding ~3 s, release when the command "
          "returns) ***")
    p = new_params(s, budget=DBG_BUDGET_MAX)
    p.op(OP_UNPLUG, *unplug_args(wait_s=a.wait_s, flags=UF_KEY | UF_NO_UNPLUG |
                                 UF_STOP_AFTER_LAUNCH | UF_APP_PINS))
    s.run("K2-keylaunch", p)
    p = new_params(s, budget=DBG_BUDGET_MAX)
    p.op(OP_WATCH, 3000, 0, (1 << 5) | (1 << 11) | (1 << 12) | (1 << 4), 1, 256)
    lines_op(p, ["PE11", "PE12", "PE5"], [])
    s.run("K3-timeline", p)
    a.total_s = a.retry_s
    run_retry(s, a, "K4-retry")
    if any(r[4] == 0x18 for r in s.facts.retry):
        a.engine = "twi"
        sensor_cmd(s, a, 0x74, 0x20, 1, b"\x00")
    print(diagnose(s.facts))


def cmd_unplug(s, a):
    """FEL variant of the unplug experiment (best effort: the log can only be read if FEL
    survives the replug without a power cycle). Prefer `lcd-unplug`."""
    p = new_params(s, budget=DBG_BUDGET_MAX)
    p.op(OP_UNPLUG, *unplug_args(wait_s=a.wait_s, settle_ms=a.settle_ms, tries=a.tries))
    ppath = s.path("unplug_params.bin")
    with open(ppath, "wb") as f:
        f.write(p.pack())
    print("This exe does not come back within the USB timeout. After it starts: UNPLUG USB "
          "(or hold Power). It runs up to %d s. Then replug and try `./dbg.py fetch`." %
          (a.wait_s + 30))
    s.fel.write(DBG_PARAM_ADDR, ppath)
    try:
        s.fel.exe(DBG_CODE_BASE)
    except Exception as e:  # expected: USB timeout / device gone
        print("  (sunxi-fel exe ended with an error, as expected: %s)" % e)


def cmd_fetch(s, a):
    """Read and decode whatever log is in RAM (no exe)."""
    lpath = s.path("fetched_log.bin")
    hdr = s.fel.read(DBG_LOG_ADDR, 0x40, lpath)
    if s.dry:
        return
    h = struct.unpack_from("<16I", hdr, 0)
    if h[0] != DBG_LOG_MAGIC:
        raise SystemExit("no log in RAM (magic %08x)" % h[0])
    buf = s.fel.read(DBG_LOG_ADDR, (min(max(h[4], 0x40), DBG_LOG_MAX) + 3) & ~3, lpath)
    text, facts = format_log(decode_log(buf), "fetched")
    print(text)
    print(diagnose(facts))


def cmd_lcd_unplug(s, a):
    """Standalone LCD build: does not return; results are shown on the screen."""
    data = open(a.lcd_bin, "rb").read()
    if struct.unpack_from("<I", data, 4)[0] != 0x4C424445:
        raise SystemExit("%s is not the LCD debug image" % a.lcd_bin)
    p = new_params(s)
    p.op(OP_UNPLUG, *unplug_args(wait_s=a.wait_s, settle_ms=a.settle_ms, tries=a.tries,
                                 flags=(UF_KEY if not a.no_key else 0) | UF_APP_PINS))
    ppath = s.path("lcd_unplug_params.bin")
    with open(ppath, "wb") as f:
        f.write(p.pack())
    s.fel.write(DBG_PARAM_ADDR, ppath)
    s.fel.write(DBG_LCD_BASE, a.lcd_bin)
    rb = s.fel.read(DBG_LCD_BASE, len(data), s.path("dbg_lcd_readback.bin"))
    if not s.dry and rb != data:
        raise SystemExit("LCD image readback MISMATCH")
    print("Starting the LCD monitor. It does NOT return to FEL. Watch the screen:\n"
          "  'UNPLUG USB / or HOLD POWER' -> unplug the cable (or hold Power), then read the "
          "results.\n  At the end hold Power 2 s to switch off.")
    try:
        s.fel.exe(DBG_LCD_BASE)
    except Exception as e:
        print("  (sunxi-fel exe ended with an error, as expected: %s)" % e)


def cmd_decode(s, a):
    facts = Facts()
    for fn in a.files:
        print("### " + fn)
        text, _ = format_log(decode_log(open(fn, "rb").read()), os.path.basename(fn), facts)
        print(text)
    print(diagnose(facts))


BASE_PINS = ["PE11=in,off", "PE12=in,off", "PE5=in,off"]


def cmd_all(s, a):
    """Passive observations, then the stock AT32 handshake, then the same observations again,
    then a long hardware-TWI retry and the sensor ID command."""
    s.facts = Facts()
    d = a  # defaults for twi/bb helpers live on the parsed args
    # 1. who are we, what does the chip look like
    s.run("A1-ping", new_params(s).op(OP_NOP))
    p = new_params(s)
    p.op(OP_SNAPSHOT, 0)
    pinset_op(p, BASE_PINS)
    p.op(OP_WATCH, 1000, 0, (1 << 5) | (1 << 11) | (1 << 12) | (1 << 4), 1, 256)
    s.run("A2-snapshot+baseline", p)
    # 2. passive line tests before any handshake
    p = new_params(s)
    lines_op(p, ["PE11", "PE12", "PE5"], ["PE11", "PE12"])
    s.run("A3-lines-before", p)
    p = new_params(s)
    if a.pe5_low:
        pinset_op(p, ["PE5=out0,off"])
    p.op(OP_TWI, TWI_F_LCR_TEST | TWI_F_PROBE, d.hz, 0x70, 0, 0, 0, twi_pinarg())
    p.op(OP_BB, BB_F_RECOVER | BB_F_SCAN, 10, 2000, 0, 0, 0, 0)
    p.op(OP_WATCH, 500, 0, 1 << 5, 0, 64)
    s.run("A4-twi+bb-before", p)
    # 3. AT32 handshake, stock-exact
    if not a.no_at32:
        kw = dict(AT32_PRESETS["stock"])
        print("NOTE: stock AT32 handshake: 0x16/0x12/0x14/0x26, wait 0x23, 0x25(01), PE4 pulse, "
              "0x21(01). 0x21(00) is never sent.")
        p = new_params(s, budget=DBG_BUDGET_MAX)
        p.op(OP_AT32, *at32_args(**kw))
        p.op(OP_DELAY, a.settle_ms)
        s.run("A5-at32-stock+settle", p)
    # 4. the same observations again
    p = new_params(s)
    p.op(OP_WATCH, 1000, 0, (1 << 5) | (1 << 11) | (1 << 12) | (1 << 4), 1, 256)
    lines_op(p, ["PE11", "PE12", "PE5"], ["PE11", "PE12"])
    s.run("A6-lines-after", p)
    p = new_params(s)
    p.op(OP_TWI, TWI_F_LCR_TEST | TWI_F_PROBE, d.hz, 0x70, 0, 0, 0, twi_pinarg())
    p.op(OP_BB, BB_F_RECOVER | BB_F_SCAN, 10, 2000, 0, 0, 0, 0)
    p.op(OP_WATCH, 1000, 0, 1 << 5, 0, 64)
    p.op(OP_SNAPSHOT, 0)
    s.run("A7-twi+bb-after", p)
    # 5. late hardware retry (no bit-bang), then the module ID command
    if a.retry_s > 0:
        run_retry(s, a, "A8-retry")
    acked = any(r[4] == 0x18 for r in s.facts.retry) or \
        any(0x70 in acks for _, _, acks in s.facts.bb_scan)
    if acked or a.force_sensor:
        a.engine = "twi" if any(r[4] == 0x18 for r in s.facts.retry) else "bb"
        sensor_cmd(s, a, 0x74, 0x20, 1, b"\x00")
    print(diagnose(s.facts))


def cmd_stock(s, a):
    """sec_prei2c_audit.md §5.1 software-only variant: stock AT32 handshake, then only
    hardware TWI probes of 0x70 every 500 ms for --retry-s seconds, no bit-bang."""
    s.facts = Facts()
    p = new_params(s)
    pinset_op(p, BASE_PINS)
    s.run("S1-pins", p)
    p = new_params(s, budget=DBG_BUDGET_MAX)
    p.op(OP_AT32, *at32_args(**AT32_PRESETS["stock"]))
    p.op(OP_WATCH, 1500, 0, (1 << 5) | (1 << 11) | (1 << 12) | (1 << 4), 1, 256)
    s.run("S2-at32-stock", p)
    a.total_s = a.retry_s
    run_retry(s, a, "S3-retry")
    if any(r[4] == 0x18 for r in s.facts.retry):
        a.engine = "twi"
        sensor_cmd(s, a, 0x74, 0x20, 1, b"\x00")
    print(diagnose(s.facts))


def add_twi_opts(sp, retry=False):
    sp.add_argument("--addr", type=lambda x: int(x, 0), default=0x70)
    sp.add_argument("--hz", type=int, default=100000, help="SCL target (stock: 400000)")
    sp.add_argument("--iflg", choices=("w0", "w1"), default="w0",
                    help="INT_FLAG clear: w0 = write 0 (stock, F1C200s manual, xboot; default), "
                         "w1 = write 1 (Linux sun6i-a31 irq_clear_inverted)")
    sp.add_argument("--start", choices=("rmw", "single"), default="rmw",
                    help="START: rmw = twi.c/stock two RMW writes; single = one write EN|STA|ACK")
    sp.add_argument("--no-stop-init", action="store_true")
    sp.add_argument("--no-abort", action="store_true", help="no soft reset after a START timeout")
    sp.add_argument("--keep-pins", action="store_true", help="leave PE11/PE12 in func 3")
    sp.add_argument("--skip-init", action="store_true")
    sp.add_argument("--func", type=int, default=3)
    sp.add_argument("--pull", choices=("up", "off", "down"), default="up")


def add_bb_opts(sp):
    sp.add_argument("--half-us", type=int, default=10)
    sp.add_argument("--stretch-us", type=int, default=2000)
    sp.add_argument("--pull", choices=("up", "off"), default="up")
    sp.add_argument("--keep-pins", action="store_true")
    sp.add_argument("--scl", default="PE11")
    sp.add_argument("--sda", default="PE12")
    sp.add_argument("--recover", action="store_true")
    sp.add_argument("--scan", action="store_true")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--fel", default=DEFAULT_FEL)
    ap.add_argument("--dry-run", action="store_true", help="print sunxi-fel commands, run nothing")
    ap.add_argument("--session", default=DEFAULT_SESSION, help="where params/logs are saved")
    ap.add_argument("--budget-ms", type=int, default=DBG_BUDGET_DEF,
                    help="per-exe time budget (max %d; sunxi-fel USB timeout is 10 s)" %
                    DBG_BUDGET_MAX)
    ap.add_argument("--no-tl", action="store_true", help="no automatic line-change recording")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("ver", help="sunxi-fel ver")
    sp = sub.add_parser("stage-a", help="run Stage A (RUNBOOK step 2) and check DRAM")
    sp.add_argument("--stage-a", default=DEFAULT_STAGE_A)
    sp = sub.add_parser("load", help="upload out/dbg.bin to 0x80100000 and verify")
    sp.add_argument("--bin", default=DEFAULT_BIN)
    sub.add_parser("ping", help="run the monitor with no op (return-to-FEL check)")
    sp = sub.add_parser("snapshot", help="dump CCU / PIO / EINT / TWI0 / UART0 registers")
    sp.add_argument("--force", action="store_true", help="also read gated TWI0/UART0 blocks")
    sp = sub.add_parser("pins", help="set pins, e.g. PE11=in,off PE5=out0 PD0=out1")
    sp.add_argument("spec", nargs="+")

    sp = sub.add_parser("at32", help="AT32 UART handshake")
    sp.add_argument("--preset", choices=sorted(AT32_PRESETS), default="stock")
    sp.add_argument("--steps", help="comma list from flush,16,12,14,26,23,25,21")
    sp.add_argument("--pe4", choices=sorted(PE4_MODES))
    for k in ("timeout-ms", "tries", "pre-ms", "wait23-ms", "listen-ms", "gap-ms", "pulse-us",
              "div"):
        sp.add_argument("--" + k, type=int)
    for k in ("zeros26", "m2-tail", "keep-pe4-pull", "pd0", "pe3"):
        sp.add_argument("--" + k, action="store_true")

    sp = sub.add_parser("lines", help="static levels + rise time")
    sp.add_argument("--pins", default="PE11,PE12,PE5")
    sp.add_argument("--drive", default="PE11,PE12", help="pins that may be driven low briefly")
    sp.add_argument("--hold-us", type=int, default=50)
    sp.add_argument("--settle-us", type=int, default=1000)
    sp.add_argument("--delays", help="us list, default 1,2,5,10,20,50,100,500,5000")

    sp = sub.add_parser("watch", help="count edges (PE5 frame sync) - pins stay inputs")
    sp.add_argument("--pins", default="PE5")
    sp.add_argument("--ms", type=int, default=1000)
    sp.add_argument("--pull", choices=("off", "up", "down"), default="off")
    sp.add_argument("--as-is", action="store_true", help="do not reconfigure the pins")
    sp.add_argument("--max-events", type=int, default=256)

    sp = sub.add_parser("twi", help="hardware TWI0: init, LCR loopback, probe, scan")
    add_twi_opts(sp)
    sp.add_argument("--probe", action="store_true")
    sp.add_argument("--scan", action="store_true")
    sp.add_argument("--lcr-test", action="store_true")
    sp.add_argument("--range", default="0x08-0x77")

    sp = sub.add_parser("retry", help="hardware TWI probe of 0x70 every N ms for T s")
    add_twi_opts(sp)
    sp.add_argument("--total-s", type=float, default=60)
    sp.add_argument("--interval-ms", type=int, default=500)
    sp.add_argument("--chunk-s", type=float, default=6)
    sp.add_argument("--all-attempts", action="store_true")
    sp.add_argument("--no-gpio-sample", action="store_true")

    sp = sub.add_parser("bb", help="bit-bang I2C: recovery + scan")
    add_bb_opts(sp)
    sp.add_argument("--range", default="0x08-0x77")

    sp = sub.add_parser("xfer", help="raw I2C script, e.g. -t W70:BB -t R70:2 -t D20")
    sp.add_argument("--engine", choices=("bb", "twi"), default="bb")
    sp.add_argument("-t", action="append", required=True)
    add_bb_opts(sp)
    add_twi_opts_noconflict(sp)

    sp = sub.add_parser("sensor", help="module command, default 74/20 R (ID string)")
    sp.add_argument("--engine", choices=("bb", "twi"), default="bb")
    sp.add_argument("--cls", default="74")
    sp.add_argument("--sub", default="20")
    sp.add_argument("--rw", type=int, default=1)
    sp.add_argument("--data", default="00")
    sp.add_argument("--polls", type=int, default=75)
    sp.add_argument("--poll-ms", type=int, default=20)
    add_bb_opts(sp)
    add_twi_opts_noconflict(sp)

    sp = sub.add_parser("sensorinit", help="stock module init (steps 1..20), bit-bang I2C, gap between commands")
    sp.add_argument("--first", type=int, default=1)
    sp.add_argument("--last", type=int, default=20)
    sp.add_argument("--gap-ms", type=int, default=400)
    sp.add_argument("--half-us", type=int, default=10)
    sp.add_argument("--stretch-ms", type=int, default=1000)
    sp.add_argument("--polls", type=int, default=75)
    sp.add_argument("--save", action="store_true", help="also send 74/10 W 00 in step 19")
    sp.add_argument("--keep-pins", action="store_true")

    sp = sub.add_parser("spiframe", help="read one thermal frame over SPI1 after the next PE5 strobe")
    sp.add_argument("--dma", action="store_true", help="NDMA ch1 like m3 (default: PIO)")
    sp.add_argument("--len", type=lambda x: int(x, 0), default=0x31600)
    sp.add_argument("--dst", type=lambda x: int(x, 0), default=0x80400000)
    sp.add_argument("--save", help="file for the received buffer (default: session dir)")
    sp.add_argument("--wait-ms", type=int, default=500, help="wait for the PE5 strobe")
    sp.add_argument("--rx-ms", type=int, default=0, help="payload timeout (default PIO 3000, DMA 600)")
    sp.add_argument("--div", type=int, default=0, help="SPI divider n: SCLK = AHB / (2 (n+1)) (default PIO 12, DMA <= 60 MHz)")
    sp.add_argument("--pre-ms", type=int, default=0, help="delay between the strobe and CS low")
    sp.add_argument("--no-pe5", action="store_true", help="do not wait for the strobe")
    sp.add_argument("--tx-bit", action="store_true", help="DMA with FCR bit 24 (old fw) instead of bit 8 (stock)")
    sp.add_argument("--no-header", action="store_true", help="skip the 32-byte E1 header phase")
    sp.add_argument("--pty16", action="store_true", help="DMA_PTY_CFG bit 16 set (old fw) instead of cleared (stock)")
    sp.add_argument("--keep-pins", action="store_true")

    sp = sub.add_parser("palcap", help="capture one frame per palette (78/20 + spiframe) for tools/palextract.py")
    sp.add_argument("--first", type=int, default=0)
    sp.add_argument("--last", type=int, default=14)
    sp.add_argument("--engine", choices=("bb", "twi"), default="bb")
    sp.add_argument("--polls", type=int, default=75)
    sp.add_argument("--poll-ms", type=int, default=20)
    sp.add_argument("--settle-ms", type=int, default=150, help="host wait after the palette command (>= 2 frames)")
    sp.add_argument("--pio", action="store_true", help="PIO frame read instead of NDMA")
    sp.add_argument("--dst", type=lambda x: int(x, 0), default=0x80400000)
    sp.add_argument("--wait-ms", type=int, default=500)
    sp.add_argument("--div", type=int, default=0)
    add_bb_opts(sp)
    add_twi_opts_noconflict(sp)

    sp = sub.add_parser("delay", help="busy-wait in the monitor (line changes are recorded)")
    sp.add_argument("ms", type=int)

    for name, hlp in (("all", "full experiment sequence (README §4)"),
                      ("stock", "stock handshake + 60 s hardware-only TWI retry")):
        sp = sub.add_parser(name, help=hlp)
        add_bb_opts(sp)
        add_twi_opts_noconflict(sp)
        sp.add_argument("--retry-s", type=float, default=20 if name == "all" else 60)
        sp.add_argument("--interval-ms", type=int, default=500)
        sp.add_argument("--chunk-s", type=float, default=6)
        sp.add_argument("--all-attempts", action="store_true")
        sp.add_argument("--no-gpio-sample", action="store_true")
        sp.add_argument("--polls", type=int, default=75)
        sp.add_argument("--poll-ms", type=int, default=20)
        sp.add_argument("--engine", default="bb")
        if name == "all":
            sp.add_argument("--no-at32", action="store_true")
            sp.add_argument("--pe5-low", action="store_true",
                            help="drive PE5 low before the TWI attempt (stock app does; "
                                 "default: PE5 stays an input)")
            sp.add_argument("--settle-ms", type=int, default=2000)
            sp.add_argument("--force-sensor", action="store_true")

    sp = sub.add_parser("keylaunch", help="USB plugged: hold Power -> stock launch, then probe")
    add_bb_opts(sp)
    add_twi_opts_noconflict(sp)
    sp.add_argument("--wait-s", type=int, default=3)
    sp.add_argument("--retry-s", type=float, default=30)
    sp.add_argument("--interval-ms", type=int, default=500)
    sp.add_argument("--chunk-s", type=float, default=6)
    sp.add_argument("--all-attempts", action="store_true")
    sp.add_argument("--no-gpio-sample", action="store_true")
    sp.add_argument("--polls", type=int, default=75)
    sp.add_argument("--poll-ms", type=int, default=20)
    sp.add_argument("--engine", default="twi")
    for name in ("unplug", "lcd-unplug"):
        sp = sub.add_parser(name, help="USB-unplug experiment (%s)" % (
            "FEL, best effort" if name == "unplug" else "standalone LCD build, recommended"))
        sp.add_argument("--wait-s", type=int, default=120)
        sp.add_argument("--settle-ms", type=int, default=3000)
        sp.add_argument("--tries", type=int, default=40)
        if name == "lcd-unplug":
            sp.add_argument("--lcd-bin", default=DEFAULT_LCD_BIN)
            sp.add_argument("--no-key", action="store_true", help="only USB unplug triggers")
    sub.add_parser("fetch", help="read + decode the log already in RAM (after unplug)")

    sp = sub.add_parser("decode", help="decode saved *_log.bin files offline")
    sp.add_argument("files", nargs="+")

    a = ap.parse_args(argv)
    if a.cmd in ("all", "stock", "keylaunch"):
        a.total_s = a.retry_s
    if a.budget_ms > DBG_BUDGET_MAX:
        ap.error("--budget-ms max is %d" % DBG_BUDGET_MAX)
    s = Session(a)
    fn = {"ver": cmd_ver, "stage-a": cmd_stage_a, "load": cmd_load, "ping": cmd_ping,
          "snapshot": cmd_snapshot, "pins": cmd_pins, "at32": cmd_at32, "lines": cmd_lines,
          "watch": cmd_watch, "twi": cmd_twi, "retry": cmd_retry, "bb": cmd_bb,
          "xfer": cmd_xfer, "sensor": cmd_sensor, "delay": cmd_delay,
          "sensorinit": cmd_sensorinit, "spiframe": cmd_spiframe, "palcap": cmd_palcap, "all": cmd_all,
          "stock": cmd_stock, "decode": cmd_decode, "keylaunch": cmd_keylaunch,
          "unplug": cmd_unplug, "fetch": cmd_fetch, "lcd-unplug": cmd_lcd_unplug}[a.cmd]
    fn(s, a)


def add_twi_opts_noconflict(sp):
    """TWI options for subcommands that also carry the bit-bang options (--pull/--keep-pins
    are shared and apply to whichever engine runs)."""
    sp.add_argument("--addr", type=lambda x: int(x, 0), default=0x70)
    sp.add_argument("--hz", type=int, default=100000)
    sp.add_argument("--iflg", choices=("w0", "w1"), default="w0")
    sp.add_argument("--start", choices=("rmw", "single"), default="rmw")
    sp.add_argument("--no-stop-init", action="store_true")
    sp.add_argument("--no-abort", action="store_true")
    sp.add_argument("--skip-init", action="store_true")
    sp.add_argument("--func", type=int, default=3)


if __name__ == "__main__":
    main()
