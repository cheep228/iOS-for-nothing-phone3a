import struct, sys, tarfile, io, os
# blobextra.py IN OUT SRCDIR=DESTDIR ... : add directory trees to the blob's /private/var/tmp/sweet-extra.tar.gz
# (sweetinit unpacks that tar from / as root every boot; the kernel's blob writer cannot make directories).
# The new tar is appended as a later entry with the same path, so it is the one written last.
EXTRA = b'/private/var/tmp/sweet-extra.tar.gz'
src, out = sys.argv[1], sys.argv[2]
d = bytearray(open(src, 'rb').read())
assert d[:8] == b'SWPLOAD1'
count, = struct.unpack_from('<I', d, 8)


def pad(n):
    return n + (-n % 8)


def entries(start):
    o, res = start, []
    for _ in range(count):
        mode, a, b, pl, dl = struct.unpack_from('<IIIIQ', d, o)
        p = bytes(d[o + 24:o + 24 + pl])
        do = o + 24 + pad(pl)
        res.append((mode, p, do, dl))
        o = do + pad(dl)
    assert o == len(d), (o, len(d))
    return res


ml, = struct.unpack_from('<I', d, 12)
ents = entries(16 + pad(ml))
old = [e for e in ents if e[1] == EXTRA]
tin = None
if old:
    mode, p, do, dl = old[-1]
    tin = tarfile.open(fileobj=io.BytesIO(bytes(d[do:do + dl])), mode='r:*')
buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode='w:gz') as t:
    if tin:
        for m in tin.getmembers():
            t.addfile(m, tin.extractfile(m) if m.isfile() else None)
    for spec in sys.argv[3:]:
        s, dest = spec.split('=', 1)
        dest = dest.strip('/')
        for root, dirs, files in os.walk(s):
            rel = os.path.relpath(root, s)
            arc = dest if rel == '.' else dest + '/' + rel.replace(os.sep, '/')
            ti = tarfile.TarInfo(arc); ti.type = tarfile.DIRTYPE; ti.mode = 0o755
            t.addfile(ti)
            for f in files:
                fp = os.path.join(root, f)
                ti = tarfile.TarInfo(arc + '/' + f)
                data = open(fp, 'rb').read()
                ti.size = len(data)
                ti.mode = 0o755 if os.access(fp, os.X_OK) and not f.endswith('.plist') else 0o644
                t.addfile(ti, io.BytesIO(data))
                print('extra +', ti.name, len(data))
data = buf.getvalue()
mode = old[-1][0] if old else 0x80000000 | 0o644
p = EXTRA
d += struct.pack('<IIIIQ', mode, 0, 0, len(p), len(data)) + p + b'\0' * (-len(p) % 8) + data + b'\0' * (-len(data) % 8)
struct.pack_into('<I', d, 8, count + 1)
open(out, 'wb').write(d)
print('had extra', bool(old), 'new tar', len(data), 'count', count + 1)
