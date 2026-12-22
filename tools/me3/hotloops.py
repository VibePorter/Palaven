"""ME3 optimised post-codegen pass. Keep each insertion local to one TU6 routine."""
import argparse
from pathlib import Path

HEADER = '#include "me3_src/me3_hotloops.h"\n'
LIGHTS = '#include "me3_src/me3_light_lists.h"\n'
GUARD = '#if defined(__SWITCH__) && defined(__aarch64__)'
RULES = {
    '82F684D8': [
        ('ctx.fpscr.disableFlushMode();\n\tl_f0.f64 = double(REX_LOAD_D_F32(l_r3.u32, 5144));',
         '\tconst bool me3_peak = banjo::renut_gpu::Me3PeakOn();'),
        ('// addi r4,r26,-3\n\tl_r4.s64 = r26.s64 + -3;',
         '''\tif (me3_peak) {
\t\tconst auto skip = me3::PeakPrefix(base, l_r6.u32, r26.s32, l_f12.f64);
\t\tl_r5.s64 += skip;
\t\tl_r6.u64 += skip * 4u;
\t}''')],
    '82A0D038': [
        ('// cmplwi cr6,r29,0\n\tcr6.compare<uint32_t>(r29.u32, 0, xer);\n\t// bne cr6,0x82a0d444',
         '''\tif (!cr6.eq) {
\t\tconst float threshold = banjo::renut_gpu::Me3PrepassThreshold(float(ll_f0.f64));
\t\tif (threshold > 0) {
\t\t\tconst float radius = REX_LOAD_D_F32(r22.u32, 40);
\t\t\tif (radius * radius <= float(double(threshold) * f31.f64)) {
\t\t\t\tbanjo::renut_gpu::Me3PrepassExcluded();
\t\t\t\tgoto loc_82A0D4B4;
\t\t\t}
\t\t}
\t}'''),
        ('// lwz r24,0(r22)\n\tr24.u64 = REX_LOAD_D_U32(r22.u32, 0);',
         '\tif (banjo::renut_gpu::Me3HeadHintOn()) REX_PREFETCH(r24.u32 + 128u, 0);'),
        # ME3 (2026-12-22): me3_light_lists.h, the light list walk 82A0DEB4..82A0E11C
        ('// lwz r25,128(r24)\n\tr25.u64 = REX_LOAD_D_U32(r24.u32, 128);',
         '\tif (r25.u32) r25.u64 = me3::LightFirst(base, r24.u32, r25.u32);'),
        ('// lwz r25,52(r25)\n\tr25.u64 = REX_LOAD_D_U32(r25.u32, 52);',
         '\tr25.u64 = me3::LightNext(base, r25.u32);'),
        ('// rlwimi r28,r11,27,4,4\n\tr28.u64 = ((uint32_t)(ctx.r11.u32 << 27) & 0x8000000u) | (r28.u64 & 0xFFFFFFFFF7FFFFFF);',
         '\tme3::LightCheck(base, r25.u32, ctx.r10.u32);')]
}

def transform(text, addr):
    start = text.index('DEFINE_REX_FUNC(sub_' + addr + ')')
    end = text.find('\nDEFINE_REX_FUNC(', start + 1)
    if end == -1:
        end = len(text)
    body = text[start:end]
    for anchor, code in RULES[addr]:
        if body.count(anchor) != 1:
            raise ValueError(f'TU6 {addr}: generated shape changed at {anchor}')
        if '0x82a0d444' in anchor or 'me3::Light' in code:
            new = f'{anchor}\n{code}'  # both PC verification and Switch
        else:
            new = f'{anchor}\n{GUARD}\n{code}\n#endif'
        if new not in body:
            body = body.replace(anchor, new)
    head = '' if HEADER in text else HEADER
    if 'me3::Light' in body and LIGHTS not in text:
        head += LIGHTS
    return head + text[:start] + body + text[end:]

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--gen', type=Path, required=True)
    root = parser.parse_args().gen
    edits = {}
    found = set()
    for path in root.glob('sa2_recomp.*.cpp'):
        raw = path.read_bytes()
        for addr in RULES:
            if f'DEFINE_REX_FUNC(sub_{addr})'.encode() not in raw:
                continue
            if addr in found:
                raise ValueError(f'duplicate {addr}')
            found.add(addr)
            text = edits.get(path, raw.decode().replace('\r\n', '\n'))
            edits[path] = transform(text, addr)
    if found != RULES.keys():
        raise ValueError(f'missing TU6 routines: {RULES.keys() - found}')
    for path, text in edits.items():
        if text != path.read_text(encoding='utf-8'):
            path.write_bytes(text.encode())
        print('ME3 hot loops:', path.name)

if __name__ == '__main__':
    main()
