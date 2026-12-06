# Verifies the boot0 CRC16 (table @boot0 0x4b1c, reflected, init 0xFFFF) over the bootloader header/body.
import struct
f=open('/home/d1st3f/et15c/et15c-stock-SVer119.bin','rb').read()
T=struct.unpack('<256H',f[0x4b1c:0x4b1c+512])
def crc(data,c=0xffff):
    for b in data: c=((c>>8)^T[(c^b)&0xff])&0xffff
    return c
sz,_,c_dec_and_raw,_=struct.unpack('<IIII',f[0x6000:0x6010])
h=f[0x6000:0x6010]
print('hdr fields', [hex(x) for x in struct.unpack('<IIHHI',h)])
raw=f[0x6020:0x6000+sz]
dec=bytes(b^0x53 for b in raw)
print('crc(hdr[0:12])',hex(crc(h[:12])))
print('crc(raw)',hex(crc(raw)),'crc(dec)',hex(crc(dec)))
print('T[1]=',hex(T[1]))
print('crc(dec[:hdr+4])',hex(crc(dec[:0x14c04])))
