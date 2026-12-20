"""ME3 B55 TU6. Create only the render trail compilation units in a build directory."""
from pathlib import Path
import argparse
import hashlib
import re

MANIFEST = Path(__file__).with_name('trail_sites.tsv')
REG = r'(?:(?:l+_|ctx\.)?r\d+\.u32)'
LOAD = re.compile(rf'REX_LOAD_D_(?:U8|U16|U32|F32)\(({REG}), (-?\d+)\)')
INDEX = re.compile(rf'REX_LOAD_U(?:16|32)\(({REG} \+ {REG})\)')
OWNER = 'DEFINE_REX_FUNC(sub_825C42B8) {'
INCLUDE = '#include "me3_src/me3_trail_writer.h"\n'


def address(lines, i, op):
    if op.startswith('lvx128 ') and 'REX_RAW_ADDR(ea)' in lines[i]:
        if re.fullmatch(rf'\tea = \({REG}(?: \+ {REG})?\) & ~0xF;', lines[i-1]):
            return 'ea'
    m = LOAD.search(lines[i])
    if m:
        return f'{m[1]} + {m[2]}'
    m = INDEX.search(lines[i])
    if m:
        return m[1]
    raise ValueError(f'Unsupported address at {i+1}: {lines[i]}')


def generate(gen, out, manifest=MANIFEST):
    if gen.resolve() == out.resolve():
        raise ValueError('output must be separate from generated sources')
    files = {}
    seen = set()
    for row in manifest.read_text().splitlines():
        if row.startswith('file\t'):
            _, name, digest = row.split('\t')
            if not re.fullmatch(r'sa2_recomp\.\d+\.cpp', name) or name in files:
                raise ValueError(name)
            files[name] = digest, {}
        else:
            pc, func, line, op = row.split('\t')
            i = int(line)-1
            if pc in seen or i in files[name][1] or not re.fullmatch('[0-9A-F]{8}', pc):
                raise ValueError(row)
            files[name][1][i] = pc, func, op
            seen.add(pc)
    if len(seen) != 226:
        raise ValueError('expected 226 TU6 loads')
    copies = {}
    scopes = 0
    for name, (digest, sites) in files.items():
        src = (gen/name).read_text(encoding='utf8')
        if hashlib.sha256(src.encode()).hexdigest() != digest:
            raise ValueError(f'{name} differs from B55. Revalidate before enabling ME3_MEMORY_TRAIL')
        lines = src.splitlines()
        result = [INCLUDE.rstrip()]
        owner = note = None
        for i, line in enumerate(lines):
            if line.startswith('DEFINE_REX_FUNC('):
                owner = line.split('(')[1].split(')')[0]
                note = None
            if line.startswith('\t// '):
                note = line[4:]
            if i in sites:
                pc, func, op = sites[i]
                if owner != func or note != op:
                    raise ValueError(f'wrong instruction for {pc} in {name}:{i+1}')
                ea = address(lines, i, op)
                result.append(f'\tME3_TRAIL_LOAD(ctx, {ea}); // {pc}')
            result.append(line)
            if line == OWNER:
                result.append('\tme3_trail::RenderScope me3_render_scope(&ctx, base);')
                scopes += 1
        if any(not 0 <= i < len(lines) for i in sites):
            raise ValueError(name)
        copies[name] = '\n'.join(result) + ('\n' if src.endswith('\n') else '')
    if scopes != 1:
        raise ValueError('expected exactly one TU6 render loop')
    out.mkdir(parents=True, exist_ok=True)
    for name, text in copies.items():
        path = out/name
        if not path.exists() or path.read_bytes() != text.encode():
            path.write_bytes(text.encode())
    return list(copies)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--gen', required=True, type=Path)
    parser.add_argument('--out', required=True, type=Path)
    args = parser.parse_args()
    print(';'.join(generate(args.gen, args.out)))
