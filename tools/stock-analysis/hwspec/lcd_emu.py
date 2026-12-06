# lcd_emu.py - generic unicorn harness: run one function of bootloader or app and log MMIO accesses.
# usage: python -I lcd_emu.py {bl|app} FUNC_HEX [args...] [--reads ADDR=VAL,...] [--max N] [--quiet-reads]
#        [--skip FUNC_HEX[=RET]]...  (stub out functions: return immediately with r0=RET) [--echo] [--calls]
# MMIO = 0x01C00000-0x01FFFFFF.  Reads return 0 unless overridden (or last written value with --echo).
import sys, struct
from unicorn import *
from unicorn.arm_const import *
args=sys.argv[1:]
which=args.pop(0); func=int(args.pop(0),16)
pre=None; fargs=[]; reads={}; maxn=5_000_000; skips={}; echo=False; quiet=False; trace_calls=False; memw=[]
while args:
    a=args.pop(0)
    if a=='--reads':
        for kv in args.pop(0).split(','):
            k,v=kv.split('='); reads[int(k,16)]=int(v,16)
    elif a=='--max': maxn=int(args.pop(0))
    elif a=='--skip':
        s=args.pop(0); f,_,r=s.partition('='); skips[int(f,16)]=int(r,16) if r else 0
    elif a=='--echo': echo=True
    elif a=='--quiet-reads': quiet=True
    elif a=='--calls': trace_calls=True
    elif a=='--pre':
        pre=args.pop(0)
    elif a=='--poke':   # ADDR=VAL32 into RAM before run
        k,v=args.pop(0).split('='); memw.append((int(k,16),int(v,16)))
    else: fargs.append(int(a,0))
mu=Uc(UC_ARCH_ARM,UC_MODE_ARM)
mu.mem_map(0x80000000,0x02000000)
if which=='bl':
    mu.mem_write(0x80000000,open('/home/d1st3f/et15c/analysis/perf/bl.bin','rb').read())
    mu.mem_write(0x80014734,open('/home/d1st3f/et15c/analysis/perf/bl_rw.bin','rb').read())
else:
    mu.mem_write(0x80080000,open('/home/d1st3f/et15c/dev/out/app_decrypted_0x80080000.bin','rb').read())
for k,v in memw: mu.mem_write(k,struct.pack('<I',v))
mu.mem_map(0x01C00000,0x00400000)
mu.mem_map(0x0,0x10000)
STOP=0x0000FFF0
mu.mem_write(STOP,b'\xfe\xff\xff\xea')
shadow={}
def hook_mem(uc,acc,addr,size,val,ud):
    pc=uc.reg_read(UC_ARM_REG_PC)
    if acc==UC_MEM_WRITE:
        shadow[addr]=val
        print(f"W {addr:08x} <= {val:08x} (sz{size}) pc={pc:08x}")
    else:
        v=reads.get(addr, shadow.get(addr,0) if echo else 0)
        uc.mem_write(addr,struct.pack('<I',v)[:size] if size<=4 else b'\0'*size)
        if not quiet: print(f"R {addr:08x} -> {v:08x} pc={pc:08x}")
mu.hook_add(UC_HOOK_MEM_READ|UC_HOOK_MEM_WRITE,hook_mem,begin=0x01C00000,end=0x01FFFFFF)
def hook_code(uc,addr,size,ud):
    if addr in skips:
        lr=uc.reg_read(UC_ARM_REG_LR)
        print(f"CALL-SKIP {addr:08x}(r0={uc.reg_read(UC_ARM_REG_R0):#x}, r1={uc.reg_read(UC_ARM_REG_R1):#x}, r2={uc.reg_read(UC_ARM_REG_R2):#x}, r3={uc.reg_read(UC_ARM_REG_R3):#x}) lr={lr:08x}")
        uc.reg_write(UC_ARM_REG_R0,skips[addr]); uc.reg_write(UC_ARM_REG_PC,lr)
for f in skips: mu.hook_add(UC_HOOK_CODE,hook_code,begin=f,end=f)
if trace_calls:
    def hc(uc,addr,size,ud):
        b=uc.mem_read(addr,4)
        if b[3]&0x0f==0x0b:  # BL
            off=struct.unpack('<i',bytes(b[:3])+(b'\xff' if b[2]&0x80 else b'\0'))[0]
            t=(addr+8+off*4)&0xffffffff
            print(f"BL {addr:08x} -> {t:08x} r0={uc.reg_read(UC_ARM_REG_R0):#x} r1={uc.reg_read(UC_ARM_REG_R1):#x} r2={uc.reg_read(UC_ARM_REG_R2):#x} r3={uc.reg_read(UC_ARM_REG_R3):#x}")
    mu.hook_add(UC_HOOK_CODE,hc)
if pre:
    st,sp_=pre.split(':'); mu.reg_write(UC_ARM_REG_SP,0x81F80000); mu.reg_write(UC_ARM_REG_CPSR,0x1d3)
    mu.emu_start(int(st,16),int(sp_,16),count=50_000_000); print('PRE done')
regs=[UC_ARM_REG_R0,UC_ARM_REG_R1,UC_ARM_REG_R2,UC_ARM_REG_R3]
sp=0x81F00000
for i,v in enumerate(fargs[:4]): mu.reg_write(regs[i],v&0xffffffff)
for i,v in enumerate(fargs[4:]): mu.mem_write(sp+4*i,struct.pack('<I',v&0xffffffff))
mu.reg_write(UC_ARM_REG_SP,sp)
mu.reg_write(UC_ARM_REG_LR,STOP)
mu.reg_write(UC_ARM_REG_CPSR,0x1d3)
try:
    mu.emu_start(func,STOP,count=maxn)
    print("DONE r0=%#x"%mu.reg_read(UC_ARM_REG_R0))
except UcError as e:
    print("ERR",e,"pc=%08x"%mu.reg_read(UC_ARM_REG_PC))
