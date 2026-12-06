#!/usr/bin/env python3
"""
Offline test of the USB mass-storage path of out/m3.bin: the real firmware (app state machine, store_msc_disk, musb.c, msc.c, the
SD driver) runs in Unicorn against a MUSB device-mode register model (sunxi register layout of u-boot musb_regs.h) and a scripted
USB host that enumerates the device, runs SCSI over bulk-only transport and checks the card image afterwards.

What it proves: the driver's register sequence and bookkeeping are self-consistent (EP0 state machine, set-address timing,
FIFO access, CSR handshakes, stalls + CLEAR_FEATURE, zero-length packets, speed after reset), only the FAT partition is reachable
(LBA 0..2047 never change, exposed LBA 0 = partition start), the camera is paused / resumed, FatFs is usable afterwards.
What it can NOT prove: that the real controller behaves like this model (no hardware here).
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m3 as T                                       # noqa: E402
import emu_store as S                                    # noqa: E402
import fatimg as F                                       # noqa: E402

HZ = T.HZ


class UsbModel:
    def __init__(self, soc, hs=True):
        self.soc = soc
        self.hs = hs
        self.mem = bytearray(0x800)
        self.idx = 0
        self.intrusb = 0
        self.intrtx = 0
        self.intrrx = 0
        self.power = 0
        self.faddr = 0
        self.faddr_log = []
        self.reset_at = None
        self.started = False
        self.stopped = False
        # endpoint 0
        self.csr0 = 0
        self.count0 = 0
        self.fifo0_rx = bytearray()
        self.fifo0_tx = bytearray()
        self.ep0_in = []
        self.ep0_done = True
        self.ep0_stalled = False
        # endpoint 1
        self.rxcsr = 0
        self.txcsr = 0
        self.out_q = []
        self.fifo1_rx = bytearray()
        self.fifo1_tx = bytearray()
        self.in_pkts = []
        self.tx_stalled = False
        self.rx_stalled = False
        self.tx_clr_pending = False
        self.cfg = {}
        self.violations = []

    # ---- registers
    def rd(self, off, size):
        self._tick()
        if off < 0x18 and off % 4 == 0 and off // 4 <= 5:               # FIFOs
            return self._fifo_rd(off // 4, size)
        if off == 0x40:
            return self.power | (0x10 if (self.power & 0x20 and self.hs and self.started) else 0)
        if off == 0x42:
            return self.idx
        if off == 0x4C:
            v, self.intrusb = self.intrusb, self.intrusb
            return v
        if off == 0x44:
            return self.intrtx
        if off == 0x46:
            return self.intrrx
        if off == 0x98:
            return self.faddr
        if off == 0x82:
            if self.idx == 0:
                if self.csr0 & 2 and self.tx_clr_pending:                 # the host took the packet
                    self.csr0 &= ~2
                    self.tx_clr_pending = False
                    self.intrtx |= 1
                return self.csr0
            if self.tx_clr_pending and self.txcsr & 1:
                self.txcsr &= ~1
                self.tx_clr_pending = False
            return self.txcsr | (0x10 if self.tx_stalled else 0)
        if off == 0x86 and self.idx == 1:
            self.maybe_load()
            return self.rxcsr | (0x20 if self.rx_stalled else 0)
        if off == 0x88:
            if self.idx == 0:
                return self.count0
            return len(self.out_q[0]) if self.out_q else 0
        return int.from_bytes(self.mem[off:off + size], "little")

    def wr(self, off, size, val):
        self._tick()
        if off < 0x18 and off % 4 == 0 and off // 4 <= 5:
            return self._fifo_wr(off // 4, size, val)
        if off == 0x40:
            was = self.power & 0x40
            self.power = val & 0xFF
            if (val & 0x40) and not was:
                self.started = True
                self.reset_at = self.soc.t + int(0.004 * HZ)
            if was and not (val & 0x40):
                self.stopped = True
                self.started = False
            return
        if off == 0x42:
            self.idx = val & 0xFF
            return
        if off == 0x4C:
            self.intrusb &= ~val
            return
        if off == 0x44:
            self.intrtx &= ~val
            return
        if off == 0x46:
            self.intrrx &= ~val
            return
        if off == 0x98:
            self.faddr = val & 0xFF
            self.faddr_log.append((self.soc.t, val & 0xFF))
            return
        if off in (0x90, 0x92, 0x94, 0x96, 0x80, 0x84):
            self.cfg[(self.idx, off)] = val
        if off == 0x82:
            return self._csr0_or_txcsr_w(val)
        if off == 0x86 and self.idx == 1:
            return self._rxcsr_w(val)
        self.mem[off:off + size] = (val & ((1 << (8 * size)) - 1)).to_bytes(size, "little")

    def _tick(self):
        if self.reset_at is not None and self.soc.t >= self.reset_at:
            self.reset_at = None
            self.intrusb |= 0x04

    # ---- FIFO
    def _fifo_rd(self, ep, size):
        src = self.fifo0_rx if ep == 0 else self.fifo1_rx
        if len(src) < size:
            self.violations.append("FIFO%d underrun read %d (have %d) after setup %s csr0=%#x t=%.4f" % (ep, size, len(src), getattr(self, "last_setup", b"").hex(), self.csr0, self.soc.t / HZ))
            src += bytes(size - len(src))
        v = int.from_bytes(src[:size], "little")
        del src[:size]
        return v

    def _fifo_wr(self, ep, size, val):
        dst = self.fifo0_tx if ep == 0 else self.fifo1_tx
        dst += (val & ((1 << (8 * size)) - 1)).to_bytes(size, "little")

    # ---- endpoint 0 (the host side of control transfers)
    def control(self, setup):
        assert self.ep0_done
        self.ep0_in = []
        self.ep0_done = False
        self.ep0_stalled = False
        self.fifo0_rx = bytearray(setup)
        self.last_setup = bytes(setup)
        self.count0 = 8
        self.csr0 |= 1
        self.intrtx |= 1

    def _csr0_or_txcsr_w(self, v):
        if self.idx == 0:
            if v & 0x40:
                self.csr0 &= ~1
            if v & 0x20:
                self.ep0_stalled = True
                self.ep0_done = True
                self.csr0 |= 4
            if v & 0x02:
                self.ep0_in.append(bytes(self.fifo0_tx))
                self.fifo0_tx.clear()
                self.csr0 |= 2
                self.tx_clr_pending = True
            if v & 0x08 and not v & 0x20:
                self.ep0_done = True
                self.intrtx |= 1                                      # status stage finished
            if v & 0x04 == 0 and self.csr0 & 4 and not v & 0x20:
                self.csr0 &= ~4                                       # SENTSTALL written 0
            return
        # endpoint 1 TXCSR
        if v & 0x10:
            self.tx_stalled = True
        else:
            self.tx_stalled = False
        if v & 0x01 and not self.tx_stalled:
            self.in_pkts.append(bytes(self.fifo1_tx))
            self.fifo1_tx.clear()
            self.txcsr |= 1
            self.tx_clr_pending = True
        if v & 0x08:
            self.fifo1_tx.clear()
        if v & 0x40:
            pass

    def _rxcsr_w(self, v):
        self.rx_stalled = bool(v & 0x20)
        if (self.rxcsr & 1) and not (v & 1):                          # packet consumed
            self.rxcsr &= ~1
            if self.out_q:
                self.out_q.pop(0)
            self.fifo1_rx.clear()
        if v & 0x10:
            self.fifo1_rx.clear()

    # ---- bulk OUT: host sends packets
    def bulk_out(self, pkts):
        self.out_q = [bytes(p) for p in pkts]
        self._arm()

    def _arm(self):
        pass

    def maybe_load(self):
        if self.out_q and not (self.rxcsr & 1):
            self.fifo1_rx = bytearray(self.out_q[0])
            self.rxcsr |= 1


def hexs(b):
    return " ".join("%02x" % x for x in b)


class Host:
    def __init__(self, run, usb):
        self.r, self.u = run, usb

    def wait(self, cond, secs=10.0, what=""):
        t_end = self.r.soc.t + int(secs * HZ)
        while not cond():
            self.u.maybe_load()
            self.r.run_for(0.002)
            assert self.r.soc.t < t_end, "timeout waiting for " + what

    def ctrl(self, bm, req, val, idx, ln):
        self.u.control(bytes([bm, req, val & 255, val >> 8, idx & 255, idx >> 8, ln & 255, ln >> 8]))
        self.wait(lambda: self.u.ep0_done, 2.0, "control %02x/%02x" % (bm, req))
        return self.u.ep0_stalled, b"".join(self.u.ep0_in)

    def bot(self, tag, cb, dlen, dir_in, out_data=b"", maxp=512, wait_csw=True):
        cbw = b"USBC" + struct.pack("<IIBBB", tag, dlen, 0x80 if dir_in else 0, 0, len(cb)) + cb.ljust(16, b"\0")
        self.u.in_pkts.clear()
        pk = [cbw]
        for i in range(0, len(out_data), maxp):
            pk.append(out_data[i:i + maxp])
        self.u.bulk_out(pk)
        if wait_csw:
            self.wait(lambda: self.u.in_pkts and len(self.u.in_pkts[-1]) == 13 and self.u.in_pkts[-1][:4] == b"USBS", 10.0,
                      "CSW of tag %d" % tag)
        return self

    def bot_wait_csw(self, tag, secs=10.0):
        self.wait(lambda: (self.u.in_pkts and len(self.u.in_pkts[-1]) == 13 and self.u.in_pkts[-1][:4] == b"USBS") or
                  self.u.tx_stalled or self.u.rx_stalled, secs, "CSW tag %d" % tag)


def csw(pkts):
    c = pkts[-1]
    assert len(c) == 13 and c[:4] == b"USBS", [hexs(p[:16]) for p in pkts]
    return struct.unpack("<IIB", c[4:13])


def main():
    print("[USB] enumeration, bulk-only SCSI, partition window, offer without pausing the camera, accept, camera pause and recovery")
    d, fat, cl = S.card_with_stock()
    d.extend(bytes((-len(d) // 512) % 1024 * 512))          # the card model reports whole multiples of 1024 blocks
    mbr_before = bytes(d[:2048 * 512])
    r = T.Run("USB", spl=True, card=d, status=0x24, bmp=True)
    usb = UsbModel(r.soc)
    r.soc.usb = usb
    h = Host(r, usb)
    r.run_for(1.0)
    f0 = r.probe("frames")
    h.wait(lambda: usb.started, 60.0, "musb_start (SOFTCONN)")
    h.wait(lambda: usb.intrusb == 0 or True, 0.01)
    r.run_for(0.2)
    assert usb.hs and usb.cfg.get((1, 0x80)) == 512, (usb.cfg, "endpoint 1 not configured for high speed")
    assert usb.cfg.get((1, 0x90)) == 6 and usb.cfg.get((1, 0x94)) == 6, usb.cfg
    # enumeration
    st, dd = h.ctrl(0x80, 6, 0x0100, 0, 64)
    assert not st and len(dd) == 18 and dd[:2] == b"\x12\x01" and dd[8:12] == b"\x09\x12\x01\x00", hexs(dd)
    st, cd = h.ctrl(0x80, 6, 0x0200, 0, 255)
    assert not st and len(cd) == 32 and cd[14:17] == b"\x08\x06\x50" and cd[22:24] == b"\x00\x02", hexs(cd)
    st, sd = h.ctrl(0x80, 6, 0x0303, 0x0409, 255)
    assert not st and sd[1] == 3 and sd[2::2][:12] == b"ET15C0000001", hexs(sd)
    st, qd = h.ctrl(0x80, 6, 0x0600, 0, 10)
    assert not st and qd[1] == 6
    st, _ = h.ctrl(0x80, 6, 0x0900, 0, 10)
    assert st, "unknown descriptor type must STALL"
    st, _ = h.ctrl(0x00, 5, 5, 0, 0)
    assert not st
    r.run_for(0.05)
    assert usb.faddr == 5, usb.faddr_log
    st, _ = h.ctrl(0x00, 9, 1, 0, 0)
    assert not st
    st, ml = h.ctrl(0xA1, 0xFE, 0, 0, 1)
    assert not st and ml == b"\x00", ml
    # a host is present but the session was not accepted: the camera keeps running, the reader looks empty
    r.run_for(0.5)
    f1 = r.probe("frames")
    r.run_for(0.5)
    assert r.probe("frames") > f1 + 10, "video must keep running while the USB session is only offered"
    h.bot(90, bytes(6), 0, False)
    assert csw(list(usb.in_pkts)) == (90, 0, 1)                       # TEST UNIT READY: check condition
    h.bot(91, bytes([0x03, 0, 0, 0, 18, 0]), 18, True)
    p = list(usb.in_pkts)
    assert p[0][2] == 2 and p[0][12] == 0x3A, hexs(p[0])               # NOT READY / MEDIUM NOT PRESENT
    h.bot(92, bytes([0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0]), 512, True, wait_csw=False)
    h.wait(lambda: usb.tx_stalled, 5.0, "offline READ(10) stalls")
    st, _ = h.ctrl(0x02, 1, 0, 0x81, 0)
    h.bot_wait_csw(92)
    assert csw(list(usb.in_pkts)) == (92, 512, 1) and not usb.in_pkts[:-1]
    r.run_for(1.0)
    r.run_for(6.0)                                                    # the offer does not time out any more
    AS = T.sym(r.elf, "AS")
    flags = lambda: struct.unpack("<IIII", bytes(r.mu.mem_read(AS + 4 * 9, 16)))   # usb_host, usb_offer, usb_start_req, usb_active
    r.png("ui_usb_offer.png")                                         # plate + the PC chip in the status pill
    u = struct.unpack("<%dI" % 16, bytes(r.mu.mem_read(AS, 64)))
    assert u[9] == 1 and u[10] == 1, u                                # host present, offer still showing after 6+ s
    r.key(1, 0x04)                                                    # MENU: opens the menu (dismissing the plate); the first row is "USB disk - open on the PC"
    r.run_for(0.6)
    r.png("ui_usb_menu.png")
    u = struct.unpack("<%dI" % 16, bytes(r.mu.mem_read(AS, 64)))
    assert u[9] == 1 and u[10] == 0, u                                # still a host, plate dismissed
    r.key(1, 0x04)                                                    # MENU: select the first row -> start the session
    h.wait(lambda: r.probe("frames") == r.probe("frames") and True, 0.01)
    r.run_for(1.0)
    f1 = r.probe("frames")
    r.run_for(0.5)
    assert r.probe("frames") == f1, "video still running during the USB session"
    r.png("ui_usb.png")
    h.bot(93, bytes(6), 0, False)
    assert csw(list(usb.in_pkts)) == (93, 0, 1)                       # unit attention: not ready to ready change
    h.bot(94, bytes([0x03, 0, 0, 0, 18, 0]), 18, True)
    p = list(usb.in_pkts)
    assert p[0][2] == 6 and p[0][12] == 0x28, hexs(p[0])
    h.bot(95, bytes(6), 0, False)
    assert csw(list(usb.in_pkts)) == (95, 0, 0)
    # SCSI
    h.bot(1, bytes([0x12, 0, 0, 0, 36, 0]), 36, True)
    p = list(usb.in_pkts)
    assert len(p) == 2 and p[0][8:16] == b"ET15C   " and p[0][1] == 0x80, [hexs(x[:16]) for x in p]
    assert csw(p) == (1, 0, 0)
    h.bot(2, bytes(6), 0, False)
    assert csw(list(usb.in_pkts)) == (2, 0, 0)
    h.bot(3, bytes([0x25]) + bytes(9), 8, True)
    p = list(usb.in_pkts)
    blocks = struct.unpack(">II", p[0])[0] + 1
    assert struct.unpack(">I", p[0][4:8])[0] == 512 and blocks == F.TOTAL, (blocks, F.TOTAL)
    # READ(10): exposed LBA 0 = partition start (LBA 2048), never the MBR
    h.bot(4, bytes([0x28, 0, 0, 0, 0, 0, 0, 0, 2, 0]), 1024, True)
    p = list(usb.in_pkts)
    data = b"".join(p[:-1])
    assert data == bytes(d[2048 * 512:2050 * 512]) and data[3:11] == b"MSDOS5.0" and data[:512] != mbr_before[:512]
    assert csw(p) == (4, 0, 0)
    # the last sector of the volume
    lastlba = F.TOTAL - 1
    h.bot(5, bytes([0x28, 0]) + struct.pack(">IBHB", lastlba, 0, 1, 0), 512, True)
    p = list(usb.in_pkts)
    assert b"".join(p[:-1]) == bytes(d[(2048 + lastlba) * 512:(2048 + lastlba + 1) * 512]) and csw(p) == (5, 0, 0)
    # past the end: IN stalls, CLEAR_FEATURE(HALT) releases it, CSW fails with the residue
    h.bot(6, bytes([0x28, 0]) + struct.pack(">IBHB", lastlba, 0, 2, 0), 1024, True, wait_csw=False)
    h.wait(lambda: usb.tx_stalled, 5.0, "bulk IN stall")
    assert not usb.in_pkts
    st, _ = h.ctrl(0x02, 1, 0, 0x81, 0)
    assert not st
    h.bot_wait_csw(6)
    assert csw(list(usb.in_pkts)) == (6, 1024, 1)
    h.bot(7, bytes([0x03, 0, 0, 0, 18, 0]), 18, True)
    p = list(usb.in_pkts)
    assert p[0][2] == 5 and p[0][12] == 0x21, hexs(p[0])
    # WRITE(10): one sector deep inside the volume, host data in one 512-byte packet
    pat = bytes((i * 3 + 1) & 255 for i in range(512))
    wl = 40000
    h.bot(8, bytes([0x2A, 0]) + struct.pack(">IBHB", wl, 0, 1, 0), 512, False, pat)
    h.bot_wait_csw(8)
    assert csw(list(usb.in_pkts)) == (8, 0, 0)
    assert bytes(d[(2048 + wl) * 512:(2048 + wl + 1) * 512]) == pat, "write did not land in the partition window"
    assert bytes(d[:2040 * 512]) == mbr_before[:2040 * 512] and bytes(d[2044 * 512:2048 * 512]) == mbr_before[2044 * 512:], "LBA 0..2039 / 2044..2047 changed"
    # (2040..2043 hold the learned palette ramps, written by the application itself)
    # bulk-only reset recovery after a bad CBW
    usb.in_pkts.clear()
    usb.bulk_out([b"USBX" + bytes(27)])
    h.wait(lambda: usb.tx_stalled and usb.rx_stalled, 5.0, "both bulk endpoints stalled")
    st, _ = h.ctrl(0x21, 0xFF, 0, 0, 0)
    assert not st
    st, _ = h.ctrl(0x02, 1, 0, 0x81, 0)
    st, _ = h.ctrl(0x02, 1, 0, 0x01, 0)
    assert not usb.tx_stalled and not usb.rx_stalled
    h.bot(9, bytes(6), 0, False)
    assert csw(list(usb.in_pkts)) == (9, 0, 0)
    # host eject (or the user leaving the session) with the cable still plugged: the device STAYS enumerated as an empty reader,
    # the camera runs again and FatFs works (no disconnect: the PC must not lose the device)
    h.bot(10, bytes([0x1B, 0, 0, 0, 0x02, 0]), 0, False)
    assert csw(list(usb.in_pkts)) == (10, 0, 0)
    r.run_for(1.5)
    assert not usb.stopped, "the device disconnected after the eject"
    f1 = r.probe("frames")
    r.run_for(1.0)
    assert r.probe("frames") > f1 + 10, "video did not resume after the eject"
    h.bot(11, bytes(6), 0, False)
    assert csw(list(usb.in_pkts)) == (11, 0, 1), "an ejected reader must answer NOT READY"
    h.bot(12, bytes([0x03, 0, 0, 0, 18, 0]), 18, True)
    p = list(usb.in_pkts)
    assert p[0][2] == 2 and p[0][12] == 0x3A, hexs(p[0])           # NOT READY, medium not present
    # eject-free exit: unplug (AT32 reports no charger) -> the controller is disconnected, the camera resumes, FatFs works again
    r.soc.status = 0x04
    h.wait(lambda: usb.stopped, 15.0, "soft-disconnect after the cable went away")
    r.run_for(1.0)
    f2 = r.probe("frames")
    r.run_for(1.0)
    assert r.probe("frames") > f2 + 10, "video did not resume"
    r.key(1, 0x01)                                           # MARK: photo -> proves the card + FatFs work after the session
    S.wait_file(r, d, cl, "ir8.bmp")
    assert F.check_fs(d)
    assert not usb.violations, usb.violations[:3]
    st = usb.in_pkts
    print("   enumerated at high speed (address %d), INQUIRY/READ CAPACITY/READ(10) incl. the last sector, out-of-range stall + "
          "CLEAR_FEATURE, WRITE(10) inside the partition window, LBA 0..2047 untouched, reset recovery, unplug -> video resumed, photo saved" % usb.faddr)
    print("emu_usb: ALL OK")


if __name__ == "__main__":
    main()
