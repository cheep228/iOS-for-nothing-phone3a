import argparse, os, struct, sys
# repayload.py IN_PAYLOAD ADT OUT_PAYLOAD --cmdline ... [--blob B] [--wifi W]
# Rebuild a SWEETXNU payload from the kernel pieces of an existing one (no kernel file needed) with a
# FRESH ADT: e.g. a public payload without the local wifi-auto PSK. In a --blob payload the last piece is
# the blob; it is dropped and replaced. Same layout as mkpayload.build().
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mkpayload as mp  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument('src'); ap.add_argument('adt'); ap.add_argument('out')
ap.add_argument('--cmdline', required=True); ap.add_argument('--blob'); ap.add_argument('--wifi')
a = ap.parse_args()
d = open(a.src, 'rb').read()
assert d[:8] == b'SWEETXNU'
ver, n = struct.unpack_from('<II', d, 8)
vb, entry, adt_off, adt_len, kend, pb, ms = struct.unpack_from('<7Q', d, 0x10)
segs = [struct.unpack_from('<4Q', d, mp.SEG_TABLE + 32 * i) for i in range(n)]
old_adt = d[adt_off:adt_off + adt_len]
has_blob = b'SweetPayload\0' in old_adt
assert b'RAMDisk\0' not in old_adt, 'ramdisk payloads not supported'
ksegs = segs[:-1] if has_blob else segs
pieces = [(va, vs, d[off:off + ln]) for va, vs, off, ln in ksegs]
kernel_end = max(va + vs for va, vs, _ in pieces)
kernel_end = (kernel_end + mp.PAGE - 1) & ~(mp.PAGE - 1)
adt_blob = open(a.adt, 'rb').read()
PHYS_BASE, MEM_SIZE = mp.adt_dram(adt_blob)
assert (PHYS_BASE, MEM_SIZE) == (pb, ms)
if a.wifi:
    adt_blob = mp.add_wifi_to_adt(adt_blob, a.wifi)
if a.blob:
    image = open(a.blob, 'rb').read()
    bl_size = (len(image) + mp.PAGE - 1) & ~(mp.PAGE - 1)
    bl_va = kernel_end; kernel_end = bl_va + bl_size
    pieces.append((bl_va, bl_size, image))
    adt_blob = mp.add_ramdisk_to_adt(adt_blob, bl_va - vb + PHYS_BASE, bl_size, 'SweetPayload')
out = bytearray(mp.SEG_TABLE + 32 * len(pieces)); tab = []
for va, vs, data in pieces:
    off = len(out); out += data; out += b'\0' * (-len(out) & 0xf); tab.append((va, vs, off, len(data)))
aoff = len(out); out += adt_blob; out += b'\0' * (-len(out) & 0xf)
struct.pack_into('<8sII', out, 0, b'SWEETXNU', ver, len(pieces))
struct.pack_into('<7Q', out, 0x10, vb, entry, aoff, len(adt_blob), kernel_end, PHYS_BASE, MEM_SIZE)
cl = a.cmdline.encode()[:mp.BOOT_LINE_LENGTH - 1]; out[mp.CMDLINE:mp.CMDLINE + len(cl)] = cl
for i, t in enumerate(tab): struct.pack_into('<4Q', out, mp.SEG_TABLE + 32 * i, *t)
open(a.out, 'wb').write(out)
print('payload', len(out), 'pieces', len(pieces), 'wifi', bool(a.wifi), 'blob', bool(a.blob))
