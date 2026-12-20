"""Structural check of ME3 Xbox 360 SFAR archives (big-endian): header, entry table, block table, data extent.

  python sfar_check.py <file.sfar>...

Entry = md5(16) + block index (u32) + uncompressed size (40-bit) + data offset (40-bit), 0x1E bytes.
Blocks of max_block bytes; the block table holds u16 compressed sizes (0 = stored, full block).
"""
import os, struct, sys

def u40(b):
    return int.from_bytes(b, 'big')

def check(path):
    size = os.path.getsize(path)
    f = open(path, 'rb')
    h = f.read(32)
    magic, ver, data_off, entry_off, count, block_off, max_block, comp = struct.unpack('>4sIIIIII4s', h)
    if magic != b'SFAR':
        return f'BAD MAGIC {magic!r}'
    f.seek(entry_off)
    ents = [f.read(0x1E) for _ in range(count)]
    f.seek(block_off)
    nblocks = (data_off - block_off) // 2
    blocks = struct.unpack(f'>{nblocks}H', f.read(nblocks * 2))
    end_max, problems, total_unc = 0, [], 0
    for i, e in enumerate(ents):
        bidx, = struct.unpack('>I', e[16:20])
        unc, off = u40(e[20:25]), u40(e[25:30])
        total_unc += unc
        if bidx == 0xFFFFFFFF:  # stored: the data is the file as is
            stored = getattr(check, 'stored', 0); check.stored = stored + 1
            end = off + unc
            end_max = max(end_max, end)
            if end > size:
                problems.append(f'stored entry {i}: data ends at {end:#x} > file size {size:#x}')
            continue
        n = (unc + max_block - 1) // max_block
        if bidx + n > nblocks:
            problems.append(f'entry {i}: blocks {bidx}+{n} past table ({nblocks})')
            continue
        csize = 0
        for k in range(n):
            c = blocks[bidx + k]
            csize += c if c else min(max_block, unc - k * max_block)
        end = off + csize
        end_max = max(end_max, end)
        if end > size:
            problems.append(f'entry {i}: data ends at {end:#x} > file size {size:#x}')
    status = 'OK' if not problems else 'PROBLEMS'
    out = (f'{status}: {count} files, {total_unc / 2**20:.1f} MiB unpacked, {comp.decode()}, '
           f'data end {end_max:#x} / file {size:#x}')
    if end_max < size - 0x10000:
        out += f'  (note: {size - end_max} bytes after the last entry)'
    return out + ''.join('\n    ' + p for p in problems[:5])

for p in sys.argv[1:]:
    try:
        print(f'{check(p)}  <- {p}')
    except Exception as ex:
        print(f'ERROR {ex}  <- {p}')
