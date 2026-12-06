# cmdargs.py: for each call to sensor-cmd send 0x800ad66c, recover r0(class) r1(sub) r2(rw) and data stores by backward scan
import re,sys
L=open('/home/d1st3f/et15c/analysis/hwspec/app.asm').read().splitlines()
idx={l[:8]:i for i,l in enumerate(L)}
tgt=sys.argv[1] if len(sys.argv)>1 else '800ad66c'
for i,l in enumerate(L):
    if 'bl #0x'+tgt not in l: continue
    regs={}
    win=[]
    for j in range(i-1,max(i-30,0),-1):
        s=L[j]
        if re.search(r'\bbl #0x800ad(66c|468)\b',s) or re.search(r'pop \{.*pc\}|push \{',s): break
        ins=s[27:]
        win.append(s[:8]+' '+ins.strip())
        m=re.match(r'\s*(mov|mvn)\s+(r[0-3]), (.*)',ins)
        if m and m.group(2) not in regs: regs[m.group(2)]=m.group(1)+' '+m.group(3)
    print(l[:8], {k:regs.get(k) for k in ('r0','r1','r2')})
    for w in reversed(win[:14]):
        if re.search(r'(str|strb|strh) |r3, sp|mov r[0-3]|ldr r[0-3]',w): print('    ',w)
