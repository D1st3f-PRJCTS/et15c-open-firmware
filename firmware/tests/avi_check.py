#!/usr/bin/env python3
"""
Strict host parser for the screen recordings (src/rec.c): RIFF AVI 1.0, one MJPG stream, idx1. Checks every structural rule a
player relies on and returns the facts. Also usable from the command line: avi_check.py file.avi
"""
import struct
import sys


def fourcc(b, o):
    return bytes(b[o:o + 4]).decode("latin-1")


def parse(data, need_index=True):
    """-> dict(frames, w, h, us, rate, scale, chunks=[(pos, size)], idx=[(flags, off, size)], movi=(start, end), preview=bytes|None)"""
    assert fourcc(data, 0) == "RIFF" and fourcc(data, 8) == "AVI ", "not RIFF AVI"
    riff = struct.unpack_from("<I", data, 4)[0]
    assert riff + 8 <= len(data), ("RIFF size beyond the file", riff + 8, len(data))
    end = riff + 8
    pos, out = 12, {}
    out["preview"] = None
    while pos + 8 <= end:
        cid, size = fourcc(data, pos), struct.unpack_from("<I", data, pos + 4)[0]
        body = pos + 8
        assert body + size <= end, ("chunk beyond RIFF", cid, pos, size)
        if cid == "LIST":
            kind = fourcc(data, body)
            if kind == "hdrl":
                p = body + 4
                assert fourcc(data, p) == "avih" and struct.unpack_from("<I", data, p + 4)[0] == 56
                a = struct.unpack_from("<14I", data, p + 8)
                out.update(us=a[0], flags=a[3], frames=a[4], streams=a[6], sugg=a[7], w=a[8], h=a[9], reserved=a[10:14])
                assert out["streams"] == 1
                p += 8 + 56
                assert fourcc(data, p) == "LIST" and fourcc(data, p + 8) == "strl"
                q = p + 12
                assert fourcc(data, q) == "strh" and struct.unpack_from("<I", data, q + 4)[0] == 56
                assert fourcc(data, q + 8) == "vids" and fourcc(data, q + 12) == "MJPG"
                sh = struct.unpack_from("<4s4sIHHIIIIIIII4h", data, q + 8)
                out.update(scale=sh[6], rate=sh[7], length=sh[9])
                q += 8 + 56
                assert fourcc(data, q) == "strf" and struct.unpack_from("<I", data, q + 4)[0] == 40
                bi = struct.unpack_from("<IiiHH4sI", data, q + 8)
                assert bi[0] == 40 and bi[1] == out["w"] and bi[2] == out["h"] and bi[5] == b"MJPG", bi
            elif kind == "movi":
                out["movi"] = (body + 4, body + size)
                chunks, p = [], body + 4
                while p + 8 <= body + size:
                    c, n = fourcc(data, p), struct.unpack_from("<I", data, p + 4)[0]
                    assert p + 8 + n <= body + size, ("chunk beyond movi", p, n)
                    if c == "00dc":
                        assert data[p + 8:p + 10] == b"\xff\xd8" and data[p + 8 + n - 2:p + 8 + n] == b"\xff\xd9", ("not a JPEG", p)
                        chunks.append((p, n))
                    p += 8 + n + (n & 1)
                out["chunks"] = chunks
        elif cid == "JUNK" and data[body:body + 8] == b"ET15PREV":
            w, h, fmt = struct.unpack_from("<HHH", data, body + 8)
            out["preview"] = (w, h, bytes(data[body + 16:body + 16 + w * h * 2]))
        elif cid == "idx1":
            ents = [struct.unpack_from("<4sIII", data, body + 16 * i) for i in range(size // 16)]
            out["idx"] = [(f, o, n) for c, f, o, n in ents if c == b"00dc"]
        pos = body + size + (size & 1)
    assert "movi" in out, "no movi list"
    if need_index:
        assert "idx" in out, "no idx1"
        assert out["flags"] & 0x10, "AVIF_HASINDEX missing"
        ms = out["movi"][0] - 4                     # offsets count from the "movi" fourcc
        assert len(out["idx"]) == len(out["chunks"]), (len(out["idx"]), len(out["chunks"]))
        for (f, o, n), (p, cn) in zip(out["idx"], out["chunks"]):
            assert f & 0x10 and ms + o == p and n == cn, ("index entry", f, o, n, p, cn)
    assert out["frames"] == len(out["chunks"]) == out["length"], (out["frames"], len(out["chunks"]), out["length"])
    return out


if __name__ == "__main__":
    d = open(sys.argv[1], "rb").read()
    r = parse(d, need_index="--noindex" not in sys.argv)
    print("%d frames %dx%d, %.2f fps (rate %d / scale %d), %d bytes" % (r["frames"], r["w"], r["h"], r["rate"] / max(1, r["scale"]),
                                                                     r["rate"], r["scale"], len(d)))
