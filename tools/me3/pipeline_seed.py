#!/usr/bin/env python3
# ME3 (2026-12-23): one pipeline list for the console from what PC and console runs drew (me3_pipeline_seed, read by
# render/pipeline.cpp AddSeedList). A PC key becomes the console's: no output trim (dword 176; the deko3d build leaves it
# off), and a baked depth bias (184 / 188 / 192) becomes the dynamic one (reserved bit 2, kKeyDynamicBias). PC runs from
# before the 7e3 clamp's bits (reserved bits 8-11 = 0) are dropped where the same key with the bits is there.
#   python -I tools/me3/pipeline_seed.py <out> --pc <list>... --console <list>...
import argparse
import struct

KEY = 200


def load(path):
    d = open(path, 'rb').read()
    magic, version, key_size, streams = struct.unpack_from('<4sIII', d, 0)
    if magic != b'RNPL' or version != 4 or key_size != KEY:
        raise SystemExit(f'{path}: not a version 4 list')
    at, out = 16, {}
    while at + 4 <= len(d):
        n = struct.unpack_from('<I', d, at)[0]
        if n < KEY or at + 4 + n > len(d):
            print(f'{path}: stops at a damaged record, {len(d) - at} bytes left')
            break
        out[d[at + 4:at + 4 + KEY]] = d[at + 4 + KEY:at + 4 + n]
        at += 4 + n
    return d[:16], out


def console_key(key):
    k = bytearray(key)
    k[176:180] = bytes(4)
    if any(k[184:196]):
        k[184:196] = bytes(12)
        k[196] |= 4
    return bytes(k)


ap = argparse.ArgumentParser()
ap.add_argument('out')
ap.add_argument('--pc', nargs='*', default=[])
ap.add_argument('--console', nargs='*', default=[])
a = ap.parse_args()
head, con, pc = None, {}, {}
for p in a.console:
    head, r = load(p)
    con.update(r)
for p in a.pc:
    head, r = load(p)
    pc.update((console_key(k), v) for k, v in r.items())
clamped = {k[:196] + bytes([k[196], 0]) + k[198:] for k in pc if k[197]}
pc = {k: v for k, v in pc.items() if k in con or k[197] or k not in clamped}
both = {**pc, **con}
with open(a.out, 'wb') as f:
    f.write(head)
    for k, v in both.items():
        f.write(struct.pack('<I', KEY + len(v)) + k + v)
print(f'{a.out}: {len(both)} pipelines ({len(con)} from the console, {len(con.keys() & pc.keys())} of them in the PC list too)')
