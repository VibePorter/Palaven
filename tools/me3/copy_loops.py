"""Localize only the profiled TU6 ldu/stdu/bdnz loops after store cards and watch marks."""
import argparse
import re
from pathlib import Path


SITES = {
    '8255F9D0': ('8255FABC',),
    '82B004A8': ('82B004D8',),
    '82A03030': ('82A030F4', '82A032DC', '82A03338'),
    '82A039E8': ('82A03B04', '82A03B90'),
    '82A1D898': ('82A1E06C',),
    '82A31CA0': ('82A31D70', '82A31E2C', '82A31F14'),
    '82A88B18': ('82A88E88', '82A88EB8', '82A88ED4'),
    '82A00950': ('82A00A6C', '82A00C6C', '82A00CC0'),
    '828AD1E8': ('828AD360',),
    '82AEEC08': ('82AEEC38',),
}
HEADER = '#include "me3_src/me3_copy_loops.h"\n'


def localize(body, site):
    label = 'loc_' + site
    # No other entry, no watch writer, no implicit barrier or guest call.
    if body.count(label) != 2:
        raise ValueError(f'{site}: unexpected entry count')
    start = body.index(label + ':')
    match = re.match(r'loc_\w+:\n\t// ldu (r\d+),8\((r\d+)\).*?// stdu \1,8\((r\d+)\)', body[start:], re.S)
    if not match or len(set(match.groups())) != 3:
        raise ValueError(f'{site}: unexpected registers')
    val, src, dst = match.groups()
    original = f'''{label}:
	// ldu {val},8({src})
	ea = 8 + ctx.{src}.u32;
	ctx.{val}.u64 = REX_LOAD_U64(ea);
	ctx.{src}.u32 = ea;
	// stdu {val},8({dst})
	ea = 8 + ctx.{dst}.u32;
	REX_STORE_U64_C(ea, ctx.{val}.u64);
	ctx.{dst}.u32 = ea;
	// bdnz 0x{site.lower()}
	--ctr.u64;
	if (ctr.u32 != 0) goto {label};'''
    if not body.startswith(original, start):
        raise ValueError(f'{site}: generated copy loop changed')
    # Retain low-word updates, full final data register, CTR and ea. Preserve
    # forward overlap and one store-card write per guest store, even across pages.
    guard = '#if defined(__SWITCH__) && defined(__aarch64__)'
    replacement = f'''{guard}
	if (banjo::renut_gpu::g_me3_copy_locals.load(std::memory_order_relaxed)) {{
		uint32_t src = ctx.{src}.u32, dst = ctx.{dst}.u32;
		uint64_t left = ctr.u64;
		uint64_t word;
#pragma GCC unroll 8
		do {{
			src += 8;
			word = REX_LOAD_U64(src);
			dst += 8;
			REX_STORE_U64_C(dst, word);
			--left;
		}} while (uint32_t(left) != 0);
		ctr.u64 = left;
		ctx.{src}.u32 = src;
		ctx.{dst}.u32 = ea = dst;
		ctx.{val}.u64 = word;
	}} else
#endif
	{{
{original}
	}}'''
    # Regenerate from the retained original on subsequent post-codegen runs.
    prefix = body.rfind(guard + '\n\tif (banjo::renut_gpu::g_me3_copy_locals.', 0, start)
    end = start + len(original)
    if body[:start].endswith('} else\n#endif\n\t{\n'):
        if prefix < 0 or body[prefix:start].count('#endif') != 1 or not body.startswith('\n\t}', end):
            raise ValueError(f'{site}: unexpected wrapper')
        start, end = prefix, end + 3
    return body[:start] + replacement + body[end:]


def transform(text, addr):
    start = text.index(f'DEFINE_REX_FUNC(sub_{addr}) {{')
    end = text.index('\n}', start)
    body = text[start:end]
    for site in SITES[addr]:
        body = localize(body, site)
    return ('' if HEADER in text else HEADER) + text[:start] + body + text[end:]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--gen', type=Path, required=True)
    root = parser.parse_args().gen
    edits, found = {}, set()
    for path in root.glob('sa2_recomp.*.cpp'):
        raw = path.read_bytes()
        for addr in SITES:
            if f'DEFINE_REX_FUNC(sub_{addr})'.encode() not in raw:
                continue
            if addr in found:
                raise ValueError(f'duplicate {addr}')
            found.add(addr)
            text = edits.get(path) or raw.decode().replace('\r\n', '\n')
            edits[path] = transform(text, addr)
    if found != SITES.keys():
        raise ValueError(f'missing TU6 routines: {SITES.keys() - found}')
    for path, text in edits.items():
        if text != path.read_text(encoding='utf-8'):
            path.write_bytes(text.encode())
    print(f'ME3 copy locals: {sum(map(len, SITES.values()))} loops in {len(found)} functions')


if __name__ == '__main__':
    main()
