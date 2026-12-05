import struct, sys, hashlib
d = open(sys.argv[1], 'rb').read()
count, ml = struct.unpack_from('<II', d, 8)
off = 16 + ml + (-ml % 8)
for i in range(count):
    mode, uid, gid, pl, dl = struct.unpack_from('<IIIIQ', d, off); off += 24
    p = d[off:off+pl].decode(); off += pl + (-pl % 8)
    h = hashlib.sha1(d[off:off+dl]).hexdigest()[:8]
    off += dl + (-dl % 8)
    print('%08x %10d %s %s' % (mode, dl, h, p))
