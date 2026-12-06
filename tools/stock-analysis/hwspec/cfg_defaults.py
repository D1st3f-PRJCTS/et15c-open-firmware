# cfg_defaults.py: run app scatterload (0x80080240..0x80080414) in unicorn, print settings pointers/defaults
import struct
from unicorn import *
from unicorn.arm_const import *
mu=Uc(UC_ARCH_ARM,UC_MODE_ARM); mu.mem_map(0x80000000,0x02000000); mu.mem_map(0x01C00000,0x400000)
mu.mem_write(0x80080000,open('/home/d1st3f/et15c/dev/out/app_decrypted_0x80080000.bin','rb').read())
mu.reg_write(UC_ARM_REG_SP,0x81F80000); mu.emu_start(0x80080240,0x80080414,count=50_000_000)
rd=lambda a,n: bytes(mu.mem_read(a,n))
w=lambda a: struct.unpack('<I',rd(a,4))[0]
for a in (0x801701c8,0x801701cc,0x801701d0,0x801701d4,0x801701d8):
    print(hex(a),hex(w(a)))
print('defaults @0x801701dc:',rd(0x801701dc,0x34).hex(' '))
import sys
for a in sys.argv[1:]:
    a,n=a.split(':'); print(a, rd(int(a,16),int(n,16)).hex(' '))
