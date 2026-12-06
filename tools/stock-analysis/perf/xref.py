# xref.py asmfile addr... : print containing function start (nearest push..lr before) and BL callers of that start
import sys,re
lines=open(sys.argv[1]).read().splitlines()
addrs=[int(l[:8],16) for l in lines]
import bisect
for a in sys.argv[2:]:
    a=int(a,16)
    i=bisect.bisect_right(addrs,a)-1
    j=i
    while j>0 and not re.search(r'push \{.*lr\}|stmdb sp!', lines[j]): j-=1
    st=addrs[j]
    callers=[l[:8] for l in lines if re.search(r'\bbl[a-z]* #0x%08x\b'%st,l) or re.search(r'\bb[a-z]* #0x%08x\b'%st,l)]
    print(f"{a:08x} in func {st:08x}; callers: {' '.join(callers[:20])} ({len(callers)})")
