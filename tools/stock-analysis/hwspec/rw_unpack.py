# rw_unpack.py: emulate the app's own scatter-load (RW decompress) with unicorn -> app_ram.bin (VA 0x80080000.., RW initialised, ZI zero)
from unicorn import *
from unicorn.arm_const import *
import struct
A='/home/d1st3f/et15c/dev/out/app_decrypted_0x80080000.bin'
d=open(A,'rb').read()
B=0x80080000
mu=Uc(UC_ARCH_ARM,UC_MODE_ARM)
mu.mem_map(0x80000000,0x02000000)
mu.mem_write(B,d)
# region table at 0x80080274 relative
tb=B+0x274
base,lim=struct.unpack('<2I',d[0x274:0x27c]); base+=tb; lim+=tb
STOP=0x80000100
for o in range(base,lim,16):
    src,dst,ln,fn=struct.unpack('<4I',mu.mem_read(o,16))
    mu.reg_write(UC_ARM_REG_R0,src);mu.reg_write(UC_ARM_REG_R1,dst);mu.reg_write(UC_ARM_REG_R2,ln)
    mu.reg_write(UC_ARM_REG_SP,0x81f00000); mu.reg_write(UC_ARM_REG_LR,STOP)
    mu.emu_start(fn,STOP,count=200000000)
    print('region',hex(src),hex(dst),hex(ln),hex(fn),'done')
ram=bytes(mu.mem_read(B,0x80691670-B))
open('/home/d1st3f/et15c/analysis/hwspec/app_ram.bin','wb').write(ram)
print('ok',hex(len(ram)))
