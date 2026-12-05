import struct, sys
# reblob.py IN_PAYLOAD BLOB OUT_PAYLOAD "cmdline" : reuse a built SWEETXNU payload (kernel + ADT) with a new
# jailbreak blob and cmdline - no kernel file needed (the last piece of a --blob payload is the blob).
PAGE = 0x4000; CMDLINE = 0x48; BLL = 608; SEG = CMDLINE + BLL
src, blobp, out, cl = sys.argv[1:5]
d = open(src, 'rb').read()
assert d[:8] == b'SWEETXNU'
ver, n = struct.unpack_from('<II', d, 8)
vb, entry, adt_off, adt_len, kend, pb, ms = struct.unpack_from('<7Q', d, 0x10)
segs = [struct.unpack_from('<4Q', d, SEG + 32 * i) for i in range(n)]
adt = bytearray(d[adt_off:adt_off + adt_len])
i = adt.find(b'SweetPayload\0')
assert i > 0
plen, = struct.unpack_from('<I', adt, i + 32)
assert plen == 16
phys, size = struct.unpack_from('<2Q', adt, i + 36)
bva, bsz, boff, blen = segs[-1]
assert bva - vb + pb == phys and bsz == size and bva + bsz == kend
blob = open(blobp, 'rb').read()
assert blob[:8] == b'SWPLOAD1'
nsz = (len(blob) + PAGE - 1) & ~(PAGE - 1)
struct.pack_into('<Q', adt, i + 44, nsz)
o = bytearray(SEG + 32 * n); tab = []
for k, (va, vs, off, ln) in enumerate(segs):
    data = blob if k == n - 1 else d[off:off + ln]
    if k == n - 1: vs = nsz
    tab.append((va, vs, len(o), len(data)))
    o += data; o += b'\0' * (-len(o) & 0xf)
aoff = len(o); o += adt; o += b'\0' * (-len(o) & 0xf)
struct.pack_into('<8sII', o, 0, b'SWEETXNU', ver, n)
struct.pack_into('<7Q', o, 0x10, vb, entry, aoff, len(adt), bva + nsz, pb, ms)
c = cl.encode()[:BLL - 1]; o[CMDLINE:CMDLINE + len(c)] = c
for k, t in enumerate(tab): struct.pack_into('<4Q', o, SEG + 32 * k, *t)
open(out, 'wb').write(o)
print('payload', len(o), 'blob', hex(nsz), 'old', hex(bsz))
