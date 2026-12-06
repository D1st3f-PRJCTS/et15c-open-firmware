# gpio_callargs.py asm target_hex [nregs=4]: for each BL/B to target, show constant r0..r3 from previous ~14 instrs (stops at bl/pop/branch labels)
import sys,re
lines=open(sys.argv[1]).read().splitlines()
tgt=sys.argv[2].lower(); n=int(sys.argv[3]) if len(sys.argv)>3 else 4
pat=re.compile(r'\sb(l)?[a-z]{0,2} #0x%s\b'%tgt)
ins=re.compile(r'^([0-9a-f]{8}) \[[0-9a-f]+\] [0-9a-f]+\s+(\w+)\s+(.*)$')
for i,l in enumerate(lines):
    if not pat.search(l): continue
    vals={}
    for j in range(i-1,max(i-16,0),-1):
        m=ins.match(lines[j])
        if not m: break
        mn,ops=m.group(2),m.group(3)
        if mn.startswith('bl') or mn.startswith('pop') or mn in('b','bx'): break
        mm=re.match(r'(r\d|sb|sl|fp|ip), (.*)',ops)
        if not mm: continue
        r=mm.group(1)
        if r in vals: continue
        src=mm.group(2)
        lit=re.search(r'; =(0x[0-9a-f]+)',ops)
        if mn.startswith('mov') or mn.startswith('mvn'): vals[r]=mn+' '+src
        elif mn.startswith('ldr') and lit: vals[r]=lit.group(1)
        else: vals[r]=mn+' '+src
    # resolve reg-to-reg moves
    out=[]
    for k in range(n):
        r='r%d'%k; v=vals.get(r,'?')
        mm=re.match(r'mov (r\d|sb|sl|fp|r1\d)$',v)
        if mm and mm.group(1) in vals: v=vals[mm.group(1)]+'('+mm.group(1)+')'
        out.append(f'{r}={v}')
    print(l[:8],' '.join(out))
