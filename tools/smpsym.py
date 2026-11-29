#!/usr/bin/env python3
"""Symbolicate the kernel sampler's "SMP name tN pc .. lr .. sp .. bt .." lines.

  python3 tools/smpsym.py DSC LOG [NAME ...]

DSC is the main dyld_shared_cache_arm64 file of the iOS root; its subcaches
(.01, .02, ...) and .symbols must sit next to it. Each "SMP name[pid] slide S
mh M" line gives the shared cache slide for the lines after it. Cache
addresses are unslid and resolved to library + nearest symbol (the dylib's own
symtab plus the local symbols from .symbols, which include ObjC methods);
anything else is shown as a main-binary address (mh rebased to 0x100000000).
Standard library only.
"""
import bisect
import glob
import mmap
import os
import re
import struct
import sys

CACHE_LO, CACHE_HI = 0x180000000, 0x300000000


class Cache:
    def __init__(self, path):
        self.maps = []          # (va, size, mm, fileoff)
        self.images = []        # (address, path)
        files = [path] + sorted(f for f in glob.glob(path + '.*')
                                if not f.endswith('.symbols') and not f.endswith('.map'))
        for i, f in enumerate(files):
            mm = self._open(f)
            moff, mcnt = struct.unpack_from('<II', mm, 0x10)
            for k in range(mcnt):
                va, size, fo = struct.unpack_from('<QQQ', mm, moff + 32 * k)
                self.maps.append((va, size, mm, fo))
            if i == 0:
                self.base = self.maps[0][0]
                ioff, icnt = struct.unpack_from('<II', mm, 0x1c0)
                if ioff == 0:
                    ioff, icnt = struct.unpack_from('<II', mm, 0x18)
                for k in range(icnt):
                    addr, _, _, po = struct.unpack_from('<QQQI', mm, ioff + 32 * k)
                    self.images.append((addr, mm[po:mm.find(b'\0', po)].decode()))
        self.maps.sort(key=lambda m: m[0])
        self.ranges = []        # (start, end, image index)
        for n, (addr, _) in enumerate(self.images):
            for seg, va, size, _ in self._segments(addr):
                if seg == '__TEXT':
                    self.ranges.append((va, va + size, n))
        self.ranges.sort()
        self.rstart = [r[0] for r in self.ranges]
        self.locals = self._load_locals(path + '.symbols')
        self.tabs = {}

    @staticmethod
    def _open(f):
        fd = open(f, 'rb')
        return mmap.mmap(fd.fileno(), 0, access=mmap.ACCESS_READ)

    def read(self, va, n):
        for mva, size, mm, fo in self.maps:
            if mva <= va < mva + size:
                o = fo + va - mva
                return mm[o:o + n]
        return None

    def _segments(self, addr):
        hdr = self.read(addr, 32)
        if hdr is None or struct.unpack_from('<I', hdr)[0] != 0xfeedfacf:
            return []
        ncmds, sizeofcmds = struct.unpack_from('<II', hdr, 16)
        lc = self.read(addr + 32, sizeofcmds)
        out, o = [], 0
        self._lcs = []
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', lc, o)
            if cmd == 0x19:
                name = lc[o + 8:o + 24].split(b'\0')[0].decode()
                va, vs, fo, fs = struct.unpack_from('<QQQQ', lc, o + 24)
                out.append((name, va, vs, fo))
            self._lcs.append((cmd, lc[o:o + size]))
            o += size
        return out

    def _load_locals(self, path):
        res = {}
        if not os.path.exists(path):
            return res
        mm = self._open(path)
        lo, = struct.unpack_from('<Q', mm, 0x48)
        if lo == 0:
            return res
        nl_off, nl_cnt, st_off, st_size, en_off, en_cnt = struct.unpack_from('<6I', mm, lo)
        for k in range(en_cnt):
            dyoff, start, cnt = struct.unpack_from('<QII', mm, lo + en_off + 16 * k)
            res[self.base + dyoff] = (mm, lo + nl_off, lo + st_off, start, cnt)
        return res

    def image_of(self, va):
        i = bisect.bisect_right(self.rstart, va) - 1
        if i >= 0 and va < self.ranges[i][1]:
            return self.ranges[i][2]
        return None

    def table(self, n):
        if n in self.tabs:
            return self.tabs[n]
        addr = self.images[n][0]
        segs = self._segments(addr)
        syms = []
        le = [s for s in segs if s[0] == '__LINKEDIT']
        for cmd, data in self._lcs:
            if cmd == 0x2 and le:
                symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', data, 8)
                _, leva, _, lefo = le[0]
                nl = self.read(leva + symoff - lefo, 16 * nsyms) or b''
                st = self.read(leva + stroff - lefo, strsize) or b''
                for k in range(len(nl) // 16):
                    sx, typ, _, _, val = struct.unpack_from('<IBBHQ', nl, 16 * k)
                    if typ & 0xe0 == 0 and typ & 0x0e == 0x0e and val:
                        syms.append((val, st[sx:st.find(b'\0', sx)].decode('latin-1')))
        loc = self.locals.get(addr)
        if loc:
            mm, nlo, sto, start, cnt = loc
            for k in range(start, start + cnt):
                sx, typ, _, _, val = struct.unpack_from('<IBBHQ', mm, nlo + 16 * k)
                if val and typ & 0xe0 == 0:
                    e = mm.find(b'\0', sto + sx)
                    syms.append((val, mm[sto + sx:e].decode('latin-1')))
        syms.sort()
        t = ([a for a, _ in syms], [s for _, s in syms])
        self.tabs[n] = t
        return t

    def name(self, va):
        n = self.image_of(va)
        if n is None:
            return '?'
        short = self.images[n][1].rsplit('/', 1)[-1]
        addrs, names = self.table(n)
        i = bisect.bisect_right(addrs, va) - 1
        if i < 0:
            return f'{short}+{va - self.images[n][0]:#x}'
        return f'{short}`{names[i]}+{va - addrs[i]:#x}'


def main():
    c = Cache(sys.argv[1])
    text = open(sys.argv[2], 'rb').read().decode('latin-1')
    want = set(sys.argv[3:])
    slide = mh = 0
    for line in text.splitlines():
        m = re.search(r'SMP (\S+)\[(\d+)\] slide (0x[0-9a-f]+) mh (0x[0-9a-f]+)', line)
        if m:
            slide, mh = int(m.group(3), 16), int(m.group(4), 16)
            continue
        m = re.search(r'SMP (\S+) (t\d+) pc (0x[0-9a-f]+) lr (0x[0-9a-f]+) sp \S+ bt (.*)', line)
        if not m or (want and m.group(1) not in want):
            continue
        print(f'== {m.group(1)} {m.group(2)}')
        addrs = [int(m.group(3), 16), int(m.group(4), 16)]
        addrs += [int(a, 16) for a in re.findall(r'0x[0-9a-f]+', m.group(5))]
        for a in addrs:
            if CACHE_LO <= a - slide < CACHE_HI:
                print(f'  {a:#x}  {c.name(a - slide)}')
            elif a:
                print(f'  {a:#x}  main+{a - mh + 0x100000000:#x}')
        sys.stdout.flush()


if __name__ == '__main__':
    main()
