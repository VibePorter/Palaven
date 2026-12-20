"""ME3 TU6 B41 render stack-vector addresses. Run last, undo before other passes."""
import argparse
from pathlib import Path
import re

# Only the B41 self-profile hits. Never propagate vector contents or suppress stores.
HOT = set("""82A89050 82A88668 82888D38 82A8A868 82A1D898 82A03030 82451758 82A88B18
82A59C88 82A1E0B0 829EA140 82E8F000 82A2BAB8 82A89C30 824AD270 82A0A488 82A9CCC0
824E2298 82A098C0 82451960 82A4F888 82A1BA88 82A9AB38 82A18C70 8250E240 825A4958
829D7F18 829FDCA8 82E8FDB8 82A9CDF0 82510AE8 82E8F948 82528378 8252B228 829C89B0
825A9960 825F5A68 82B67138 82A0A768 82B662C8 829D0738 829ED1E0 82A8F7C0 82A2AC18
82A2F680""".split())
REG = r'(?:ctx\.|l+_|t_)?r\d+'
SP = r'(?:ctx\.r1|l_r1)'
SET = re.compile(rf'\t({REG})\.s64 = (?:({SP})\.s64 \+ )?(-?\d+);')
EA = re.compile(rf'\tea = \((?:({SP})\.u32 \+ )?({REG})\.u32\) & ~0xF;')
CALL = re.compile(r'(\w+)\s*\(')
SAFE = re.compile(r'simde_mm_\w+|REX_(?:LOAD_\w+|STORE_\w+|RAW_ADDR|CARD|BSWAP128|RO_\w+|'
                  r'SHUFFLE_TABLE|FNEG|F(?:ADD|SUB|MUL|DIV)S|FLUSH_KNOWN_(?:ON|OFF))|'
                  r'QuietSingleBits|SingleToDoublePure|(?:DoubleToSingle|RoundToSingle|SubSingle|'
                  r'MulSingle|SingleToDouble|GeZero)AnyMode|float|double|int|fma|fctidz|'
                  r'(?:enable|disable)FlushMode(?:Unconditional)?|__builtin_(?:clz|rotateleft32)')
FUNC = re.compile(r'^DEFINE_REX_FUNC\(sub_([A-F0-9]{8})\) \{\n(.*?)^\}',re.M|re.S)
GUARD = '#if defined(__SWITCH__) && defined(__aarch64__) // me3_stack_vectors\n'
END = '#endif // me3_stack_vectors\n'
BLOCK = re.compile('^'+re.escape(GUARD)+'.*?^'+re.escape(END),re.M|re.S)


def rewrite(body):
    lines = body.splitlines(keepends=True)
    known = {}
    count = 0
    for i, raw in enumerate(lines):
        line = raw.rstrip()
        if line in ('', '\t{', '\t}') or line.startswith('\t//'):
            continue
        if m := SET.fullmatch(line):
            reg, base, disp = m.groups()
            if re.fullmatch(SP,reg):
                known.clear()
            else:
                known[reg] = (base,int(disp))
            continue
        if m := EA.fullmatch(line):
            by, reg = m.groups()
            base, d = known.get(reg,(None,None))
            if d is None or d % 16 or bool(base) == bool(by):
                continue
            j = i+1
            while j < len(lines) and lines[j].startswith('\t//'):
                j += 1
            if j == len(lines) or lines[j].count('REX_RAW_ADDR(ea)') != 1 or 'simde__m128i*)REX_RAW_ADDR(ea)' not in lines[j]:
                continue
            # Mask distributes over a multiple of 16, including unaligned SP and
            # 32-bit wrap. All consumers (including cards) still use the same ea.
            lines[i] = f'\tea = (u32)(({base or by}.u32 & ~15u) + ({d}));\n'
            count += 1
            continue
        if (not line.startswith('\t') or re.search(r'\b(?:goto|return|if|else|switch)\b|[{}#]',line)
                or any(not SAFE.fullmatch(c) for c in CALL.findall(line))):
            known.clear()
            continue
        for match in re.finditer(rf'(?<![\w.])({REG})\b',line):
            rest = line[match.end():]
            if not rest.startswith('.') or re.match(r'\.\w+\s*(?:[-+|&^*/<>]*=(?!=)|\+\+|--)',rest):
                if re.fullmatch(SP,match[1]):
                    known.clear()
                known.pop(match[1],None)
    return ''.join(lines),count


def transform(text, found):
    def replace(m):
        addr,body = m.groups()
        if addr not in HOT:
            return m[0]
        if addr in found:
            raise ValueError(f'duplicate {addr}')
        fast,found[addr] = rewrite(body)
        if not found[addr]:
            return m[0]
        # One relaxed dispatch per call. Leave the guest entry, overrides and
        # original body intact. No additional branch inside vector loops.
        return (GUARD + f'static __attribute__((noinline)) REX_FUNC(me3_sv_{addr}) {{\n'
                + fast + '}\n' + END + m[0].split('\n',1)[0] + '\n' + GUARD
                + '\tif (banjo::renut_gpu::g_me3_stack_vectors.load(std::memory_order_relaxed))\n'
                + f'\t\treturn me3_sv_{addr}(ctx, base);\n' + END + body + '}')
    result = FUNC.sub(replace,text)
    if result != text:
        result = GUARD + '#include "me3_src/me3_stack_vectors.h"\n' + END + result
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--gen',type=Path,required=True)
    parser.add_argument('--restore',action='store_true')
    parser.add_argument('--check',action='store_true')
    args = parser.parse_args()
    found, edits = {}, {}
    hot = re.compile(rb'DEFINE_REX_FUNC\(sub_(?:'+b'|'.join(x.encode() for x in HOT)+rb')\)')
    for p in args.gen.glob('sa2_recomp.*.cpp'):
        raw = p.read_bytes()
        if b'// me3_stack_vectors' not in raw and (args.restore or not hot.search(raw)):
            continue
        old = raw.decode().replace('\r\n','\n')
        clean = BLOCK.sub('',old)
        new = clean if args.restore else transform(clean,found)
        if BLOCK.sub('',new) != clean:
            raise ValueError(f'non-reversible transform in {p}')
        if new != old:
            edits[p] = new
    if not args.restore:
        print(f'ME3 stack vectors: {sum(found.values())} addresses in {len(found)} routines')
        if HOT != found.keys() or not all(found.values()):
            raise ValueError(f'check TU6 generated bodies: {HOT-found.keys()}, {found}')
    if not args.check:
        for path,text in edits.items():
            path.write_bytes(text.encode())


if __name__ == '__main__':
    main()
