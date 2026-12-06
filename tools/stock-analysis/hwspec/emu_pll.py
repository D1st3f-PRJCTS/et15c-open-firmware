# emu_pll.py: emulate app CPU-PLL setter 0x8008996c(600000000) called from startup 0x80080064->0x800d7f68; log MMIO writes
from unicorn import *
from unicorn.arm_const import *
ram=open('/home/d1st3f/et15c/analysis/hwspec/app_ram.bin','rb').read()
mu=Uc(UC_ARCH_ARM,UC_MODE_ARM)
mu.mem_map(0x80000000,0x02000000); mu.mem_write(0x80080000,ram)
mu.mem_map(0x01c20000,0x1000)
mu.mem_write(0x01c20000,(0x10000000).to_bytes(4,'little'))
def hw(uc,acc,addr,size,val,ud):
    print('W %08x = %08x'%(addr,val))
    if addr==0x01c20000: uc.mem_write(addr,(val|0x10000000).to_bytes(4,'little'))
mu.hook_add(UC_HOOK_MEM_WRITE,hw,begin=0x01c20000,end=0x01c20fff)
mu.reg_write(UC_ARM_REG_R0,600000000); mu.reg_write(UC_ARM_REG_SP,0x81f00000); mu.reg_write(UC_ARM_REG_LR,0x80000100)
mu.emu_start(0x8008996c,0x80000100,count=100000)
