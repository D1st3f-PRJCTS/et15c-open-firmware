# Linear disassembler with literal-pool annotation.
# usage: tdis.py file base start end mode(arm|thumb)
import sys,capstone,re,struct
f,base,s,e,mode=sys.argv[1],int(sys.argv[2],0),int(sys.argv[3],0),int(sys.argv[4],0),sys.argv[5]
d=open(f,'rb').read()
def w32(a):
    o=a-base
    return struct.unpack('<I',d[o:o+4])[0] if 0<=o<=len(d)-4 else None
th = mode=='thumb'
md=capstone.Cs(capstone.CS_ARCH_ARM,capstone.CS_MODE_THUMB if th else capstone.CS_MODE_ARM)
md.detail=False
step=2 if th else 4
o=s
rx=re.compile(r'\[pc, #(-?0x[0-9a-f]+|-?\d+)\]')
while o<e:
    ins=list(md.disasm(d[o:o+4],base+o,1))
    if not ins:
        print(f"{base+o:08x} [{o:06x}] .data {d[o:o+step].hex()}"); o+=step; continue
    i=ins[0]
    cmt=''
    m=rx.search(i.op_str)
    if m and i.mnemonic.startswith('ldr'):
        imm=int(m.group(1),0)
        pc=((base+o+4)&~3) if th else base+o+8
        v=w32(pc+imm)
        cmt=f' ; =0x{v:08x}' if v is not None else ''
    print(f"{base+o:08x} [{o:06x}] {i.bytes.hex():8s} {i.mnemonic} {i.op_str}{cmt}")
    o+=i.size
