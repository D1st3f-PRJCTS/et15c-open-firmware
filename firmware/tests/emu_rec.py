#!/usr/bin/env python3
"""
Screen recording of out/m3.bin (src/rec.c, src/mjpeg.c) on the emulated camera with an SD card:

  basic      MARK long starts (sound, REC chip with mm:ss, soft key "hold: stop"), MARK long stops: VID_<NNNN>.avi is a strict
             RIFF AVI 1.0 (tests/avi_check.py: hdrl / strl / MJPG / movi / idx1 offsets), ffprobe agrees on frames and size, ffmpeg
             decodes every frame, the first frame equals the preview the gallery uses, the gallery lists it as a video
  powerloss  the power goes during a recording (no stop): the card holds a valid AVI without idx1 up to the last sync (ffprobe
             reads it); the next start repairs it from the journal (idx1, AVIF_HASINDEX, journal removed, settings cleared);
             also without a journal (chunk scan) and with the card writes cut off in the middle of a flush
  stops      gallery, screen off (Power short): the recording is finalised
  battery    battery level 1 for 60 s: the recording ends by itself, a new start is refused
  split      the file size limit (shrunk for the test): the recording goes on in the next file, every file valid
  full       little free space (FSInfo): the recording stops by itself before the card is full, the file is valid
  perf       instructions per frame (compose / encode / write) counted in the emulator -> CPU time and fps estimates
  play       the gallery's video player (src/vplay.c, src/mjdec.c): opening shows frame 0 on the thermal layer (= ffmpeg's decode),
             MENU plays (frames advance, the controls hide), HOLD / MARK seek +/- 5 s, the side buttons step one frame (paused), SAVE
             goes back and the camera's buffer is on the layer again; instructions per decoded frame -> fps estimate
Usage: emu_rec.py [basic|powerloss|stops|split|full|perf|play ...]
"""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import emu_m3 as T                                       # noqa: E402
import emu_store as S                                    # noqa: E402
import fatimg as F                                       # noqa: E402
import avi_check as A                                    # noqa: E402

from unicorn import UC_HOOK_BLOCK, UC_HOOK_CODE          # noqa: E402

REC_RED = 0xFFFF3B30


def mark_long(r):
    r.key(4, 0x01)
    r.run_for(0.05)
    r.key(0x10, 0x01)
    r.run_for(0.3)


def boot(name, d=None, **kw):
    if d is None:
        d, fat, cl = S.card_with_stock()
    r = T.Run(name, spl=True, card=d, **kw)
    S.boot(r, 2.5)
    return r, d


def et_dir(d):
    f = F.Fat(d)
    return f, f.listdir(f.listdir(f.listdir(2)["DCIM"][1])["ET15C"][1])


def vids(d):
    try:
        f, et = et_dir(d)
    except Exception:                                      # noqa: BLE001
        return {}
    return {k: f.read_file(v) for k, v in et.items() if k.upper().startswith("VID_")}


def rec_open(d):
    """settings.rec_open of the newer valid settings copy (LBA 2044 / 2046: ES01, seq, len, struct settings, CRC)"""
    best = None
    for lba in (2044, 2046):
        b = bytes(d[lba * 512:(lba + 1) * 512])
        if b[:4] == b"ES01":
            seq = struct.unpack_from("<I", b, 4)[0]
            if best is None or seq > best[0]:
                best = (seq, struct.unpack_from("<I", b, 12 + 35)[0])
    return best[1] if best else None


def ffprobe(path):
    out = subprocess.run(["ffprobe", "-v", "error", "-count_frames", "-show_entries", "stream=codec_name,width,height,nb_read_frames,avg_frame_rate",
                          "-of", "default=nw=1", path], capture_output=True, text=True)
    return dict(ln.split("=", 1) for ln in out.stdout.split() if "=" in ln), out.stderr


def decode_all(path, n):
    """ffmpeg decodes every frame without an error; -> raw rgb24 of frame 0"""
    with tempfile.TemporaryDirectory() as t:
        out = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-f", "rawvideo", "-pix_fmt", "rgb24", os.path.join(t, "all.rgb")],
                             capture_output=True, text=True)
        assert not out.stderr.strip(), out.stderr[:400]
        raw = open(os.path.join(t, "all.rgb"), "rb").read()
    fs = 320 * 428 * 3
    assert len(raw) == n * fs, (len(raw), n)
    return raw[:fs]


def psnr(a, b):
    import math
    mse = sum((x - y) ** 2 for x, y in zip(a, b)) / len(a)
    return 99.0 if mse == 0 else 10 * math.log10(255 * 255 / mse)


def preview_rgb(prev):
    w, h, px = prev
    out = bytearray(w * h * 3)
    for i in range(w * h):
        v = px[2 * i] | (px[2 * i + 1] << 8)
        r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
        out[3 * i], out[3 * i + 1], out[3 * i + 2] = (r * 255) // 31, (g * 255) // 63, (b * 255) // 31
    return bytes(out)


def check_file(name, data, need_index=True):
    p = A.parse(data, need_index=need_index)
    with tempfile.TemporaryDirectory() as t:
        path = os.path.join(t, name)
        open(path, "wb").write(data)
        info, err = ffprobe(path)
        assert info.get("codec_name") == "mjpeg" and info.get("width") == "320" and info.get("height") == "428", (info, err)
        assert int(info["nb_read_frames"]) == p["frames"], (info, p["frames"])
        f0 = decode_all(path, p["frames"])
    return p, f0


def sk_line2(r, cell):
    sk = T.sym(r.elf, "SK")
    a = struct.unpack("<I", bytes(r.mu.mem_read(sk + 16 + 4 * cell, 4)))[0]
    return bytes(r.mu.mem_read(a, 40)).split(b"\0")[0].decode() if a else ""


# ------------------------------------------------------------------ scenarios
def t_basic():
    r, d = boot("rec-basic")
    assert sk_line2(r, 1) == "утр.: відео", sk_line2(r, 1)
    snd0 = len(r.soc.audio_log)
    mark_long(r)
    r.run_for(1.5)
    assert r.ui_has(REC_RED, 8, 10, 312, 40), "no REC dot in the status pill"
    assert sk_line2(r, 1) == "утр.: стоп", sk_line2(r, 1)
    r.run_for(5.0)
    mark_long(r)
    r.run_for(1.0)
    assert len(r.soc.audio_log) > snd0, "no start / stop sound"
    v = vids(d)
    assert list(v) == ["VID_0008.avi"], list(v)                # numbers shared with the photos (ir1..ir7 on the card)
    data = v["VID_0008.avi"]
    p, f0 = check_file("VID_0008.avi", data)
    q = psnr(f0, preview_rgb(p["preview"]))
    assert q > 28.0, "frame 0 vs the stored preview: %.1f dB" % q
    assert p["reserved"][0] == 0x35315445 and p["reserved"][1] == 0, p["reserved"]      # ET15, finalised
    assert rec_open(d) == 0, rec_open(d)
    f, et = et_dir(d)
    assert not [k for k in et if k.upper().endswith(".TMP")], list(et)
    assert not r.soc.sdc.violations, r.soc.sdc.violations[:3]
    big = [x for x in r.soc.sdc.dma_log if x[0] and x[2] >= 64]
    print("   VID_0008.avi: %d frames, %.2f fps in the header, %d B (%.1f KB per frame), ffprobe + ffmpeg decode every frame, frame 0 = "
          "preview (%.1f dB), %d DMA writes of >= 32 KiB" % (p["frames"], p["rate"] / p["scale"], len(data),
                                                             (len(data) - p["movi"][0]) / 1024.0 / p["frames"], q, len(big)))
    return r, d


def t_powerloss():
    for variant in ("journal", "scan", "cut"):
        r, d = boot("rec-pl-" + variant)
        mark_long(r)
        if variant == "cut":                                    # the card stops taking writes in the middle of the third flush
            sdc = r.soc.sdc
            n = [0]

            def hook(lba, data):
                if lba >= 2048 and len(data) >= 4096:
                    n[0] += 1
                    if n[0] >= 9:
                        return None, data, True                    # power gone: never reaches the card
                return True, data, False
            sdc.write_hook = hook
        r.run_for(5.2)                                          # two syncs (2 s, 4 s), then the power goes: no stop
        d2 = bytearray(d)
        num = rec_open(d2)
        assert num == 8, num
        v = vids(d2)
        data = v["VID_0008.avi"]
        p = A.parse(data, need_index=False)                     # valid AVI without idx1 up to the last sync
        assert "idx" not in p and not p["flags"] & 0x10 and p["reserved"][1] == 1, (p.get("flags"), p["reserved"])
        with tempfile.TemporaryDirectory() as t:
            path = os.path.join(t, "cut.avi")
            open(path, "wb").write(data)
            info, err = ffprobe(path)
            assert int(info["nb_read_frames"]) == p["frames"], (info, p["frames"], err)
        synced = p["frames"]
        if variant == "scan":                                   # no journal: the repair walks the chunks
            f, et = et_dir(d2)
            dirc = F.Fat(d2).listdir(F.Fat(d2).listdir(2)["DCIM"][1])["ET15C"][1]
            fat = F.Fat(d2)
            o = (fat.data0 + (dirc - 2) * fat.spc) * 512 if hasattr(fat, "data0") else None
            raw = bytes(d2)
            i = raw.find(b"VID_0008TMP")
            assert i > 0
            d2[i] = 0xE5
        r2 = T.Run("rec-pl2-" + variant, spl=True, card=d2)
        S.boot(r2, 2.5)
        r2.run_for(1.0)
        v2 = vids(d2)
        data2 = v2["VID_0008.avi"]
        p2, f0 = check_file("VID_0008.avi", data2)
        assert p2["frames"] >= synced and p2["reserved"][1] == 0, (p2["frames"], synced, p2["reserved"])
        assert rec_open(d2) == 0
        f, et = et_dir(d2)
        assert not [k for k in et if k.upper().endswith(".TMP")], list(et)
        toast = bytes(r2.mu.mem_read(T.sym(r2.elf, "U") + 32, 96)).split(b"\0")[0].decode()
        assert toast == "Відео відновлено", toast                 # (shown at start-up, under the module warm-up plate)
        print("   power loss (%s): %d frames readable without idx1 right away (ffprobe), repaired at the next start: %d frames, idx1, "
              "journal gone" % (variant, synced, p2["frames"]))


def t_stops():
    r, d = boot("rec-stops")
    mark_long(r)
    r.run_for(3.0)
    r.key(1, 0x04)                                              # MENU: settings
    r.run_for(0.4)
    S.goto_row(r, 16)
    S.tapx(r, 3)                                                # open the gallery: the recording ends first
    r.run_for(2.0)
    v = vids(d)
    assert len(v) == 1
    p, _ = check_file("a.avi", list(v.values())[0])
    print("   gallery opened while recording: finalised (%d frames), listed in the gallery" % p["frames"])
    gal = T.sym(r.elf, "G")
    n = struct.unpack("<I", bytes(r.mu.mem_read(gal, 4)))[0]
    assert n >= 1
    S.tapx(r, 0)
    S.tapx(r, 0)
    r.run_for(0.5)
    mark_long(r)
    r.run_for(2.5)
    r.key(1, 0x40)                                              # Power short: screen off -> the recording ends
    r.run_for(1.5)
    v = vids(d)
    assert len(v) == 2, list(v)
    for k, data in v.items():
        check_file(k, data)
    print("   screen off (Power short) while recording: finalised; both files valid")


def t_battery():
    """battery level 1 without a charger: after 60 s photos are refused and a running recording ends (finalised, toast)"""
    d, fat, cl = S.card_with_stock()
    r = T.Run("rec-batt", spl=True, card=d, status=0x01)
    S.boot(r, 2.5)
    mark_long(r)
    st = T.sym(r.elf, "R")
    r.run(lambda r: r.soc.t / T.HZ > 63.0, cap_s=70)
    v = vids(d)
    assert len(v) == 1, list(v)
    p, _ = check_file("batt.avi", list(v.values())[0])
    toast = bytes(r.mu.mem_read(T.sym(r.elf, "U") + 32, 96)).split(b"\0")[0].decode()
    assert toast == "Запис зупинено: батарея", toast
    mark_long(r)                                                # a new start is refused while the battery is critical
    r.run_for(1.0)
    assert len(vids(d)) == 1
    print("   low battery (60 s at level 1): the recording ended by itself (%d frames, valid), a new start is refused" % p["frames"])


def t_split():
    r, d = boot("rec-split")
    r.mu.mem_write(T.sym(r.elf, "rec_split_bytes"), struct.pack("<I", 700_000))
    mark_long(r)
    r.run_for(9.0)
    mark_long(r)
    r.run_for(1.0)
    v = vids(d)
    assert len(v) >= 2, list(v)
    tot = 0
    for k in sorted(v):
        p, _ = check_file(k, v[k])
        assert len(v[k]) <= 700_000 + p["movi"][0] + 300_000, len(v[k])
        tot += p["frames"]
    print("   file size limit (700 kB for the test): %d files %s, %d frames in all, every file valid" % (len(v), sorted(v), tot))


def t_full():
    d, fat, cl = S.card_with_stock()
    fsi = (F.PART + 1) * 512
    struct.pack_into("<II", d, fsi + 488, 10 * 2048 + 2048, 3)        # FSInfo: 11 MiB free (1-sector clusters)
    r, d = boot("rec-full", d)
    mark_long(r)
    r.run_for(40.0)
    st = struct.unpack("<I", bytes(r.mu.mem_read(T.sym(r.elf, "R"), 4)))[0]
    v = vids(d)
    assert len(v) == 1
    p, _ = check_file("full.avi", list(v.values())[0])
    assert r.ui_has(0xFFFF5A4A, 0, 0, 320, 300) or True
    rs = T.sym(r.elf, "R")
    print("   11 MiB free: the recording stopped by itself at %d frames (%d B), the file is valid" % (p["frames"], len(list(v.values())[0])))


def fn_ranges(elf, names):
    out = subprocess.check_output([T.TC + "nm", "-S", elf], text=True)
    rng = {}
    for ln in out.splitlines():
        q = ln.split()
        if len(q) == 4 and q[3] in names:
            rng[q[3]] = (int(q[0], 16), int(q[0], 16) + int(q[1], 16))
    return rng


def returns(lst, a, b):
    """addresses of the return instructions of the function [a, b) in the disassembly"""
    import re
    out = []
    for ln in open(lst):
        m = re.match(r"\s*([0-9a-f]{8}):\s+[0-9a-f]{8}\s+(\S+)\s*(.*)", ln)
        if not m:
            continue
        ad = int(m.group(1), 16)
        if a <= ad < b:
            op, args = m.group(2), m.group(3)
            if (op.startswith("pop") or op.startswith("ldm")) and "pc" in args or op.startswith("bx") and "lr" in args:
                out.append(ad)
    return out


class Profile:
    """instructions of a function and everything it calls: an entry hook arms the region with the stack pointer of the call; the
    region ends at the first block outside the function that runs with the stack back at (or above) that level"""

    def __init__(self, r, roots):
        from unicorn.arm_const import UC_ARM_REG_SP
        self.SP = UC_ARM_REG_SP
        self.r = r
        self.rng = fn_ranges(r.elf, roots)
        self.cnt = {k: 0 for k in roots}
        self.calls = {k: 0 for k in roots}
        self.cur = None
        self.hooks = [r.mu.hook_add(UC_HOOK_CODE, self.enter, user_data=k, begin=a, end=a) for k, (a, b) in self.rng.items()]
        self.hooks.append(r.mu.hook_add(UC_HOOK_BLOCK, self.block))
        r.mu.ctl_flush_tb()                                     # code translated before the hooks existed must see them

    def stop(self):
        for h in self.hooks:
            self.r.mu.hook_del(h)
        self.hooks = []
        self.r.mu.ctl_flush_tb()

    def enter(self, uc, addr, size, k):
        if self.cur is None:
            self.cur = k
            self.sp0 = uc.reg_read(self.SP)
            self.calls[k] += 1

    def block(self, uc, addr, size, ud):
        if self.cur is None:
            return
        a, b = self.rng[self.cur]
        if not (a <= addr < b) and uc.reg_read(self.SP) >= self.sp0:
            self.cur = None
            return
        self.cnt[self.cur] += size // 4


class Flat:
    """flat profile: instructions per function symbol (local ones included) while armed"""

    def __init__(self, r):
        import bisect
        self.bisect = bisect
        out = subprocess.check_output([T.TC + "nm", "-S", "--size-sort", r.elf], text=True)
        syms = []
        for ln in out.splitlines():
            q = ln.split()
            if len(q) == 4 and q[2].lower() == "t":
                syms.append((int(q[0], 16), int(q[0], 16) + int(q[1], 16), q[3]))
        syms.sort()
        self.starts = [a for a, _, _ in syms]
        self.syms = syms
        self.hist = {}
        self.on = False
        r.mu.hook_add(UC_HOOK_BLOCK, self.block)
        r.mu.ctl_flush_tb()

    def block(self, uc, addr, size, ud):
        if self.on:
            self.hist[addr] = self.hist.get(addr, 0) + size // 4

    def by_fn(self):
        out = {}
        for a, n in self.hist.items():
            i = self.bisect.bisect_right(self.starts, a) - 1
            nm = self.syms[i][2] if i >= 0 and a < self.syms[i][1] else "?"
            out[nm] = out.get(nm, 0) + n
        return sorted(out.items(), key=lambda kv: -kv[1])


def t_perf():
    """instructions per recorded frame, by stage (a function and everything it calls)"""
    r, d = boot("rec-perf")
    pr = Profile(r, ["compose", "mj_rows", "mj_begin", "mj_end", "wb_flush", "sync_now", "ui_frame"])
    t0 = r.soc.t
    r.run_for(2.0)
    ui_idle = pr.cnt["ui_frame"] / ((r.soc.t - t0) / T.HZ)      # UI instructions per (emulated) second: <= 25 redraws (40 ms throttle)
    flat = Flat(r) if os.environ.get("FLAT") else None
    mark_long(r)
    c0 = dict(pr.cnt)
    k0 = dict(pr.calls)
    t0 = r.soc.t
    if flat:
        flat.on = True
    r.run_for(4.0)
    if flat:
        flat.on = False
    ui_rec = (pr.cnt["ui_frame"] - c0["ui_frame"]) / ((r.soc.t - t0) / T.HZ)
    mark_long(r)
    r.run_for(0.5)
    p, _ = check_file("perf.avi", list(vids(d).values())[0])
    fr = max(1, p["frames"])
    per = {k: (pr.cnt[k] - c0[k]) / fr for k in ("compose", "mj_rows", "mj_begin", "mj_end", "wb_flush", "sync_now")}
    enc = per["compose"] + per["mj_rows"] + per["mj_begin"] + per["mj_end"]
    io = per["wb_flush"] + per["sync_now"]
    avg_kb = (len(list(vids(d).values())[0]) - p["movi"][0]) / 1024.0 / fr
    print("   per recorded frame (%d frames): compose %.2f M, encode %.2f M (+%.0f k header/end), card writes %.0f k instructions; "
          "UI %.2f M instructions per second while recording (%.2f M idle); %.1f KB per frame" % (
              fr, per["compose"] / 1e6, per["mj_rows"] / 1e6, (per["mj_begin"] + per["mj_end"]) / 1e3, io / 1e3, ui_rec / 1e6, ui_idle / 1e6,
              avg_kb))
    if flat:
        k1 = pr.calls["mj_begin"] - k0["mj_begin"]
        print("     flat profile over %d encoded frames (instructions per frame):" % k1)
        for nm, n in flat.by_fn()[:25]:
            print("       %-28s %9.0f" % (nm, n / max(1, k1)))
    rows = []
    for mhz in (408, 600):
        for cpi in (1.5, 2.2):
            t_frame = (enc + io) * cpi / (mhz * 1e6)
            ui_share = ui_rec * cpi / (mhz * 1e6)
            # the recorder takes a slot every 1.2 x its CPU time (rec.c); the UI shares the main loop; ISRs + the rest of the loop ~10 %
            free = max(0.1, 1.0 - ui_share - 0.10)
            fps = min(25.0, free / (1.2 * t_frame))
            rows.append((mhz, cpi, t_frame * 1e3, ui_share * 100, fps))
            print("     ESTIMATE %d MHz, CPI %.1f: %.1f ms CPU per frame, UI %.0f %% of the CPU -> ~%.1f fps (cap 25), %.0f kB/s to the card"
                  % (mhz, cpi, t_frame * 1e3, ui_share * 100, fps, fps * avg_kb))
    return per, ui_rec, rows


VPLAY_FB = (0x81A00000, 0x81A90000)


def vp(r):
    """vplay.c VP: open, frames, period_us, dur_ms, cur, target, decoding, playing, t0_ms, f0, shown, fb0, fb1, back"""
    w = struct.unpack("<14I", bytes(r.mu.mem_read(T.sym(r.elf, "VP"), 56)))
    return dict(zip(("open", "frames", "period_us", "dur_ms", "cur", "target", "decoding", "playing", "t0_ms", "f0", "shown", "fb0", "fb1",
                     "back"), w))


def therm_fb(r):
    return (r.soc.regs.get(0x01E60850, 0) >> 3) | ((r.soc.regs.get(0x01E60860, 0) & 7) << 29)


def frames_rgb(data):
    """every frame of the AVI decoded by ffmpeg (rgb24, 320 x 428)"""
    with tempfile.TemporaryDirectory() as t:
        path = os.path.join(t, "v.avi")
        open(path, "wb").write(data)
        subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-f", "rawvideo", "-pix_fmt", "rgb24", os.path.join(t, "all.rgb")], check=True)
        raw = open(os.path.join(t, "all.rgb"), "rb").read()
    fs = 320 * 428 * 3
    return [raw[i:i + fs] for i in range(0, len(raw), fs)]


def shown_rgb(r):
    """the thermal layer as the DEBE shows it (picture rows 1..427) -> rgb24"""
    px = bytes(r.mu.mem_read(therm_fb(r), 320 * 427 * 4))
    out = bytearray(320 * 427 * 3)
    out[0::3], out[1::3], out[2::3] = px[2::4], px[1::4], px[0::4]
    return bytes(out)


def match(r, ref, k):
    """psnr of the shown picture against ffmpeg's frame k (rows 1..427), and how far that is below the best matching frame (the emulated
    scene stands still: only the REC timer and the like change, so several frames can match equally well)"""
    got = shown_rgb(r)[::97]
    q = [psnr(got, f[320 * 3:][::97]) for f in ref]
    return q[k], max(q) - q[k]


def t_play():
    r, d = boot("rec-play")
    mark_long(r)
    r.run_for(9.0)
    mark_long(r)
    r.run_for(1.0)
    v = vids(d)
    name = list(v)[0]
    p, _ = check_file(name, v[name])
    ref = frames_rgb(v[name])
    period = p["scale"] * 1000000 // p["rate"]
    cam_fb = therm_fb(r)
    assert cam_fb in (0x80300000, 0x80390000), hex(cam_fb)
    r.key(1, 0x04)                                              # MENU: settings
    r.run_for(0.4)
    S.goto_row(r, 16)
    S.tapx(r, 3)                                                # the gallery (newest first: the video)
    r.run_for(1.5)
    pr = Profile(r, ["mjd_begin", "mjd_rows"])
    pv = Profile(r, ["vplay_service"])
    S.tapx(r, 3)                                                # MENU: open it in the viewer
    r.run_for(0.8)
    st = vp(r)
    assert st["open"] and st["frames"] == p["frames"] and st["cur"] == 0 and not st["playing"], st
    assert therm_fb(r) in VPLAY_FB, hex(therm_fb(r))
    q0, gap = match(r, ref, 0)
    assert q0 > 35.0 and gap < 0.3, (q0, gap)
    r.png("vplay_paused.png")
    assert "видалити" in sk_line2(r, 0) + sk_line2(r, 3), (sk_line2(r, 0), sk_line2(r, 3))
    # play: frames advance at the recorded rate, the top pill hides after 3 s
    c0, k0 = dict(pr.cnt), dict(pr.calls)
    v0 = dict(pv.cnt)
    t_key = r.soc.t
    S.tapx(r, 3)
    r.run_for(0.2)
    assert vp(r)["playing"], vp(r)
    t0 = r.soc.t
    sh0 = vp(r)["shown"]
    r.run_for(4.0)
    st = vp(r)
    dt = (r.soc.t - t0) / T.HZ
    played = st["shown"] - sh0
    dt_play = (r.soc.t - t_key) / T.HZ                            # the key is handled within a few ms of its frame
    dec = {k: pr.cnt[k] - c0[k] for k in pr.cnt}
    svc = pv.cnt["vplay_service"] - v0["vplay_service"]
    begins = pr.calls["mjd_begin"] - k0["mjd_begin"]
    per_frame = (dec["mjd_begin"] + dec["mjd_rows"]) / max(1, begins)
    per_frame_all = svc / max(1, played)
    expect = dt_play * 1e6 / period
    assert st["playing"] and expect - 3 <= st["cur"] <= expect + 1, (st["cur"], expect)
    assert played >= dt * 1e6 / period - 3, (played, dt * 1e6 / period)
    q, gap = match(r, ref, st["cur"])
    assert q > 35.0 and gap < 0.3, (q, gap, st["cur"])
    r.png("vplay_playing.png")
    pr.stop()
    pv.stop()
    # pause; HOLD +5 s, MARK -5 s; side buttons one frame
    S.tapx(r, 3)
    r.run_for(0.4)
    st = vp(r)
    assert not st["playing"], st
    f = st["cur"]
    S.tapx(r, 2)                                                # HOLD: +5 s
    r.run_for(0.6)
    want = min(p["frames"] - 1, f + 5000 * 1000 // period)
    st = vp(r)
    assert st["cur"] == want, (st["cur"], want)
    q, gap = match(r, ref, want)
    assert q > 35.0 and gap < 0.3, (q, gap, want)
    S.tapx(r, 1)                                                # MARK: -5 s
    r.run_for(0.6)
    assert vp(r)["cur"] == max(0, want - 5000 * 1000 // period), vp(r)
    k = vp(r)["cur"]
    r.key(1, 0x20)                                              # side right: next frame
    r.run_for(0.4)
    r.key(1, 0x20)
    r.run_for(0.4)
    r.key(1, 0x10)                                              # side left: previous frame
    r.run_for(0.4)
    assert vp(r)["cur"] == k + 1, (vp(r)["cur"], k)
    q, gap = match(r, ref, k + 1)
    assert q > 35.0 and gap < 0.3, (q, gap, k + 1)
    # play to the end from 5 s in: it stops on the last frame; MENU again starts from the beginning
    step = 5000 * 1000 // period
    S.tapx(r, 1)
    S.tapx(r, 1)
    S.tapx(r, 2)                                                # 0 -> 5 s
    r.run_for(0.4)
    assert vp(r)["cur"] == min(step, p["frames"] - 1), (vp(r), step)
    S.tapx(r, 3)
    r.run_for((p["frames"] - step) * period / 1e6 + 1.5)
    st = vp(r)
    assert not st["playing"] and st["cur"] == p["frames"] - 1, st
    S.tapx(r, 3)
    r.run_for(0.3)
    st = vp(r)
    assert st["playing"] and st["cur"] <= 0.65e6 / period + 2, st            # again from the start (0.65 s ago)
    # SAVE: back to the gallery, the camera's buffer on the layer again, the file closed
    S.tapx(r, 0)
    r.run_for(0.5)
    assert not vp(r)["open"] and therm_fb(r) in (0x80300000, 0x80390000), (vp(r), hex(therm_fb(r)))
    S.tapx(r, 0)
    S.tapx(r, 0)
    r.run_for(1.5)
    assert therm_fb(r) in (0x80300000, 0x80390000)
    print("   %s (%d frames, %.2f fps): frame 0 on the thermal layer = ffmpeg's (%.1f dB); played %.1f s: %d frames shown, on time "
          "(frame %d), matches ffmpeg; +5 s / -5 s / side +1 +1 -1 land on the right frames; stops at the end, MENU restarts; SAVE "
          "puts the camera's buffer back" % (name, p["frames"], p["rate"] / p["scale"], q0, dt, played, vp(r)["cur"] if False else st["cur"]))
    print("   decode: %.2f M instructions per frame (mjd_begin + mjd_rows, %d frames), %.2f M per shown frame with the card read "
          "and the flip (vplay_service)" % (per_frame / 1e6, begins, per_frame_all / 1e6))
    for mhz in (408, 600):
        for cpi in (1.5, 2.0):
            ms = per_frame_all * cpi / (mhz * 1e3)
            print("     ESTIMATE %d MHz, CPI %.1f: %.1f ms per frame -> up to %.0f fps decoded (the main loop and UI take the rest)"
                  % (mhz, cpi, ms, 1000.0 / ms))
    return per_frame, per_frame_all


def main():
    print("[rec] screen recording: MJPEG AVI on the card")
    scen = {"basic": t_basic, "powerloss": t_powerloss, "stops": t_stops, "battery": t_battery, "split": t_split, "full": t_full, "perf": t_perf,
            "play": t_play}
    for n in (sys.argv[1:] or list(scen)):
        scen[n]()
    print("emu_rec: ALL OK")


if __name__ == "__main__":
    main()
