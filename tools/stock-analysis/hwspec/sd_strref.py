# sd_strref.py OFFSET_HEX... : find code referencing string at app offset (VA=0x80080000+off) via literal or add/sub rX,pc,#imm
import sys,re
tg={0x80080000+int(a,16) for a in sys.argv[1:]}
for l in open('/home/d1st3f/et15c/analysis/hwspec/app.asm'):
    va=int(l[:8],16)
    m=re.search(r'(add|sub) \w+, pc, #(0x[0-9a-f]+|\d+)',l)
    if m:
        v=va+8+(int(m.group(2),0)*(1 if m.group(1)=='add' else -1))
        for t in tg:
            if t-0x40<=v<=t: print(l.rstrip(), '-> %08x'%v)
    m=re.search(r'; =0x([0-9a-f]+)',l)
    if m and int(m.group(1),16) in tg: print(l.rstrip())
