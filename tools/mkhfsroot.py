#!/usr/bin/env python3
"""Small HFSX (case-sensitive HFS+) root image for rd=md0, without mounting.

  mkhfsroot.py OUT SIZE_MB [--dir /PATH]... [--file /PATH=LOCAL]...

WSL has no hfsplus module, so the volume is made by mkfs.hfsplus and the
entries are then written straight into it: catalog folder/file records plus
their thread records (one catalog leaf node), file data in contiguous
allocation blocks, the allocation bitmap, the catalog header record and both
volume headers. Folders are 040755, files 0100755, owner root:wheel.
Parent folders are created as needed. Check the result with fsck.hfsplus -fn.
"""
import argparse, os, struct, subprocess, time

HFS_EPOCH = 2082844800
FOLDER, FILE, FOLDER_THREAD, FILE_THREAD = 1, 2, 3, 4


def u16name(s):
    return s.encode('utf-16-be')


def cat_key(parent, name):
    n = u16name(name)
    return struct.pack('>HIH', 6 + len(n), parent, len(n) // 2) + n


def sort_key(parent, name):
    return (parent, tuple(ord(c) for c in name))	# HFSX binary compare (0xBC)


def perms(mode):
    return struct.pack('>IIBBHI', 0, 0, 0, 0, mode, 0)


def folder_rec(cnid, valence, now):
    return (struct.pack('>hHII5I', FOLDER, 0, valence, cnid, now, now, now, now, 0) +
            perms(0o40755) + bytes(32) + struct.pack('>II', 0, 0))


def file_rec(cnid, size, start, nblocks, now):
    fork = struct.pack('>QII', size, 0, nblocks) + struct.pack('>II', start, nblocks) + bytes(56)
    return (struct.pack('>hHII5I', FILE, 0x2, 0, cnid, now, now, now, now, 0) +	# thread exists
            perms(0o100755) + bytes(32) + struct.pack('>II', 0, 0) + fork + bytes(80))


def thread_rec(kind, parent, name):
    n = u16name(name)
    return struct.pack('>hhIH', kind, 0, parent, len(n) // 2) + n


def build(out, size_mb, dirs, files):
    with open(out, 'wb') as f:
        f.truncate(size_mb << 20)
    subprocess.run(['mkfs.hfsplus', '-s', '-v', 'VolcanoRoot', out], check=True,
                   stdout=subprocess.DEVNULL)
    img = bytearray(open(out, 'rb').read())
    vh = 1024
    bs, total, free, nextalloc, nextcnid = struct.unpack_from('>5I', img, vh + 40)[:3] + \
        struct.unpack_from('>I', img, vh + 52) + struct.unpack_from('>I', img, vh + 64)
    fcount, dcount = struct.unpack_from('>II', img, vh + 32)

    def fork_extent(i):
        o = vh + 112 + 80 * i
        start, count = struct.unpack_from('>II', img, o + 16)
        assert struct.unpack_from('>I', img, o + 28)[0] == 0, 'fork has more than one extent'
        return start * bs, count * bs
    alloc_off, _ = fork_extent(0)
    cat_off, _ = fork_extent(2)

    # Catalog: header node 0, a single leaf (the root) that we rewrite.
    depth, root, leafrecs = struct.unpack_from('>HII', img, cat_off + 14)
    nsize = struct.unpack_from('>H', img, cat_off + 14 + 18)[0]
    assert depth == 1, 'expected a one-leaf catalog'
    node = cat_off + root * nsize
    nrec = struct.unpack_from('>H', img, node + 10)[0]
    offs = [struct.unpack_from('>H', img, node + nsize - 2 * (i + 1))[0] for i in range(nrec + 1)]
    recs = {}					# sort_key -> [key bytes, record bytearray]
    for i in range(nrec):
        r = bytes(img[node + offs[i]:node + offs[i + 1]])
        kl, parent, nl = struct.unpack_from('>HIH', r, 0)
        name = r[8:8 + 2 * nl].decode('utf-16-be')
        recs[sort_key(parent, name)] = [r[:2 + kl], bytearray(r[2 + kl:])]

    now = int(time.time()) + HFS_EPOCH
    paths = {'/': 2}				# path -> folder CNID
    for key, body in recs.values():		# mkfs leaves the root folder's mode at 0
        if struct.unpack_from('>hHII', body, 0)[::3] == (FOLDER, 2):
            body[32:48] = perms(0o40755)

    def bump_valence(parent_cnid):
        for k, (key, body) in recs.items():
            if struct.unpack_from('>h', body, 0)[0] == FOLDER and \
                    struct.unpack_from('>I', body, 8)[0] == parent_cnid:
                v = struct.unpack_from('>I', body, 4)[0]
                struct.pack_into('>I', body, 4, v + 1)
                return
        raise SystemExit(f'no folder record for CNID {parent_cnid}')

    def add(parent, name, body, thread_kind, cnid):
        recs[sort_key(parent, name)] = [cat_key(parent, name), bytearray(body)]
        recs[sort_key(cnid, '')] = [cat_key(cnid, ''), bytearray(thread_rec(thread_kind, parent, name))]
        bump_valence(parent)

    def mkdir(path):
        nonlocal nextcnid, dcount
        if path in paths:
            return paths[path]
        parent_path, name = os.path.split(path.rstrip('/'))
        parent = mkdir(parent_path or '/')
        cnid = nextcnid
        nextcnid += 1
        add(parent, name, folder_rec(cnid, 0, now), FOLDER_THREAD, cnid)
        dcount += 1
        paths[path] = cnid
        return cnid

    def is_free(b):
        return not img[alloc_off + (b >> 3)] & (0x80 >> (b & 7))

    def allocate(n):
        nonlocal free, nextalloc
        b = nextalloc
        while not all(is_free(b + k) for k in range(n)):
            b += 1
            assert b + n <= total, 'volume full'
        for k in range(n):
            img[alloc_off + ((b + k) >> 3)] |= 0x80 >> ((b + k) & 7)
        free -= n
        nextalloc = b + n
        return b

    for d in dirs:
        mkdir(d)
    for path, local in files:
        nonlocal_data = open(local, 'rb').read()
        parent_path, name = os.path.split(path)
        parent = mkdir(parent_path or '/')
        n = max(1, -(-len(nonlocal_data) // bs))
        start = allocate(n)
        img[start * bs:start * bs + len(nonlocal_data)] = nonlocal_data
        cnid = nextcnid
        nextcnid += 1
        add(parent, name, file_rec(cnid, len(nonlocal_data), start, n, now), FILE_THREAD, cnid)
        fcount += 1

    # Rewrite the leaf node.
    blob, offsets = bytearray(), []
    for k in sorted(recs):
        key, body = recs[k]
        offsets.append(14 + len(blob))
        blob += key + body
    offsets.append(14 + len(blob))
    assert 14 + len(blob) + 2 * len(offsets) <= nsize, 'catalog leaf node overflow'
    leaf = bytearray(nsize)
    struct.pack_into('>IIbBHH', leaf, 0, 0, 0, -1, 1, len(recs), 0)
    leaf[14:14 + len(blob)] = blob
    for i, o in enumerate(offsets):
        struct.pack_into('>H', leaf, nsize - 2 * (i + 1), o)
    img[node:node + nsize] = leaf
    struct.pack_into('>I', img, cat_off + 14 + 6, len(recs))		# leafRecords

    struct.pack_into('>II', img, vh + 32, fcount, dcount)
    struct.pack_into('>I', img, vh + 48, free)
    struct.pack_into('>I', img, vh + 52, nextalloc)
    struct.pack_into('>I', img, vh + 64, nextcnid)
    struct.pack_into('>I', img, vh + 68, struct.unpack_from('>I', img, vh + 68)[0] + 1)
    struct.pack_into('>I', img, vh + 20, now)				# modifyDate
    img[len(img) - 1024:len(img) - 512] = img[vh:vh + 512]		# alternate header
    open(out, 'wb').write(img)
    print(f'{out}: {size_mb} MB, {fcount} files, {dcount} folders, {free} free blocks')


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('size_mb', type=int)
    ap.add_argument('--dir', action='append', default=[])
    ap.add_argument('--file', action='append', default=[], help='/PATH=LOCAL')
    a = ap.parse_args()
    build(a.out, a.size_mb, a.dir, [tuple(x.split('=', 1)) for x in a.file])
