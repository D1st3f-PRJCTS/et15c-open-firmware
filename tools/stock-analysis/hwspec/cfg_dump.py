# cfg_dump.py: dump flash 0x44000..0x46000 config region, verify CRC16 of 0x34-byte settings block
import struct,sys
f=open('/home/d1st3f/et15c/et15c-stock-SVer119.bin','rb').read()
app=open('/home/d1st3f/et15c/dev/out/app_decrypted_0x80080000.bin','rb').read()
tbl=struct.unpack_from('<256H',app,0x80106260-0x80080000)
def crc(b,init=0xffff):
    c=init
    for x in b: c=((c<<8)&0xff00)^tbl[((c>>8)^x)&0xff]
    return c
blk=bytearray(f[0x44000:0x44034])
print('table[1]=%#x (poly)'%tbl[1])
for o in range(0,0x40,16): print('%05x'%(0x44000+o),f[0x44000+o:0x44010+o].hex(' '))
stored=struct.unpack_from('<H',blk,0x30)[0]
b2=bytearray(blk); b2[0x30:0x32]=b'\0\0'
print('stored %#06x computed %#06x'%(stored,crc(b2)))
# non-FF areas in 0x44000-0x47000
for a in range(0x44000,0x47000,0x100):
    s=f[a:a+0x100]
    if s!=b'\xff'*0x100: print('nonFF at %#x'%a, s[:32].hex(' '))
