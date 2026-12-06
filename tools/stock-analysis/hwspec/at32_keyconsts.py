# at32_keyconsts.py asm : collect constants compared against the last-key-code global 0x801701b4 (window after load)
import sys,re,collections
L=open(sys.argv[1]).read().splitlines()
c=collections.defaultdict(list)
for i,l in enumerate(L):
    if '=0x801701b4' in l:
        for j in range(i+1,min(i+40,len(L))):
            m=re.search(r'\b(cmp|cmpne|cmpeq|sub|subs|subne|subsne|cmn|cmnne)\s+\w+, #(0x[0-9a-f]+|\d+)',L[j])
            if m: c[int(m.group(2),0)].append(L[j][:8])
            if re.search(r'\bpop|bx lr',L[j]): break
for k in sorted(c): print(hex(k),len(c[k]),' '.join(c[k][:6]))
