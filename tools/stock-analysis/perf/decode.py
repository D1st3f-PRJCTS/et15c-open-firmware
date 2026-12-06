# Decode XOR-obfuscated regions of the dump into separate files (analysis only).
import sys
d=open('/home/d1st3f/et15c/et15c-stock-SVer119.bin','rb').read()
def x(b,k): return bytes(c^k for c in b)
open('s1_plain.bin','wb').write(d[0:0x4e00])
open('r1_x53.bin','wb').write(x(d[0x4e00:0x20000],0x53))
open('r2_xbd.bin','wb').write(x(d[0x80000:0x1a0000],0xbd))
# bootloader: header at 0x6000 (size field incl. 0x20 header), body XOR 0x53, runs at 0x80000000
import struct
sz=struct.unpack('<I',d[0x6000:0x6004])[0]
open('bl.bin','wb').write(x(d[0x6020:0x6000+sz],0x53))
