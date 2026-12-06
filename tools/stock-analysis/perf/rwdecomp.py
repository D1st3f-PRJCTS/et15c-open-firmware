# Emulates ARM armlink RW decompressor (boot0 0xf0..0x142) to recover initialized .data
import sys,struct
d=open(sys.argv[1],'rb').read(); src=int(sys.argv[2],0); n=int(sys.argv[3],0)
out=bytearray(); i=src
while len(out)<n:
    b=d[i]; i+=1
    lit=b&7
    if lit==0: lit=d[i]; i+=1
    run=b>>4
    if run==0: run=d[i]; i+=1
    for _ in range(lit-1): out.append(d[i]); i+=1
    if b&8:
        off=d[i]; i+=1
        p=len(out)-off
        for _ in range(run+2): out.append(out[p]); p+=1
    else:
        out.extend(b'\0'*run)
print('consumed',hex(i-src))
base=int(sys.argv[4],0)
for o in range(0,len(out),16):
    w=out[o:o+16]
    if any(w): print(hex(base+o),w.hex(' '))
