#!/usr/bin/env python3
"""Build the jailbreak payload blob the kernel installs (bsd_init.c sweet_install_payload).

  python3 -I mkjbpayload.py BOOTSTRAP.tar SILEO.deb SWEETINIT OUT.blob [TEST.app] [SRC=/DEST ...]

BOOTSTRAP.tar  Procursus rootless bootstrap (bootstrap-ssh-iphoneos-arm64, unpacked from .zst)
SILEO.deb      org.coolstar.sileo_*_iphoneos-arm64.deb
SWEETINIT      the signed sileo/sweetinit/sweetinit binary
TEST.app       sileo/testapp/out/Payload/Test.app: /Applications/Test.app, in an archive
               written at every boot (sweetinit unpacks it)
SRC=/DEST      more files for that every-boot archive, e.g. sweethook.dylib=/usr/lib/sweethook.dylib
               and the tweaks in /var/jb/Library/MobileSubstrate/DynamicLibraries (*.dylib 0755)

The archives are only re-packed, never unpacked to disk. Layout on the phone:
  /private/var/jb/...        the bootstrap (its ./var/jb, /var is a link to private/var)
  /Applications/Sileo.app    Sileo (a system app location: lsd registers it on a
                             database rebuild, no uicache run is needed)
  dpkg status                + firmware / cy+ virtual packages (what Procursus'
                             /usr/libexec/firmware writes at prep_bootstrap) + Sileo

Blob (little endian): "SWPLOAD1", u32 count, u32 marker_len, marker (8-aligned),
then per file u32 mode, uid, gid, path_len, u64 data_len, path (8-aligned), data (8-aligned).
The kernel writes the files unless the marker exists (sweetinit creates it); files
with mode bit 31 set are written at every boot.
"""
import gzip, io, struct, sys, tarfile

MARKER = '/private/var/.sweet-jb-installed'
FIRMWARE = [
    ('firmware', '16.5', 'iOS Firmware', 'almost impressive Apple frameworks'),
    ('cy+cpu.arm64', '1.0', 'CPU Architecture: arm64', 'virtual CPU dependency'),
    ('cy+model.iphone', '10.6', 'iPhone', 'virtual model dependency'),
    ('cy+kernel.darwin', '22.5.0', 'Darwin', 'virtual kernel dependency'),
    ('cy+lib.corefoundation', '1953.1', 'CoreFoundation', 'virtual corefoundation dependency'),
]


def ar_members(path):
    data = open(path, 'rb').read()
    assert data[:8] == b'!<arch>\n', 'not a .deb'
    off, out = 8, {}
    while off + 60 <= len(data):
        hdr = data[off:off + 60]
        name = hdr[:16].decode().strip().rstrip('/')
        size = int(hdr[48:58].decode().strip())
        out[name] = data[off + 60:off + 60 + size]
        off += 60 + size + (size & 1)
    return out


def deb_tar(members, prefix):
    name = next(n for n in members if n.startswith(prefix))
    return tarfile.open(fileobj=io.BytesIO(members[name]), mode='r:*')


def add(out, ti, f=None):
    ti.name = ti.name.lstrip('./') if ti.name.startswith('./') else ti.name
    out.addfile(ti, f)


def main():
    bs_path, deb_path, init_path, out_path = sys.argv[1:5]
    rest = sys.argv[5:]
    extras = [a.split('=', 1) for a in rest if '=' in a]
    apps = [a for a in rest if '=' not in a]
    test_app = apps[0] if apps else None
    deb = ar_members(deb_path)
    control = deb_tar(deb, 'control.tar').extractfile('./control').read().decode()
    raw = io.BytesIO()
    out = tarfile.open(fileobj=raw, mode='w', format=tarfile.PAX_FORMAT)
    status = None
    n = 0
    with tarfile.open(bs_path) as bs:
        for ti in bs:
            name = ti.name[2:] if ti.name.startswith('./') else ti.name
            if not name.startswith('var/jb'):
                continue
            ti.name = 'private/' + name
            if name == 'var/jb/Library/dpkg/status':
                status = bs.extractfile(ti).read().decode()
                continue
            if name == 'var/jb/prep_bootstrap.sh':
                continue        # interactive (uialert password prompt); its steps are done here
            out.addfile(ti, bs.extractfile(ti) if ti.isreg() else None)
            n += 1
    assert status is not None, 'bootstrap has no dpkg status'
    for pkg, ver, nm, desc in FIRMWARE:
        status += (f'\nPackage: {pkg}\nEssential: yes\nStatus: install ok installed\nPriority: required\n'
                   f'Section: System\nInstalled-Size: 0\nMaintainer: volcano port\nArchitecture: iphoneos-arm64\n'
                   f'Version: {ver}\nDescription: {desc}\nName: {nm}\nTag: role::cydia\n')
    ctl = control.strip() + '\nStatus: install ok installed\n'
    status = status.rstrip('\n') + '\n\n' + ctl.replace('\nStatus:', '\nStatus:', 1)
    status = status.replace('\n\n\n', '\n\n')
    st = tarfile.TarInfo('private/var/jb/Library/dpkg/status')
    st.size, st.mode, st.mtime = len(status.encode()), 0o644, 1700000000
    out.addfile(st, io.BytesIO(status.encode()))
    with deb_tar(deb, 'data.tar') as data:
        for ti in data:
            name = ti.name[2:] if ti.name.startswith('./') else ti.name
            if not name.startswith('var/jb/Applications/Sileo.app'):
                continue
            ti.name = name[len('var/jb/'):]
            ti.uid = ti.gid = 0
            ti.uname, ti.gname = 'root', 'wheel'
            out.addfile(ti, data.extractfile(ti) if ti.isreg() else None)
            n += 1
    out.close()
    gz = gzip.compress(raw.getvalue(), compresslevel=9, mtime=0)
    files = [
        # bit 31: rewritten at every boot, also once the bootstrap is installed
        (0x80000000 | 0o755, 0, 0, '/usr/libexec/sweetinit', open(init_path, 'rb').read()),
        (0o600, 0, 0, '/private/var/tmp/sweet-payload.tar.gz', gz),
    ]
    if test_app:
        raw2 = io.BytesIO()
        with tarfile.open(fileobj=raw2, mode='w', format=tarfile.PAX_FORMAT) as t:
            def own(ti):
                ti.uid = ti.gid = 0
                ti.uname, ti.gname = 'root', 'wheel'
                ti.mode = 0o755 if (ti.isdir() or ti.name.endswith('/Test')) else 0o644
                ti.mtime = 1700000000
                return ti
            t.add(test_app, arcname='Applications/Test.app', filter=own)
            for src, dest in extras:
                ti = t.gettarinfo(src, arcname=dest.lstrip('/'))
                ti.uid = ti.gid = 0
                ti.uname, ti.gname = 'root', 'wheel'
                ti.mode = 0o755 if dest.endswith('.dylib') else 0o644
                ti.mtime = 1700000000
                with open(src, 'rb') as f:
                    t.addfile(ti, f)
        files.append((0x80000000 | 0o600, 0, 0, '/private/var/tmp/sweet-extra.tar.gz',
                      gzip.compress(raw2.getvalue(), mtime=0)))
    pad = lambda b: b + b'\0' * (-len(b) & 7)
    blob = bytearray(b'SWPLOAD1' + struct.pack('<II', len(files), len(MARKER)) + pad(MARKER.encode()))
    for mode, uid, gid, path, body in files:
        blob += struct.pack('<IIIIQ', mode, uid, gid, len(path), len(body)) + pad(path.encode()) + pad(body)
    open(out_path, 'wb').write(blob)
    print(f'{n} entries, tar {len(raw.getvalue()) >> 20} MB, gz {len(gz) >> 20} MB, blob {len(blob)} bytes')


if __name__ == '__main__':
    main()
