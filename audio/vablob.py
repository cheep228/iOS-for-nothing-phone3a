import struct, sys, tarfile, io
# vablob.py IN.blob OUT.blob [dbg] : patch VirtualAudio inside the blob's last sweet-extra.tar.gz in place
# (whitelist Actuator->Speaker if missing, alternate VADs optional (0x877cc nop), dbg = verbose route-log gates).
# Works without WSL: VA needs no re-signing.
EXTRA = b'/private/var/tmp/sweet-extra.tar.gz'
VA = 'Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin/VirtualAudio'
src, out = sys.argv[1], sys.argv[2]
dbg = 'dbg' in sys.argv[3:]
d = bytearray(open(src, 'rb').read())
assert d[:8] == b'SWPLOAD1'
count, ml = struct.unpack_from('<II', d, 8)
pad = lambda n: n + (-n % 8)
o = 16 + pad(ml); last = None
for _ in range(count):
    mode, a, b, pl, dl = struct.unpack_from('<IIIIQ', d, o)
    p = bytes(d[o + 24:o + 24 + pl]); do = o + 24 + pad(pl)
    last = (o, mode, p, do, dl); o = do + pad(dl)
assert o == len(d) and last[2] == EXTRA, 'extra tar must be the last entry'
eo, mode, p, do, dl = last
tin = tarfile.open(fileobj=io.BytesIO(bytes(d[do:do + dl])), mode='r:*')


def adrp(pc, rd, tgt):
    imm = ((tgt & ~0xfff) - (pc & ~0xfff)) >> 12
    return 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7ffff) << 5) | rd


def patch(B):
    S = 0x5b53ec
    assert B[S:S + 8] == b'Speaker\0'
    struct.pack_into('<II', B, 0x470454, adrp(0x470454, 1, S), 0x91000000 | ((S & 0xfff) << 10) | (1 << 5) | 1)
    assert struct.unpack_from('<I', B, 0x877c8)[0] == 0x7100051f
    w = struct.unpack_from('<I', B, 0x877cc)[0]
    assert (w & 0xff00001f) == 0x54000001 or w == 0xd503201f, hex(w)
    struct.pack_into('<I', B, 0x877cc, 0xd503201f)
    n = 0
    if dbg:
        for lo, hi in ((0x1d8000, 0x1dc000), (0x85800, 0x88200)):
            for x in range(lo, hi, 4):
                if struct.unpack_from('<I', B, x)[0] == 0x7100193f and (struct.unpack_from('<I', B, x + 4)[0] & 0xff00001f) == 0x5400000b:
                    struct.pack_into('<I', B, x, 0x7100013f); n += 1
    print('VA patched, dbg gates', n)


buf = io.BytesIO(); hit = 0
with tarfile.open(fileobj=buf, mode='w:gz') as t:
    for m in tin.getmembers():
        if m.isfile():
            data = tin.extractfile(m).read()
            if m.name.strip('/') == VA:
                B = bytearray(data); patch(B); data = bytes(B); hit += 1
            t.addfile(m, io.BytesIO(data))
        else:
            t.addfile(m)
assert hit, 'VirtualAudio not in extra tar'
data = buf.getvalue()
d = d[:eo] + struct.pack('<IIIIQ', mode, 0, 0, len(p), len(data)) + p + b'\0' * (-len(p) % 8) + data + b'\0' * (-len(data) % 8)
open(out, 'wb').write(d)
print('VA copies patched', hit, 'tar', len(data))
