# usage: dis.py file base start end [thumb]
import sys,capstone
f,base,s,e=sys.argv[1],int(sys.argv[2],0),int(sys.argv[3],0),int(sys.argv[4],0)
d=open(f,'rb').read()
md=capstone.Cs(capstone.CS_ARCH_ARM,capstone.CS_MODE_ARM)
o=s
while o<e:
    ins=list(md.disasm(d[o:o+4],base+o))
    w=int.from_bytes(d[o:o+4],'little')
    if ins: i=ins[0]; print(f"{base+o:08x} [{o:06x}] {w:08x}  {i.mnemonic} {i.op_str}")
    else: print(f"{base+o:08x} [{o:06x}] {w:08x}  .word")
    o+=4
