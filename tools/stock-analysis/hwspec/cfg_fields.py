# cfg_fields.py: list accesses to settings struct (ptr at 0x801701d0 -> 0x801a2c28) fields: [ptr,#off]
import re,sys,collections
L=open('/home/d1st3f/et15c/analysis/hwspec/app.asm').read().splitlines()
acc=collections.defaultdict(list)
for i,l in enumerate(L):
    if '; =0x801701d0' not in l and '; =0x801a2c28' not in l: continue
    m=re.search(r'ldr (\w+), \[pc',l); 
    if not m: continue
    base=m.group(1); direct='0x801a2c28' in l
    regs={base} if direct else set(); ptrreg=None if direct else base
    for j in range(i+1,min(i+40,len(L))):
        s=L[j]
        if ptrreg:
            m=re.search(r'\] \w+\s+ldr (\w+), \[%s\]$'%ptrreg,s)
            if m: regs.add(m.group(1))
        for r in list(regs):
            m=re.search(r'\] \w+\s+(ldr\w*|str\w*) (\w+), \[%s, #(0x[0-9a-f]+|\d+)\]'%r,s)
            if m: acc[int(m.group(3),0)].append((s[:8],m.group(1)))
            elif re.search(r'\] \w+\s+(ldr\w*|str\w*) %s, \[%s\]$'%(r,r),s): pass
            elif re.search(r'\] \w+\s+(ldr\w*|str\w*|ldrb|ldrh)\s+(\w+), \[%s\]$'%r,s):
                mm=re.search(r'\] \w+\s+(\w+)',s); acc[0].append((s[:8],mm.group(1)))
        # stop if base reg overwritten by mov/ldr other
        if re.search(r'\] \w+\s+(bl|bx|pop)',s) and j>i+3: break
for off in sorted(acc):
    v=acc[off]; print(f"+0x{off:02x}: {len(v):3d}  "+' '.join(f"{a}:{o}" for a,o in v[:14]))
