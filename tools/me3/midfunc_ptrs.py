"""ME3 (2026-12-10): code pointers that land inside a registered function, right after an unconditional exit.

The first PC run died on 0x82EC6148 ("call to invalid or unregistered function"): a function that follows a tail-call
bctr was merged into the one before it, so its vtable entry had no entry point. pointer_fixpoint.py looks only at gaps
no function owns; this finds the merged ones. Usage: midfunc_ptrs.py [image] [generated init]
"""
import bisect, re, struct, sys, collections
img = sys.argv[1] if len(sys.argv) > 1 else 'out/default_image.bin'
init = sys.argv[2] if len(sys.argv) > 2 else 'app/generated/default/sa2_init.cpp'
d = open(img, 'rb').read(); B = 0x82000000
CODE_LO, CODE_HI = 0x82450000, 0x83668A28
funcs = sorted(int(m, 16) for m in re.findall(r'\{ 0x([0-9A-F]{8}), sub_', open(init).read()))
fset = set(funcs)
w = lambda a: struct.unpack('>I', d[a - B:a - B + 4])[0]
def uncond_exit(x):  # blr, bctr, b (not bl)
    return x == 0x4E800020 or x == 0x4E800420 or (x >> 26 == 18 and (x & 3) == 0)
hits = collections.defaultdict(list)
for off in range(0, len(d) - 3, 4):
    v = struct.unpack('>I', d[off:off + 4])[0]
    if not (CODE_LO <= v < CODE_HI) or v & 3 or v in fset:
        continue
    at = B + off
    if CODE_LO <= at < CODE_HI:
        continue  # in code: jump tables, literals
    i = bisect.bisect_right(funcs, v) - 1
    if i < 0 or not uncond_exit(w(v - 4)):
        continue
    first = w(v)
    if first == 0 or first == 0x60000000:  # padding
        continue
    hits[v].append(at)
def branch_target(a, x):
    op = x >> 26
    if op == 18 and not (x & 1):  # b / ba (bl is a call)
        li = x & 0x3FFFFFC
        if li & 0x2000000: li -= 0x4000000
        return li if x & 2 else a + li
    if op == 16 and not (x & 1):  # bc
        bd = x & 0xFFFC
        if bd & 0x8000: bd -= 0x10000
        return bd if x & 2 else a + bd
    return None
def crossers(start, split):
    # branches in [start, split) that go to split or later (into the part a split would cut off)
    out = []
    for a in range(start, split, 4):
        t = branch_target(a, w(a))
        if t is not None and t >= split:
            out.append((a, t))
    return out
clean = 0
for v in sorted(hits):
    i = bisect.bisect_right(funcs, v) - 1
    end = funcs[i + 1] if i + 1 < len(funcs) else CODE_HI
    cr = [c for c in crossers(funcs[i], v) if c[1] < end]
    kind = 'clean' if not cr else 'crossed by ' + ', '.join(f'{a:08X}->{t:08X}' for a, t in cr[:3])
    clean += not cr
    print(f'0x{v:08X} inside sub_{funcs[i]:08X} (+0x{v - funcs[i]:X}); {len(hits[v])} pointer(s), first at 0x{hits[v][0]:08X}; {kind}')
print(f'{clean} clean', file=sys.stderr)
print(f'{len(hits)} addresses', file=sys.stderr)
