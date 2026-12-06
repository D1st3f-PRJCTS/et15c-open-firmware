# Prints candidate patch sites with raw flash bytes, decoded instruction and the proposed new raw bytes.
# READ-ONLY: never writes the dump. Bootloader: raw = plain ^ 0x53 (flash = 0x6020 + (va-0x80000000)).
# App: raw = plain ^ 0xBD (flash = 0x80000 + (va-0x80080000)); first 0x100 bytes of every 4 KiB app block are
# additionally AES-CBC encrypted with a per-device key -> such sites are flagged.
import struct,capstone
F=open('/home/d1st3f/et15c/et15c-stock-SVer119.bin','rb').read()
md=capstone.Cs(capstone.CS_ARCH_ARM,capstone.CS_MODE_ARM)
def site(kind,va,new_plain_word,desc):
    if kind=='bl': off=0x6020+(va-0x80000000); k=0x53; aes=False
    else: off=0x80000+(va-0x80080000); k=0xbd; aes=((va-0x80080000)&0xfff)<0x100
    raw=F[off:off+4]; plain=bytes(b^k for b in raw)
    ins=next(md.disasm(plain,va),None)
    newraw=bytes(b^k for b in struct.pack('<I',new_plain_word)) if new_plain_word is not None else b''
    newins=next(md.disasm(struct.pack('<I',new_plain_word),va),None) if new_plain_word is not None else None
    print(f"{kind:3} va={va:08x} flash=0x{off:06x} raw={raw.hex()} plain={plain.hex()} '{ins.mnemonic} {ins.op_str}'"
          + (f" -> raw={newraw.hex()} '{newins.mnemonic} {newins.op_str}'" if newins else '') + (" [AES!]" if aes else '') + f"  # {desc}")
# bootloader
site('bl',0x8000257c,0xe3a00064,'delay_ms(2000) before jumping to app -> 100')
site('bl',0x80002588,0xe3a00000,'delay_ms(1000) before jumping to app -> 0')
site('bl',0x80000994,0xe3a00064,'eGON.EXE path delay_ms(2000) (not taken on stock image)')
site('bl',0x800009a8,0xe3a0400a,'eGON.EXE path 200x10ms wait loop count (not taken on stock)')
site('bl',0x80007988,None,'LCD reset delay 50ms'); site('bl',0x8000799c,None,'LCD reset delay 100ms')
site('bl',0x800079b0,None,'LCD reset delay 100ms'); site('bl',0x80007c38,None,'LCD sleep-out 120ms'); site('bl',0x80007c48,None,'LCD 50ms')
site('bl',0x80002518,0xea000007,'app CRC (raw) compare beq->b (needed if app is patched)')
site('bl',0x80002548,0xea00000a,'app CRC (decoded) compare beq->b (needed if app is patched)')
# app
site('app',0x8010845c+0x1c,None,'MMU region attr word for DRAM 0x80000000-0x81FFFFFF (0x00000C1A = WT)')
site('app',0x800b676c,0xe3a01010,'LVGL display refresh period 30ms -> 16ms')
site('app',0x800c0564,0xe3a01010,'LVGL indev(read) period 30ms -> 16ms (assumed indev timer)')
site('app',0x80086e54,0xe3a00064,'IR thread: rt_thread_delay(1000) before sensor init -> 100')
site('app',0x80086e78,0xe3a00064,'IR thread: rt_thread_delay(500) after sensor init -> 100')
site('app',0x80086f10,0xe3a00f7d,'IR thread: rt_thread_delay(2000) before frame loop -> 500')
site('app',0x800ad4c8,None,'sensor cmd: rt_thread_delay(20) before status poll (x~20 at init, on key presses)')
site('app',0x800d1e04,None,'main(): rt_thread_delay(100)')
