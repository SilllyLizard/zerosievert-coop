# -*- coding: utf-8 -*-
"""zscdiff: content-defined-chunking differ for data.win release patches.

Why CDC: the injector (UndertaleModLib) rewrites the whole file -- absolute
offsets shift in every chunk -- so naive chunk-table matching found almost
nothing (179.7MB literal). CDC boundaries are derived from CONTENT (gear
rolling hash), so identical byte runs split at identical boundaries in both
files regardless of shift: the same 188MB build collapses to ~7MB of
genuinely-changed pieces. The patch reconstructs the EXACT patched file from
the user's own vanilla data.win; it contains our injected code plus boundary
noise -- no game content recoverable without owning the game.

Patch format ZSCPATCH1 (little-endian):
  magic "ZSCPATCH1\0" (10)
  u32   n_ops
  sha256 vanilla (32)     -- apply refuses a wrong base (game updated)
  sha256 patched (32)     -- apply verifies its own output
  u64   patched_size
  ops:  n_ops * { u8 kind; u64 a; u64 len }
        kind 0 = copy len bytes from vanilla offset a
        kind 1 = copy len bytes from the literal blob offset a
  blob: literal bytes

Usage:
  python zscdiff.py make  <vanilla.win> <patched.win> <out.zscpatch>
  python zscdiff.py apply <vanilla.win> <patch.zscpatch> <out.win>
"""
import io, struct, hashlib, sys
import random as _random

_random.seed(20260727)                 # FIXED seed: boundaries must be deterministic
GEAR = [_random.getrandbits(64) for _ in range(256)]
MASK = (1 << 11) - 1                   # avg ~2KB pieces
MIN_P, MAX_P = 256, 16384

MAGIC = b'ZSCPATCH1' + bytes(1)


def _pieces(data):
    out = []
    n = len(data)
    start = 0
    h = 0
    i = 0
    gear = GEAR
    while i < n:
        h = ((h << 1) + gear[data[i]]) & 0xFFFFFFFFFFFFFFFF
        i += 1
        ln = i - start
        if (ln >= MIN_P and (h & MASK) == 0) or ln >= MAX_P:
            out.append((start, ln))
            start = i
            h = 0
    if start < n:
        out.append((start, n - start))
    return out


def make(vanilla_path, patched_path, out_path):
    v = io.open(vanilla_path, 'rb').read()
    p = io.open(patched_path, 'rb').read()
    vd = {}
    for off, ln in _pieces(v):
        vd.setdefault(hashlib.sha1(v[off:off + ln]).digest(), (off, ln))
    ops = []
    blob = bytearray()
    lit = 0

    def emit(kind, a, ln):
        nonlocal lit
        if ops and ops[-1][0] == kind:
            k0, a0, l0 = ops[-1]
            if kind == 0 and a0 + l0 == a:
                ops[-1] = (0, a0, l0 + ln)
                return
            if kind == 1:
                ops[-1] = (1, a0, l0 + ln)
                return
        ops.append((kind, a, ln))

    for off, ln in _pieces(p):
        piece = p[off:off + ln]
        hit = vd.get(hashlib.sha1(piece).digest())
        if hit and v[hit[0]:hit[0] + hit[1]] == piece:
            emit(0, hit[0], ln)
        else:
            emit(1, len(blob), ln)
            blob.extend(piece)
            lit += ln

    with io.open(out_path, 'wb') as f:
        f.write(MAGIC)
        f.write(struct.pack('<I', len(ops)))
        f.write(hashlib.sha256(v).digest())
        f.write(hashlib.sha256(p).digest())
        f.write(struct.pack('<Q', len(p)))
        for kind, a, ln in ops:
            f.write(struct.pack('<BQQ', kind, a, ln))
        f.write(bytes(blob))
    return len(ops), lit, len(p)


def apply(vanilla_path, patch_path, out_path):
    v = io.open(vanilla_path, 'rb').read()
    d = io.open(patch_path, 'rb').read()
    assert d[:10] == MAGIC, 'bad patch magic'
    n = struct.unpack_from('<I', d, 10)[0]
    vsha = d[14:46]
    psha = d[46:78]
    psize = struct.unpack_from('<Q', d, 78)[0]
    assert hashlib.sha256(v).digest() == vsha, 'WRONG BASE data.win (game updated?)'
    pos = 86
    ops = []
    for _ in range(n):
        kind, a, ln = struct.unpack_from('<BQQ', d, pos)
        ops.append((kind, a, ln))
        pos += 17
    blob_off = pos
    out = bytearray()
    for kind, a, ln in ops:
        if kind == 0:
            out.extend(v[a:a + ln])
        else:
            out.extend(d[blob_off + a:blob_off + a + ln])
    assert len(out) == psize, 'size mismatch'
    assert hashlib.sha256(bytes(out)).digest() == psha, 'OUTPUT HASH MISMATCH'
    io.open(out_path, 'wb').write(bytes(out))
    return len(out)


if __name__ == '__main__':
    mode = sys.argv[1]
    if mode == 'make':
        nops, lit, total = make(sys.argv[2], sys.argv[3], sys.argv[4])
        print('ops=%d literal=%.1fMB of %.1fMB' % (nops, lit / 1048576.0, total / 1048576.0))
    elif mode == 'apply':
        n = apply(sys.argv[2], sys.argv[3], sys.argv[4])
        print('applied OK, %d bytes, hash verified' % n)
    else:
        print(__doc__)
