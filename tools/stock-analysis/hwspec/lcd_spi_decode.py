# lcd_spi_decode.py: parse lcd_emu.py log of bootloader 0x80007964 (panel init) and decode 3-wire 9-bit SPI
# bit-bang: CS=PD12, SCL=PD9, SDA=PD1 (PD_DAT=0x01C2087C), RESET=PA1, PA2 (PA_DAT=0x01C20810); delays 0x8000444c(ms)
import sys,re
pd=0; pa=0; bits=[]; out=[]; cur=None
for l in sys.stdin:
    m=re.match(r'W (\w+) <= (\w+)',l)
    if m:
        a=int(m.group(1),16); v=int(m.group(2),16)
        if a==0x01c2087c:
            old=pd; pd=v
            if (old>>12)&1 and not (pd>>12)&1: bits=[]
            if not (pd>>12)&1 and not (old>>9)&1 and (pd>>9)&1:
                bits.append((pd>>1)&1)
                if len(bits)==9:
                    dc=bits[0]; b=int(''.join(map(str,bits[1:])),2)
                    if dc==0: out.append(f"\nCMD {b:02X}:"); 
                    else: out.append(f" {b:02X}")
                    bits=[]
        elif a==0x01c20810:
            if (pa^v)&2: out.append(f"\n[PA1(RESET) -> {(v>>1)&1}]")
            if (pa^v)&4: out.append(f"\n[PA2 -> {(v>>2)&1}]")
            pa=v
        continue
    m=re.match(r'CALL-SKIP 8000444c\(r0=(\w+)',l)
    if m: out.append(f"\n[delay_ms({int(m.group(1),16)})]")
print(''.join(out))
