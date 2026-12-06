#!/usr/bin/env python3
"""test_decode.py - offline test of read_result.py: decode the sample dump produced by tests/emu_sdboot.py
(tests/sample_result_full.bin), the CLI wrapper, and the error paths.  Needs no hardware and no unicorn."""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
sys.path.insert(0, ROOT)
import read_result as rr  # noqa: E402

SAMPLE = os.path.join(HERE, "sample_result_full.bin")


def main():
    raw = open(SAMPLE, "rb").read()
    d = rr.decode(raw)
    assert d["status"] == 1 and d["variant"] == 4 and d["branch"] == 1
    assert d["txlog"] == rr.STOCK_TX_FULL
    assert d["stat_byte"] == 0x24 and d["ver_u16"] == 0xC8
    assert d["regs"]["x_fel_target"] == 0xFFFF0020 and d["divisor"] == 54
    assert [s["req"] for s in d["slots"]] == [0x16, 0x12, 0x14, 0x26]
    assert d["slots"][2]["frame"].hex() == "aa5504" "0c" "00112233445566778899aabb" "04bf"
    txt = rr.fmt(d)
    for needle in ("status=DONE", "variant=full", "branch=LAUNCH (0x1998)", "derived stock sequence",
                   "returned to FEL at ffff0020", "PE4=0"):
        assert needle in txt, needle
    # CLI, offline
    out = subprocess.run([sys.executable, "-I", os.path.join(ROOT, "read_result.py"), "--dump", SAMPLE],
                         capture_output=True, text=True, check=True).stdout
    assert out.strip() == txt.strip()
    out = subprocess.run([os.path.join(ROOT, "read_result.sh"), "--print-only"], capture_output=True,
                         text=True, check=True).stdout
    assert "sunxi-fel ver" in out and "read 0xAC00 0x880" in out
    # error paths
    for bad in (b"\x5a" * rr.SIZE, raw[:100]):
        try:
            rr.decode(bad)
        except ValueError:
            pass
        else:
            raise AssertionError("decode accepted a bad block")
    # 'RUNNING' status (image never finished) is reported, not hidden
    r2 = bytearray(raw)
    r2[8:12] = (0xAA).to_bytes(4, "little")
    assert "RUNNING (never finished!)" in rr.fmt(rr.decode(bytes(r2)))
    print("DECODE TESTS: ALL OK")


if __name__ == "__main__":
    main()
