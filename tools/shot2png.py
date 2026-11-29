#!/usr/bin/env python3
"""Panel snapshot from a ramoops log -> PNG (kernel boot-arg sweetshot=N).

  tools/shot2png.py LOG OUT.png [UPSCALE]

The kernel prints "SHOT begin W H scale N src WxH", then the rows as RGB444
(3 hex digits a pixel) and "SHOT end". Rows come as "SHOT y x0 rgbrgb..."
chunks of 64 pixels (newer kernels) or as "SHOT y rgbrgb..." whole rows,
which IOLog cuts after ~84 pixels. ramoops flips bits here and there:
unreadable digits become 0, broken chunks are skipped, and a chunk seen more
than once keeps the copy with fewer bad digits.
"""
import re
import struct
import sys
import zlib

HEX = '0123456789abcdef'
CHUNK = 64


def png(path, w, h, rows):
    raw = b''.join(b'\0' + bytes(r) for r in rows)

    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def main():
    log, out = sys.argv[1], sys.argv[2]
    up = int(sys.argv[3]) if len(sys.argv) > 3 else 4
    text = open(log, 'rb').read().decode('latin-1')
    # ramoops flips bits: "begin" may read "beghn", newlines vanish, '0' turns into ' '
    m = re.search(r'S..[TD] b.... (\S+) (\S+) \S\S\S\S\S (\S+) src', text)
    if not m:
        sys.exit('no "SHOT begin" in ' + log)
    try:
        w, h = int(m.group(1)), int(m.group(2))
    except ValueError:
        # a flipped digit in the header: volcano's 1080x2392 panel at scale 8
        w, h = 135, 299
        print(f'header {m.group(0)!r} unreadable, assuming {w}x{h}')
    body = text[m.end():]
    end = re.search(r'S..T end', body)
    if end:
        body = body[:end.start()]
    marks = list(re.finditer(r'(?:SHO.|SH.T|S.OT|.HOT) (\d{1,3}) (?:(\d{1,3}) )?', body))
    best = {}                       # (y, x0) -> (bad, data)
    for i, mm in enumerate(marks):
        y = int(mm.group(1))
        x0 = int(mm.group(2)) if mm.group(2) else 0
        x0 = round(x0 / CHUNK) * CHUNK if mm.group(2) else 0
        stop = marks[i + 1].start() if i + 1 < len(marks) else len(body)
        data = body[mm.end():stop].replace('\n', '').replace('\r', '')
        data = data.lower().replace(' ', '0')
        if y >= h or x0 >= w:
            continue
        data = data[:3 * (w - x0)]
        bad = sum(c not in HEX for c in data) + (3 * min(CHUNK, w - x0) - len(data) if mm.group(2) else 0)
        key = (y, x0)
        if key not in best or bad < best[key][0]:
            best[key] = (bad, data)
    rows = []
    got = 0
    for y in range(h):
        px = [None] * w
        for (yy, x0), (_, data) in best.items():
            if yy != y:
                continue
            for k in range(len(data) // 3):
                if x0 + k < w:
                    d = data[3 * k:3 * k + 3]
                    px[x0 + k] = [HEX.index(c) * 17 if c in HEX else 0 for c in d]
        if any(p is not None for p in px):
            got += 1
            prev = rows[-1] if rows else None
            row = []
            for x in range(w):
                p = px[x]
                if p is None:
                    p = prev[3 * up * x:3 * up * x + 3] if prev else [0, 0, 0]
                row += p * up
        else:
            row = rows[-1][:] if rows else [0] * (3 * w * up)
        for _ in range(up):
            rows.append(row)
    png(out, w * up, h * up, rows)
    print(f'{out}: {w}x{h} (x{up}), {got}/{h} rows')


if __name__ == '__main__':
    main()
