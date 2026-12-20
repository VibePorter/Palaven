"""Compare matched function pairs instruction by instruction and print differing immediates (not branch targets).

  imm_diff.py <ref image> <our image> <match file>
Match file lines: '<name>  ref 0xADDR (N ins) -> sub_XXXXXXXX score ...'.
"""
import re, sys, capstone

BASE = 0x82000000
ref_img, our_img = open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read()
md = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_64 | capstone.CS_MODE_BIG_ENDIAN)


def listing(img, addr, n):
    out = []
    for k in range(n):
        ea = addr + 4 * k
        c = img[ea - BASE:ea - BASE + 4]
        i = list(md.disasm(c, ea))
        out.append((ea, i[0].mnemonic, i[0].op_str) if i else (ea, '.long', c.hex()))
    return out


for line in open(sys.argv[3]):
    m = re.match(r'(\w+)\s+ref 0x([0-9A-F]+) \(\s*(\d+) ins\) -> sub_([0-9A-F]+) ([\d.]+)', line)
    if not m:
        continue
    name, ra, n, oa, score = m.group(1), int(m.group(2), 16), int(m.group(3)), int(m.group(4), 16), m.group(5)
    a, b = listing(ref_img, ra, n), listing(our_img, oa, n)
    diffs = []
    for (ea1, m1, o1), (ea2, m2, o2) in zip(a, b):
        if m1 != m2:
            diffs.append(f'{ea2:08X}: ours "{m2} {o2}" vs ref "{m1} {o1}"')
            continue
        if o1 == o2 or m1.startswith('b'):
            continue
        if m1 in ('lis', 'addis'):  # global addresses differ per image
            continue
        if m1 in ('addi', 'ori') and re.search(r'r\d+, r\d+, -?0x[0-9a-f]{3,}$', o1) and 'r1,' not in o1:
            # low half of a global address after lis: skip only when the register came from lis (heuristic: large)
            pass
        diffs.append(f'{ea2:08X}: ours "{m2} {o2}" vs ref "{m1} {o1}"')
    print(f'== {name} score {score} ref {ra:08X} ours {oa:08X}: {len(diffs)} differing')
    for d in diffs[:25]:
        print('   ', d)
