#!/usr/bin/env python3
# ME3 (2026-12-23): the DKSH cache as one small file the console keeps in RAM (me3_dksh_ram): deko3d_shaders.bin ->
# deko3d_shaders.pack. In the B83 play session 1,541 pipelines were built on the render thread at ~3 ms each, nearly all
# of it reads of 4 KB records from the SD card. Every record is a zstd frame (with checksum) against one shared
# dictionary, equal records stored once: 668 MB -> ~145 MB.
#   python tools/deko3d_cache_pack.py <deko3d_shaders.bin> [--level 19] [--jobs N]
# Format (little-endian; banjo_renut_deko3d.cpp PackHeader / PackEntry): "BDKP", u32 version 1, 16-byte compiler tag,
# u32 count, u32 dictionary size, u64 file size; count entries sorted by key (u64 key, u64 offset from the file's start,
# u32 compressed size, u32 size); the dictionary; the frames. The whole file is decompressed again and compared.
import argparse
import hashlib
import os
import random
import struct
import sys
import time
from concurrent.futures import ThreadPoolExecutor

import zstandard

DKSH = 0x48534B44


def records(data):
    if data[:4] != b'BDKC':
        raise SystemExit('not a DKSH cache')
    at, out = 24, {}
    while at + 16 <= len(data):
        key, size, magic = struct.unpack_from('<QII', data, at)
        if size < 64 or size > (16 << 20) or at + 12 + size > len(data) or magic != DKSH:
            break
        out[key] = (at + 12, size)
        at += 12 + size
    if at != len(data):
        raise SystemExit(f'{len(data) - at} bytes after the last whole record')
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('cache')
    ap.add_argument('--level', type=int, default=19)
    ap.add_argument('--jobs', type=int, default=min(12, os.cpu_count() or 4))
    a = ap.parse_args()
    t0 = time.time()
    data = open(a.cache, 'rb').read()
    recs = records(data)
    first, uniq = {}, []
    which = {}
    for key, (off, size) in sorted(recs.items(), key=lambda kv: kv[1][0]):
        h = hashlib.blake2b(data[off:off + size], digest_size=16).digest()
        if h not in first:
            first[h] = len(uniq)
            uniq.append((off, size))
        which[key] = first[h]
    rnd = random.Random(1)
    sample = [data[o:o + s] for o, s in rnd.sample(uniq, min(4000, len(uniq)))]
    dic = zstandard.train_dictionary(1 << 20, sample)
    dic.precompute_compress(level=a.level)
    raw = dic.as_bytes()

    def pack(part):
        c = zstandard.ZstdCompressor(level=a.level, dict_data=dic, write_checksum=True)
        return [c.compress(data[o:o + s]) for o, s in part]

    def check(item):
        part, frames = item
        d = zstandard.ZstdDecompressor(dict_data=zstandard.ZstdCompressionDict(raw))
        return all(d.decompress(f) == data[o:o + s] for (o, s), f in zip(part, frames))

    parts = [uniq[i:i + 500] for i in range(0, len(uniq), 500)]
    with ThreadPoolExecutor(a.jobs) as ex:
        packed = list(ex.map(pack, parts))
        if not all(ex.map(check, zip(parts, packed))):
            raise SystemExit('a record does not decompress to itself')
    frames = [f for p in packed for f in p]
    at = 40 + 24 * len(which) + len(raw)
    where = []
    for f in frames:
        where.append(at)
        at += len(f)
    out = a.cache[:-4] + '.pack' if a.cache.endswith('.bin') else a.cache + '.pack'
    with open(out + '.tmp', 'wb') as f:
        f.write(struct.pack('<4sI16sIIQ', b'BDKP', 1, data[8:24], len(which), len(raw), at))
        f.write(b''.join(struct.pack('<QQII', k, where[i], len(frames[i]), uniq[i][1]) for k, i in sorted(which.items())))
        f.write(raw)
        for fr in frames:
            f.write(fr)
    if os.path.getsize(out + '.tmp') != at:
        raise SystemExit('short write')
    os.replace(out + '.tmp', out)
    print(f'{out}: {len(which)} records ({len(uniq)} different), {len(data) / 1e6:.1f} MB -> {at / 1e6:.1f} MB, '
          f'checked, {time.time() - t0:.0f} s')


if __name__ == '__main__':
    sys.exit(main())
