"""Wwise's three scalar loops in 32-bit floats (me3_sound_native, 2026-12-23): writes <gen>/me3_sound_scalar.inc.

82F684D8 the six-channel limiter, 82F2CCF0 and 82EC5B70 the tone filters. The recompiler keeps every FPR as a double and
checks each lfs / stfs for bits a double cannot carry; these loops hold nothing but singles, so here an FPR is a float, a
GPR a uint32_t, and the stack slots below r1 are locals. Same operations in the same order (read from the comments of the
generated code). fmadds is a float fma: one rounding, as on the console. No register of the guest is written: the callers
(link-time optimised) keep values in volatile registers across these calls. Notes: work/me3_perf_map/wwise_1223.md."""
import argparse
import re
from pathlib import Path

FUNCS = {'82F684D8': 'Limiter', '82F2CCF0': 'Filter', '82EC5B70': 'FilterEq'}
ARGS = range(3, 11)
PEAK_LOOP = 'loc_82F688CC'


def ops_of(root, address):
    head = f'DEFINE_REX_FUNC(sub_{address}) {{'
    for path in sorted(root.glob('sa2_recomp.*.cpp')):
        text = path.read_text(encoding='utf-8')
        if head not in text:
            continue
        body = text.split(head, 1)[1].split('\n}', 1)[0]
        return re.findall(r'^(?:\t// ([a-z][a-z0-9.]* ?[^\n]*?) *|(loc_[0-9A-F]{8}):)$', body, re.M)
    raise ValueError(f'{address} not found')


def translate(address, ops):
    out, fpr, gpr, labels = [], set(), set(), set()
    kind = {}     # fN: 's' float in fN, 'i' 64-bit image in xN, 'd' double in dN
    wide = set()  # registers with an x / d variable
    slots = [0]

    def g(r):
        if r != 'r1':
            gpr.add(r)
        return r

    def f(r):
        if kind.get(r, 's') != 's':
            raise ValueError(f'{address}: {r} is {kind[r]} where a single is read')
        fpr.add(r)
        return r

    def put(r):
        kind[r] = 's'
        fpr.add(r)
        return r

    def x(r, k):
        if kind.get(r) != k:
            raise ValueError(f'{address}: {r} is {kind.get(r)}, wanted {k}')
        return r

    def slot(off):
        slots[0] = max(slots[0], (-off + 7) // 8 * 8)
        return f'S[(kSlots + ({off})) / 4]'

    def mem(op):  # d(rA)
        m = re.fullmatch(r'(-?\d+)\((r\d+)\)', op)
        return int(m[1]), m[2]

    skip_save = re.compile(r'0x8332d[cd]')
    for text, label in ops:
        if label:
            labels.add(label)
            # Kinds must agree at a label; only singles are live there (checked by the reads below).
            for r in list(kind):
                if kind[r] != 's':
                    kind[r] = '?'
            if label == PEAK_LOOP:  # its first whole blocks at once, as tools/me3/hotloops.py does in the generated code
                out.append('{ const uint32_t skip = PeakPrefix(base, r6, int32_t(r26), f12); r5 += skip; r6 += 4 * skip; }')
            out.append(f'{label}:;')
            continue
        name, _, rest = text.partition(' ')
        a = [p.strip() for p in rest.split(',')] if rest else []
        if name in ('mflr',) or (name in ('bl', 'b') and skip_save.match(a[-1])):
            if name == 'b':
                out.append('return;')
            continue
        if name == 'addi' and a[0] == 'r12' and a[1] == 'r1':
            continue
        if name == 'blr':
            out.append('return;')
        elif name in ('beqlr',):
            out.append('if (eq) return;')
        elif name in ('lfs', 'lfsu', 'lfsx', 'stfs', 'stfsu', 'stfsx', 'lwz', 'lhz', 'stw'):
            if name.endswith('x'):
                ea, off, ra = f'{g(a[1])} + {g(a[2])}', None, None
            else:
                off, ra = mem(a[1])
                ea = f'{"r1" if ra == "r1" else g(ra)} + {off}u' if off >= 0 else f'{"r1" if ra == "r1" else g(ra)} - {-off}u'
            local = ra == 'r1' and off < 0
            if name.endswith('u'):
                out.append(f'{g(ra)} = {ea};')
                ea = ra
            if name.startswith('lfs'):
                assert not local
                out.append(f'{put(a[0])} = LoadF(base, {ea});')
            elif name.startswith('stfs'):
                assert not local
                out.append(f'StoreF(base, {ea}, {f(a[0])});')
            elif name == 'lwz':
                out.append(f'{g(a[0])} = {slot(off) if local else f"Load32(base, {ea})"};')
            elif name == 'lhz':
                assert not local
                out.append(f'{g(a[0])} = Load16(base, {ea});')
            else:
                out.append(f'{slot(off)} = {g(a[0])};' if local else f'Store32(base, {ea}, {g(a[0])});')
        elif name in ('stfd', 'std', 'lfd', 'ld'):
            off, ra = mem(a[1])
            if ra != 'r1' or off >= 0 or off % 8:
                raise ValueError(f'{address}: {text}')
            hi, lo = slot(off), slot(off + 4) if off + 4 < 0 else None
            if name == 'stfd':
                out.append(f'{{ const uint64_t v = uint64_t({x(a[0], "i") and "x" + a[0]}); {hi} = uint32_t(v >> 32); {lo} = uint32_t(v); }}')
            elif name == 'std':
                out.append(f'{{ const int64_t v = int32_t({g(a[0])}); {hi} = uint32_t(uint64_t(v) >> 32); {lo} = uint32_t(v); }}')
            elif name == 'lfd':
                kind[a[0]] = 'i'
                wide.add(('int64_t', 'x' + a[0]))
                out.append(f'x{a[0]} = int64_t(uint64_t({hi}) << 32 | {lo});')
            else:
                out.append(f'{g(a[0])} = {lo};')
        elif name == 'fctiwz':
            src = f(a[1])
            kind[a[0]] = 'i'
            wide.add(('int64_t', 'x' + a[0]))
            out.append(f'x{a[0]} = rex::ppc::fctiwz(double({src}));')
        elif name == 'fcfid':
            src = 'x' + x(a[1], 'i')
            kind[a[0]] = 'd'
            wide.add(('double', 'd' + a[0]))
            out.append(f'd{a[0]} = double({src});')
        elif name == 'frsp':
            src = 'd' + x(a[1], 'd')
            out.append(f'{put(a[0])} = float({src});')
        elif name in ('fadds', 'fsubs', 'fmuls'):
            e = f'{f(a[1])} {dict(fadds="+", fsubs="-", fmuls="*")[name]} {f(a[2])}'
            out.append(f'{put(a[0])} = {e};')
        elif name in ('fmadds', 'fmsubs'):  # D = A * C +- B
            e = f'Fma({f(a[1])}, {f(a[2])}, {"-" if name == "fmsubs" else ""}{f(a[3])})'
            out.append(f'{put(a[0])} = {e};')
        elif name == 'fsel':
            e = f'{f(a[1])} >= 0.0f ? {f(a[2])} : {f(a[3])}'
            out.append(f'{put(a[0])} = {e};')
        elif name == 'fabs':
            e = f'__builtin_fabsf({f(a[1])})'
            out.append(f'{put(a[0])} = {e};')
        elif name == 'fmr':
            e = f(a[1])
            out.append(f'{put(a[0])} = {e};')
        elif name == 'fcmpu':
            out.append(f'lt = {f(a[1])} < {f(a[2])}; gt = {a[1]} > {a[2]}; eq = {a[1]} == {a[2]};')
        elif name in ('cmpw', 'cmpwi', 'cmplw', 'cmplwi'):
            t = 'int32_t' if name in ('cmpw', 'cmpwi') else 'uint32_t'
            b = a[2] if a[2].lstrip('-').isdigit() else g(a[2])
            out.append(f'lt = {t}({g(a[1])}) < {t}({b}); gt = {t}({a[1]}) > {t}({b}); eq = {t}({a[1]}) == {t}({b});')
        elif name in ('blt', 'bgt', 'beq', 'bne', 'ble', 'bge'):
            c = dict(blt='lt', bgt='gt', beq='eq', bne='!eq', ble='!gt', bge='!lt')[name]
            out.append(f'if ({c}) goto loc_{a[-1][2:].upper()};')
        elif name == 'mtctr':
            out.append(f'ctr = {g(a[0])};')
        elif name == 'bdnz':
            out.append(f'if (--ctr) goto loc_{a[0][2:].upper()};')
        elif name == 'li':
            out.append(f'{g(a[0])} = uint32_t({a[1]});')
        elif name == 'lis':
            out.append(f'{g(a[0])} = uint32_t({a[1]}) << 16;')
        elif name in ('addi', 'add', 'subf', 'mr', 'and', 'mullw', 'extsw'):
            e = {'addi': lambda: f'{g(a[1])} + uint32_t({a[2]})', 'add': lambda: f'{g(a[1])} + {g(a[2])}',
                 'subf': lambda: f'{g(a[2])} - {g(a[1])}', 'mr': lambda: g(a[1]), 'and': lambda: f'{g(a[1])} & {g(a[2])}',
                 'mullw': lambda: f'{g(a[1])} * {g(a[2])}', 'extsw': lambda: g(a[1])}[name]()
            if 'r1' in a:
                raise ValueError(f'{address}: {text}')
            out.append(f'{g(a[0])} = {e};')
        elif name in ('rlwinm', 'rotlwi'):
            sh = int(a[2])
            mb, me = (int(a[3]), int(a[4])) if name == 'rlwinm' else (0, 31)
            mask = (0xFFFFFFFF >> mb) & (0xFFFFFFFF << (31 - me)) & 0xFFFFFFFF
            if mb > me:
                raise ValueError(f'{address}: {text}')
            out.append(f'{g(a[0])} = __builtin_rotateleft32({g(a[1])}, {sh}) & 0x{mask:X}u;')
        elif name == 'srawi':
            sh = int(a[2])
            out.append(f'ca = int32_t({g(a[1])}) < 0 && ({a[1]} & 0x{(1 << sh) - 1:X}u); {g(a[0])} = uint32_t(int32_t({a[1]}) >> {sh});')
        elif name == 'addze':
            out.append(f'{g(a[0])} = {g(a[1])} + ca;')
        elif name == 'subfc':
            out.append(f'{{ const uint32_t v = {g(a[2])} - {g(a[1])}; ca = {a[2]} >= {a[1]}; {g(a[0])} = v; }}')
        elif name == 'subfe':
            out.append(f'{{ const uint64_t v = uint64_t(uint32_t(~{g(a[1])})) + {g(a[2])} + ca; ca = uint32_t(v >> 32); {g(a[0])} = uint32_t(v); }}')
        else:
            raise ValueError(f'{address}: no rule for "{text}"')
    used = {m for line in out for m in re.findall(r'goto (loc_[0-9A-F]{8})', line)}
    if used - labels:
        raise ValueError(f'{address}: labels {used - labels}')
    out = [line for line in out if not (line.startswith('loc_') and line[:12] not in used)]
    num = lambda r: int(r[1:])
    head = [f'[[maybe_unused]] uint32_t {", ".join(f"{r} = ctx.{r}.u32" if num(r) in ARGS else f"{r} = 0" for r in sorted(gpr, key=num))};',
            '[[maybe_unused]] const uint32_t r1 = ctx.r1.u32;',
            f'[[maybe_unused]] float {", ".join(f"{r} = 0" for r in sorted(fpr, key=num))};',
            '[[maybe_unused]] bool lt = false, gt = false, eq = false;',
            '[[maybe_unused]] uint32_t ctr = 0, ca = 0;']
    head += [f'{t} {n} = 0;' for t, n in sorted(wide, key=lambda p: p[1])]
    if slots[0]:
        head += [f'constexpr int kSlots = {slots[0]};', 'uint32_t S[kSlots / 4]{};']
    return '\n'.join('  ' + line for line in head + out)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--gen', type=Path, required=True)
    root = parser.parse_args().gen
    text = '// Written by tools/me3/sound_scalar.py; do not edit.\n'
    for address, name in FUNCS.items():
        ops = ops_of(root, address)
        text += f'\nvoid {name}(const PPCContext& ctx, uint8_t* base) {{  // sub_{address}, {len(ops)} lines\n{translate(address, ops)}\n}}\n'
    path = root / 'me3_sound_scalar.inc'
    if not path.exists() or path.read_text(encoding='utf-8') != text:
        path.write_text(text, encoding='utf-8', newline='\n')
    print(f'ME3 sound: {len(FUNCS)} scalar loops in {path.name}')


if __name__ == '__main__':
    main()
