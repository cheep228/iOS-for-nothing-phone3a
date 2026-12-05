import struct, sys
# blobdrop.py IN OUT PATH... : copy a SWPLOAD1 blob without the named files; for duplicates keep only the last
d = open(sys.argv[1], 'rb').read(); drop = set(sys.argv[3:])
count, ml = struct.unpack_from('<II', d, 8)
off = 16 + ml + (-ml % 8); head = d[:off]; ents = []
for i in range(count):
    s = off
    mode, uid, gid, pl, dl = struct.unpack_from('<IIIIQ', d, off); off += 24
    p = d[off:off+pl].decode(); off += pl + (-pl % 8) + dl + (-dl % 8)
    ents.append((p, d[s:off]))
last = {p: i for i, (p, _) in enumerate(ents)}
keep = [e for i, (p, e) in enumerate(ents) if p not in drop and last[p] == i]
out = bytearray(head) + b''.join(keep); struct.pack_into('<I', out, 8, len(keep))
open(sys.argv[2], 'wb').write(out); print('kept', len(keep), 'size', len(out))
