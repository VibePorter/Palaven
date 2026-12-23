"""One 8-byte load and store for the 'lbzu 1 / stbu 1 / bdnz' copies of 8 bytes (cvar me3_byte_loops, 2026-12-23).

Left out: the bytecode loader (0x82475xxx-0x82476xxx, REX_LOOP_BARRIER form) and memcpy. Nearly all the rest are UnrealScript opcode handlers that read an unaligned 8-byte operand from the bytecode to the stack
and load it from there. The generated loop stays as the other branch: for any other count, for a target 1-7 bytes behind
the source (there the byte loop repeats bytes), and with the cvar off. Registers, CTR and ea end with the same values, both
ends of the target mark their store card. Notes: work/me3_perf_map/script_1223.md."""
import argparse
import re
from pathlib import Path

HEADER = '#include "me3_src/me3_byte_loops.h"\n'
MARK = '\tif (me3::g_byte_loops.load(std::memory_order_relaxed) && '
LOOP = re.compile(
    r'(?P<label>loc_(?P<site>[0-9A-F]{8})):\n'
    r'\t// lbzu (?P<v>r\d+),1\((?P<s>r\d+)\)\n'
    r'\tea = 1 \+ (?P<S>(?:ctx\.)?(?P=s))\.u32;\n'
    r'\t(?P<V>(?:ctx\.)?(?P=v))\.u64 = REX_LOAD_U8\(ea\);\n'
    r'\t(?P=S)\.u32 = ea;\n'
    r'\t// stbu (?P=v),1\((?P<d>r\d+)\)\n'
    r'\tea = 1 \+ (?P<D>(?:ctx\.)?(?P=d))\.u32;\n'
    r'\tREX_STORE_U8(?:_C)?\(ea, (?P=V)\.u8\);\n'
    r'\t(?P=D)\.u32 = ea;\n'
    r'\t// bdnz 0x[0-9a-f]{8}\n'
    r'\t--ctr\.u64;\n'
    r'\tif \(ctr\.u32 != 0\) goto (?P=label);\n')


def transform(text):
    done = 0

    def one(m):
        nonlocal done
        v, s, d = m['v'], m['s'], m['d']
        if len({v, s, d}) != 3 or len(re.findall(r'\b' + m['label'] + r'\b', text)) != 2:
            return m[0]  # another way into the loop
        if text[:m.start()].endswith('} else {\n'):
            return m[0]  # done by an earlier run
        done += 1
        V, S, D = m['V'], m['S'], m['D']
        return (f'{MARK}ctr.u64 == 8 && uint32_t({D}.u32 - {S}.u32) >= 8) {{\n'
                f'\t\tconst uint64_t word = REX_LOAD_U64({S}.u32 + 1);\n'
                f'\t\tREX_STORE_U64({D}.u32 + 1, word);\n'
                f'\t\tREX_CARD({D}.u32 + 1);\n'
                f'\t\tREX_CARD({D}.u32 + 8);\n'
                f'\t\t{V}.u64 = word & 0xFF;\n'
                f'\t\t{S}.u32 += 8;\n'
                f'\t\tea = {D}.u32 + 8;\n'
                f'\t\t{D}.u32 = ea;\n'
                f'\t\tctr.u64 = 0;\n'
                f'\t}} else {{\n{m[0]}\t}}\n')

    out = LOOP.sub(one, text)
    if done and HEADER not in out:
        out = HEADER + out
    return out, done


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--gen', type=Path, required=True)
    root = parser.parse_args().gen
    new = total = files = 0
    for path in sorted(root.glob('sa2_recomp.*.cpp')):
        raw = path.read_bytes()
        if b'// lbzu ' not in raw:
            continue
        text = raw.decode().replace('\r\n', '\n')
        out, done = transform(text)
        total += out.count(MARK)
        if done:
            path.write_bytes(out.encode())
            new += done
            files += 1
    if total < 100:
        raise ValueError(f'only {total} byte loops found: the generated code changed')
    print(f'ME3 byte loops: {total} (new {new}, in {files} files)')


if __name__ == '__main__':
    main()
