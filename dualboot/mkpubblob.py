import struct, sys, tarfile, io, lzma, gzip
# mkpubblob.py DUAL.blob SILEO.blob OUT.blob [--no-payload]
# Public (4PDA) blob from a personal dual blob: puts back the first-boot Sileo/Procursus payload (dropped in
# dual >= v4.0) and makes everything fit a 96 MB boot partition: the big raw /usr/lib/libOSMesa.8.dylib moves
# into sweet-extra.tar (sweetinit unpacks it before launchd every boot), and both tars are xz (libarchive
# filter_all; file names stay .tar.gz, libarchive detects by magic).
PAYLOAD = b'/private/var/tmp/sweet-payload.tar.gz'
EXTRA = b'/private/var/tmp/sweet-extra.tar.gz'
MOVE = [b'/usr/lib/libOSMesa.8.dylib']
pad = lambda n: n + (-n % 8)


def entries(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'SWPLOAD1'
    count, ml = struct.unpack_from('<II', d, 8)
    hdr = d[:16 + pad(ml)]
    o = 16 + pad(ml); res = []
    for _ in range(count):
        mode, a, b, pl, dl = struct.unpack_from('<IIIIQ', d, o)
        p = d[o + 24:o + 24 + pl]; do = o + 24 + pad(pl)
        res.append([mode, a, b, p, d[do:do + dl]]); o = do + pad(dl)
    assert o == len(d)
    return hdr, res


def xz(raw):
    return lzma.compress(raw, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32, preset=9 | lzma.PRESET_EXTREME)


hdr, ents = entries(sys.argv[1])
_, sil = entries(sys.argv[2])
nopay = '--no-payload' in sys.argv[4:]
moved = {e[3]: e for e in ents if e[3] in MOVE}
assert set(moved) == set(MOVE), 'raw entries to move are missing'
ents = [e for e in ents if e[3] not in MOVE]
ex = [e for e in ents if e[3] == EXTRA]
assert len(ex) == 1 and ents[-1] is ex[0]
# extra tar: old members + moved files, xz
tin = tarfile.open(fileobj=io.BytesIO(ex[0][4]), mode='r:*')
buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode='w') as t:
    for m in tin.getmembers():
        t.addfile(m, tin.extractfile(m) if m.isfile() else None)
    for p, e in moved.items():
        ti = tarfile.TarInfo(p.decode().lstrip('/')); ti.size = len(e[4]); ti.mode = e[0] & 0o777
        t.addfile(ti, io.BytesIO(e[4]))
ex[0][4] = xz(buf.getvalue())
print('extra tar xz', len(ex[0][4]))
if not nopay:
    sp = [e for e in sil if e[3] == PAYLOAD]
    assert len(sp) == 1
    raw = gzip.decompress(sp[0][4])
    sp[0][4] = xz(raw)
    print('sileo payload xz', len(sp[0][4]), 'from tar', len(raw))
    ents.insert(1, sp[0])   # after sweetinit, as in mkjbpayload
out = bytearray(hdr)
for mode, a, b, p, data in ents:
    out += struct.pack('<IIIIQ', mode, a, b, len(p), len(data)) + p + b'\0' * (-len(p) % 8) + data + b'\0' * (-len(data) % 8)
struct.pack_into('<I', out, 8, len(ents))
open(sys.argv[3], 'wb').write(out)
print('blob', len(out), 'entries', len(ents))
