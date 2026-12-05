import struct, sys, tarfile, io
# blobswap.py IN OUT tarpath=localfile ... : replace file contents inside the blob's last sweet-extra.tar.gz
EXTRA = b'/private/var/tmp/sweet-extra.tar.gz'
d = bytearray(open(sys.argv[1], 'rb').read()); assert d[:8] == b'SWPLOAD1'
rep = dict(s.split('=', 1) for s in sys.argv[3:])
count, ml = struct.unpack_from('<II', d, 8); pad = lambda n: n + (-n % 8)
o = 16 + pad(ml)
for _ in range(count):
    mode, a, b, pl, dl = struct.unpack_from('<IIIIQ', d, o)
    p = bytes(d[o + 24:o + 24 + pl]); do = o + 24 + pad(pl); last = (o, mode, p, do, dl); o = do + pad(dl)
eo, mode, p, do, dl = last; assert p == EXTRA and o == len(d)
tin = tarfile.open(fileobj=io.BytesIO(bytes(d[do:do + dl])), mode='r:*'); buf = io.BytesIO(); hit = set()
with tarfile.open(fileobj=buf, mode='w:gz') as t:
    for m in tin.getmembers():
        if m.isfile():
            data = tin.extractfile(m).read(); k = m.name.strip('/')
            if k in rep: data = open(rep[k], 'rb').read(); m.size = len(data); hit.add(k)
            t.addfile(m, io.BytesIO(data))
        else: t.addfile(m)
assert hit == set(rep), set(rep) - hit
data = buf.getvalue()
d = d[:eo] + struct.pack('<IIIIQ', mode, 0, 0, len(p), len(data)) + p + b'\0' * (-len(p) % 8) + data + b'\0' * (-len(data) % 8)
open(sys.argv[2], 'wb').write(d); print('swapped', sorted(hit))
