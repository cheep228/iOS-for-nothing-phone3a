import struct,sys
B=bytearray(open(sys.argv[1],'rb').read())
dbg='dbg' in sys.argv[3:]
# all alternate VAD specs optional: 'cmp w8,#1; b.ne fail' -> nop the branch
assert struct.unpack_from('<I',B,0x877c8)[0]==0x7100051f, hex(struct.unpack_from('<I',B,0x877c8)[0])
assert (struct.unpack_from('<I',B,0x877cc)[0]&0xff00001f)==0x54000001
struct.pack_into('<I',B,0x877cc,0xd503201f)
n=0
if dbg:
    for lo,hi in ((0x1d8000,0x1dc000),(0x85800,0x88200)):
        for a in range(lo,hi,4):
            if struct.unpack_from('<I',B,a)[0]==0x7100193f and (struct.unpack_from('<I',B,a+4)[0]&0xff00001f)==0x5400000b:
                struct.pack_into('<I',B,a,0x7100013f); n+=1
print('opt patched, dbg gates',n)
open(sys.argv[2],'wb').write(B)
