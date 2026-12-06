# emu_mmio.py FUNC_VA [r0 r1 r2 r3 [stackword...]] : emulate an app function on app_ram.bin, log all MMIO (0x01c00000-0x01ffffff) reads/writes.
# Calls to rt_thread_delay(0x800d98d8) and printf (0x800df29c) are stubbed.
import sys
from unicorn import *
from unicorn.arm_const import *
ram=open('/home/d1st3f/et15c/analysis/hwspec/app_ram.bin','rb').read()
mu=Uc(UC_ARCH_ARM,UC_MODE_ARM)
mu.mem_map(0x0,0x100000)
mu.mem_map(0x80000000,0x02000000); mu.mem_write(0x80080000,ram)
mu.mem_map(0x01c00000,0x400000)
STOP=0x80000100
mu.mem_write(0x80170e08,(0x01e00000).to_bytes(4,"little"))  # DEFE base ptr set by 0x800858d0
stubs={0x800d98d8:0,0x800df29c:0}
args=[int(x,0) for x in sys.argv[2:]]
fn=int(sys.argv[1],0)
def hc(uc,addr,size,ud):
    if addr in stubs:
        uc.reg_write(UC_ARM_REG_R0,stubs[addr]); uc.reg_write(UC_ARM_REG_PC,uc.reg_read(UC_ARM_REG_LR))
mu.hook_add(UC_HOOK_CODE,hc)
def hw(uc,acc,addr,size,val,ud):
    pc=uc.reg_read(UC_ARM_REG_PC)
    print('%s %08x %s %08x  @%08x'%('W' if acc==UC_MEM_WRITE else 'R',addr,'=' ,val if acc==UC_MEM_WRITE else int.from_bytes(uc.mem_read(addr,size),'little'),pc))
mu.hook_add(UC_HOOK_MEM_WRITE|UC_HOOK_MEM_READ,hw,begin=0x01c00000,end=0x01ffffff)
sp=0x81f00000
for i,a in enumerate(args[4:]): mu.mem_write(sp+4*i,a.to_bytes(4,'little'))
for i,a in enumerate(args[:4]): mu.reg_write(UC_ARM_REG_R0+i,a)
mu.reg_write(UC_ARM_REG_SP,sp); mu.reg_write(UC_ARM_REG_LR,STOP)
try: mu.emu_start(fn,STOP,count=2000000)
except UcError as e: print('ERR',e,hex(mu.reg_read(UC_ARM_REG_PC)))
