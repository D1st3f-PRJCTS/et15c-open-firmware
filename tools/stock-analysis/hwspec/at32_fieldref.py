# at32_fieldref.py asm base_hex off1,off2,... : find ldr/str [reg,#off] where reg was loaded with =base within 30 previous lines
import sys,re
L=open(sys.argv[1]).read().splitlines(); base=sys.argv[2].lower(); offs=[int(x,0) for x in sys.argv[3].split(',')]
for i,l in enumerate(L):
    m=re.search(r'\s(ldr|str)(b|h|sb|sh)?\w*\s+(\w+), \[(\w+), #(0x[0-9a-f]+|\d+)\]',l)
    if not m or int(m.group(5),0) not in offs: continue
    reg=m.group(4)
    for j in range(i-1,max(i-40,0),-1):
        if re.search(r'\s%s, \[pc, #[^\]]+\] ; =0x%s$'%(reg,base),L[j]) : print(l); break
        if re.search(r'\s(mov|ldr|add|sub)\w*\s+%s, '%reg,L[j]): break
