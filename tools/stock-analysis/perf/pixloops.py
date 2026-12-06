# Heuristic: list small loops that look like per-pixel image loops (ldrh/ldrb source + table lookup + store), with any calls inside.
import re,sys
lines=open(sys.argv[1]).read().splitlines()
addr=[int(l[:8],16) for l in lines]; idx={a:i for i,a in enumerate(addr)}
for i,l in enumerate(lines):
    m=re.search(r'\] [0-9a-f]+\s+b(?:eq|ne|lt|le|gt|ge|lo|hs|hi|ls|mi|pl)? #0x([0-9a-f]+)$',l)
    if not m: continue
    t=int(m.group(1),16)
    if t>=addr[i] or t not in idx: continue
    j=idx[t]; n=i-j+1
    if n>60: continue
    body=lines[j:i+1]; s='\n'.join(body)
    lut=len(re.findall(r'ldr\w* r\d+, \[r\d+, r\d+, lsl #[12]\]',s))
    st=len(re.findall(r'\bstr[hb]?\b',s))
    mul=len(re.findall(r'\b(mul|mla|smul\w*|umull)\b',s))
    calls=re.findall(r'\bblx? #0x([0-9a-f]+)',s)
    if lut and st:
        print(f"{t:08x}-{addr[i]:08x} n={n} lut={lut} st={st} mul={mul} calls={calls}")
