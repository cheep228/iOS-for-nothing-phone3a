# mkdual.py SHIM_IMAGE ANDROID_IMAGE PAYLOAD OUT_BOOTIMG
import struct, sys
shim, andr, pay, out = sys.argv[1:5]
s = bytearray(open(shim, 'rb').read())
a = open(andr, 'rb').read()
p = open(pay, 'rb').read()
al = lambda x, n: (x + n - 1) & ~(n - 1)
assert a[56:60] == b'ARM\x64' and p[:8] == b'SWEETXNU'
a_img = struct.unpack_from('<Q', a, 16)[0]
hdr_off = al(len(s), 0x1000)
a_off = 0x200000
assert hdr_off + 0x1000 <= a_off
p_off = al(a_off + len(a), 0x1000)
total = p_off + len(p)
image_size = al(max(total, a_off + a_img) + 0x200000, 0x1000)
s += b'\0' * (hdr_off - len(s))
s += struct.pack('<8s4Q', b'DUALBOOT', a_off, len(a), p_off, len(p))
s += b'\0' * (a_off - len(s)) + a
s += b'\0' * (p_off - len(s)) + p
struct.pack_into('<Q', s, 16, image_size)
# boot image v4, page 4096, kernel only (init_boot / vendor_boot supply ramdisks)
h = struct.pack('<8s4I4II', b'ANDROID!', len(s), 0, 0, 1584, 0, 0, 0, 0, 4)
h += b'\0' * 1536 + struct.pack('<I', 0)
assert len(h) == 1584
img = h + b'\0' * (4096 - len(h)) + bytes(s) + b'\0' * (al(len(s), 4096) - len(s))
open(out, 'wb').write(img)
print('kernel %d image_size %#x payload_off %#x boot.img %d (%.1f MB of 96)' % (len(s), image_size, p_off, len(img), len(img) / 2**20))
