# sd_wavs.py: list embedded RIFF/WAVE blobs in decrypted app; print fmt and duration
import struct
d=open('/home/d1st3f/et15c/dev/out/app_decrypted_0x80080000.bin','rb').read()
i=0
while True:
    i=d.find(b'WAVEfmt ',i)
    if i<0: break
    r=i-8
    riff=d[r:r+4]; size=struct.unpack_from('<I',d,r+4)[0]
    fmt=struct.unpack_from('<HHIIHH',d,i+8+4)
    j=d.find(b'data',i,i+200); dl=struct.unpack_from('<I',d,j+4)[0] if j>0 else -1
    dur=dl/(fmt[3]) if fmt[3] else 0
    print(f"off {r:#x} VA {0x80080000+r:#x} {riff} riffsize={size} fmt={fmt[0]} ch={fmt[1]} rate={fmt[2]} bps={fmt[5]} data@{j-r if j>0 else -1:#x} len={dl} dur={dur:.3f}s")
    i+=8
