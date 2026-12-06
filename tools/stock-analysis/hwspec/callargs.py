# callargs.py asm target_hex [reg]: list call sites of target with constant value of r0 (or reg) if set in the 8 previous instrs
import sys,re
lines=open(sys.argv[1]).read().splitlines()
tgt=sys.argv[2].lower(); reg=sys.argv[3] if len(sys.argv)>3 else 'r0'
pat=re.compile(r'\bbl[a-z]* #0x%s\b'%tgt)
for i,l in enumerate(lines):
    if pat.search(l):
        val='?'
        for j in range(i-1,max(i-10,0),-1):
            m=re.search(r'\] [0-9a-f]+\s+(mov|mvn|ldr|add|sub)[a-z]*\s+%s, (.*)'%reg,lines[j])
            if m:
                val=m.group(1)+' '+m.group(2); break
            if re.search(r'\bbl[x]? ',lines[j]) or re.search(r'\bpop\b',lines[j]): break
        print(l[:8], val)
