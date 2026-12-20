"""Pair the displacement of every memory / addi instruction of matched function pairs (ref XDK -> ours) and print
the offset map, to see where the D3D device layout shifts.

  dev_offsets.py <ref image> <our image> <match file> [max offset] [min score] [comma list of offsets]

Pairs are aligned with difflib on the mnemonic sequence; only equal runs vote.
"""
import collections, difflib, re, sys, capstone

BASE = 0x82000000
ref_img, our_img = open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read()
limit = int(sys.argv[4], 0) if len(sys.argv) > 4 else 0x7000
MIN_SCORE = float(sys.argv[5]) if len(sys.argv) > 5 else 0.97
CONSTS = [int(x, 0) for x in sys.argv[6].split(',')] if len(sys.argv) > 6 else None
md = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_64 | capstone.CS_MODE_BIG_ENDIAN)
MEM = re.compile(r'^(\w+), (-?0x[0-9a-f]+|-?\d+)\((r\d+)\)$')
ADDI = re.compile(r'^(r\d+), (r\d+), (-?0x[0-9a-f]+|-?\d+)$')


def ins(img, ea):
    c = img[ea - BASE:ea - BASE + 4]
    i = list(md.disasm(c, ea))
    return (i[0].mnemonic, i[0].op_str) if i else ('.long', c.hex())


pairs = collections.defaultdict(lambda: collections.Counter())
where = collections.defaultdict(set)
for line in open(sys.argv[3]):
    m = re.match(r'(\w+)\s+ref 0x([0-9A-F]+) \(\s*(\d+) ins\) -> sub_([0-9A-F]+) ([\d.]+)', line)
    if not m or float(m.group(5)) < MIN_SCORE:
        continue
    name, ra, n, oa = m.group(1), int(m.group(2), 16), int(m.group(3)), int(m.group(4), 16)
    a_list = [ins(ref_img, ra + 4 * k) for k in range(n)]
    b_list = [ins(our_img, oa + 4 * k) for k in range(n + n // 5 + 8)]  # ours may be a little longer
    sm = difflib.SequenceMatcher(None, [x[0] for x in a_list], [x[0] for x in b_list], autojunk=False)
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag != 'equal':
            continue  # only aligned runs: after an insertion, instruction k no longer pairs with k
        for (m1, o1), (m2, o2) in zip(a_list[i1:i2], b_list[j1:j2]):
            if m1 in ('lis', 'addis'):
                continue
            a, b = MEM.match(o1), MEM.match(o2)
            if a and b and a.group(3) != 'r1':
                d1, d2 = int(a.group(2), 0), int(b.group(2), 0)
            else:
                a, b = ADDI.match(o1), ADDI.match(o2)
                if not (a and b) or m1 != 'addi' or a.group(2) == 'r1':
                    continue
                d1, d2 = int(a.group(3), 0), int(b.group(3), 0)
            if 0 <= d1 < limit:
                pairs[d1][d2] += 1
                where[(d1, d2)].add(name)

if CONSTS:
    for c in CONSTS:
        votes = pairs.get(c)
        if not votes:
            print(f'{c:6d} {c:#06x}: NO EVIDENCE')
            continue
        top = votes.most_common()
        total = sum(votes.values())
        best, n = top[0]
        print(f'{c:6d} {c:#06x} -> {best:6d} {best:#06x} ({best - c:+d})  {n}/{total} votes' +
              (f'   others: {top[1:4]}' if len(top) > 1 else ''))
    sys.exit()
print(f'{"ref":>8} {"ours":>8} {"delta":>7}  count  functions')
for d1 in sorted(pairs):
    for d2, c in pairs[d1].most_common():
        fn = ','.join(sorted(where[(d1, d2)]))[:70]
        print(f'{d1:#8x} {d2:#8x} {d2 - d1:+7d}  {c:5d}  {fn}')
