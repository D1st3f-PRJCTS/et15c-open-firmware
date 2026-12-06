# Find small loops (backward branches) and list the calls made inside the loop body.
import re,sys
lines=open(sys.argv[1]).read().splitlines()
addr=[int(l[:8],16) for l in lines]
idx={a:i for i,a in enumerate(addr)}
interest={int(x,16):n for x,n in (s.split('=') for s in sys.argv[2].split(','))}
maxbody=int(sys.argv[3]) if len(sys.argv)>3 else 120
for i,l in enumerate(lines):
    m=re.search(r'\] [0-9a-f]+\s+b(?:eq|ne|lt|le|gt|ge|lo|hs|hi|ls|mi|pl|cc|cs)?(?:\.w)? #0x([0-9a-f]+)$',l)
    if not m: continue
    t=int(m.group(1),16)
    if t>=addr[i] or t not in idx: continue
    j=idx[t]
    if i-j>maxbody: continue
    calls=[]
    for k in range(j,i+1):
        c=re.search(r'\bblx? #0x([0-9a-f]+)',lines[k])
        if c and int(c.group(1),16) in interest: calls.append(interest[int(c.group(1),16)])
    if calls: print(f"loop {t:08x}-{addr[i]:08x} ({i-j+1} ins): {','.join(calls)}")
