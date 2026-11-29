#!/usr/bin/env python3
"""Decoder for tools/zskip.c streams.

  zskip.py save OUT.zskp      stdin -> OUT.zskp, prints raw size and sha256
                              of the expanded device when the stream is complete
  zskip.py check IN.zskp      the same for a saved stream
  zskip.py restore IN.zskp    expanded raw image to stdout (for dd onto the device)
"""
import hashlib, struct, sys

ZERO = bytes(64 << 10)


def records(f):
    if f.read(6) != b'ZSKP1\n':
        raise SystemExit('not a zskip stream')
    chunk, start = struct.unpack('<IQ', f.read(12))
    yield 'H', chunk, start
    while True:
        t = f.read(1)
        if not t:
            yield 'T', None, None  # truncated
            return
        if t == b'Z':
            yield 'Z', struct.unpack('<I', f.read(4))[0], None
        elif t == b'D':
            n = struct.unpack('<I', f.read(4))[0]
            d = f.read(n)
            if len(d) != n:
                yield 'T', None, None
                return
            yield 'D', n, d
        elif t == b'E':
            yield 'E', struct.unpack('<Q', f.read(8))[0], None
            return
        else:
            raise SystemExit(f'bad record {t!r}')


def run(mode, f, sink=None):
    h = hashlib.sha256()
    raw = 0
    zero = ZERO
    for t, a, b in records(f):
        if t == 'H':
            chunk, start = a, b
            if len(zero) != chunk:
                zero = bytes(chunk)
            if start:
                print(f'stream starts at {start}', file=sys.stderr)
        elif t == 'Z':
            for _ in range(a):
                h.update(zero)
                if mode == 'restore':
                    sys.stdout.buffer.write(zero)
            raw += a * chunk
        elif t == 'D':
            h.update(b)
            if mode == 'restore':
                sys.stdout.buffer.write(b)
            raw += a
        elif t == 'E':
            if a != start + raw:
                raise SystemExit(f'end {a} != start {start} + {raw}')
            print(f'complete: raw {raw} sha256 {h.hexdigest()}', file=sys.stderr)
            return 0
        elif t == 'T':
            print(f'TRUNCATED after raw {raw}', file=sys.stderr)
            return 1


class Tee:
    def __init__(self, src, dst):
        self.src, self.dst = src, dst

    def read(self, n):
        d = self.src.read(n)
        self.dst.write(d)
        return d


if __name__ == '__main__':
    mode, path = sys.argv[1], sys.argv[2]
    if mode == 'pull':  # zskip.py pull DEVICE OUT.zskp: runs adb itself (no shell pipe)
        import os, subprocess
        adb = os.environ.get('ADB', 'adb')
        p = subprocess.Popen([adb, 'exec-out', f"su -c '/data/local/tmp/zskip {path}'"],
                             stdout=subprocess.PIPE, bufsize=8 << 20)
        with open(sys.argv[3], 'wb', buffering=8 << 20) as out:
            r = run(mode, Tee(p.stdout, out))
        p.wait()
        sys.exit(r)
    if mode == 'save':
        with open(path, 'wb', buffering=8 << 20) as out:
            sys.exit(run(mode, Tee(sys.stdin.buffer, out)))
    sys.exit(run(mode, open(path, 'rb', buffering=8 << 20)))
