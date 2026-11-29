# avbfix.py DUAL_IMG STOCK_PARTITION_DUMP OUT : full-partition image with the
# stock vbmeta moved behind DUAL_IMG and a footer that points at it
import struct, sys
dual, stock, out = sys.argv[1:4]
d = open(dual, 'rb').read(); s = open(stock, 'rb').read()
psize = len(s)
f = s[-64:]
assert f[:4] == b'AVBf'
maj, mn, orig, vo, vs = struct.unpack('>II3Q', f[4:36])
vb = s[vo:vo + vs]
assert vb[:4] == b'AVB0'
off = (len(d) + 4095) & ~4095
assert off + vs + 64 <= psize
img = bytearray(psize)
img[:len(d)] = d
img[off:off + vs] = vb
img[-64:] = b'AVBf' + struct.pack('>II3Q', maj, mn, off, off, vs) + b'\0' * 28
open(out, 'wb').write(img)
print('vbmeta at %#x, image %d' % (off, len(img)))
