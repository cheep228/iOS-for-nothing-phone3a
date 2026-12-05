import struct,sys
from capstone import *
src,dst=sys.argv[1],sys.argv[2]
B=bytearray(open(src,'rb').read())
def adrp(pc,rd,tgt):
    imm=((tgt&~0xfff)-(pc&~0xfff))>>12
    return 0x90000000|((imm&3)<<29)|(((imm>>2)&0x7ffff)<<5)|rd
def add(rd,rn,imm): return 0x91000000|(imm<<10)|(rn<<5)|rd
S=0x5b53ec
assert B[S:S+8]==b'Speaker\0'
assert struct.unpack_from('<I',B,0x470454)[0]>>24 in (0x90,0xb0,0xd0,0xf0)
struct.pack_into('<II',B,0x470454,adrp(0x470454,1,S),add(1,1,S&0xfff))
md=Cs(CS_ARCH_ARM64,CS_MODE_ARM)
for i in md.disasm(bytes(B[0x470450:0x470460]),0x470450): print(hex(i.address),i.mnemonic,i.op_str)
open(dst,'wb').write(B)
