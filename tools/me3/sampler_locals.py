"""Offline-only TU6 #771 prototype. No live generated files or hooks are replaced."""
import hashlib
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'out/stage2b_offline'
SIG = 'DEFINE_REX_FUNC(sub_82B64170)'
B55 = '261e27d8763251905118d7336a047568d6d7ff5e10a7ebb1d7e19ccd456f97ca'
REG = re.compile(r'\bctx\.(r(?:[3-9]|10|11))\b')


def extract(path):
    text = path.read_text()
    start = text.index(SIG)
    return text[start:text.index('\n}', start) + 2]


def localize(body, early=False):
    # Fail closed if codegen changes the shape, accesses, labels or hooks.
    if hashlib.sha256(body.encode()).hexdigest() != B55:
        raise ValueError('expected optimized TU6 B55 SetTextureParameter')
    for start, end in [('sub_82E86310(ctx, base);', 'loc_82B642D0:'),
                       ('loc_82B64344:', 'loc_82B64384:')]:
        i = body.index('\n', body.index(start)) + 1
        j = body.index(end, i)
        block = body[i:j]
        # All first writes are full. Only live-ins are copied from ctx.
        assigned, inputs, last = set(), set(), {}
        for n, line in enumerate(block.splitlines()):
            if line.strip().startswith('//'):
                continue
            if 'goto ' in line or '(ctx,' in line or line.endswith(':'):
                raise ValueError('unexpected control flow')
            write = re.match(r'^\s*ctx\.(r\d+)\.[us]64 = (.*);$', line)
            inputs.update(set(REG.findall(write[2] if write else line)) - assigned)
            if write:
                assigned.add(write[1])
                last[write[1]] = n
        regs = sorted(assigned, key=lambda x: int(x[1:]))
        decl = ''.join(f'\t\tPPCRegister loc_{r}' + (f' = ctx.{r};\n' if r in inputs else '{};\n') for r in regs)
        localized = REG.sub(lambda m: 'loc_' + m[1] if m[1] in assigned else m[0], block)
        if early:
            # Shorten live ranges. Publish each register at its final definition,
            # keeping a local for any later uses within this call-free block.
            lines = localized.splitlines(keepends=True)
            for r in regs:
                lines[last[r]] += f'\t\tctx.{r} = loc_{r};\n'
            localized = ''.join(lines)
            flush = ''
        else:
            flush = ''.join(f'\t\tctx.{r} = loc_{r};\n' for r in regs)
        body = body[:i] + '\t{\n' + decl + localized + flush + '\t}\n' + body[j:]
    return body


def forward_sampler_flag(body):
    """Keep r7 visible to hooks. Avoid the r7 reload on unchanged LOD bias."""
    if hashlib.sha256(body.encode()).hexdigest() != B55:
        raise ValueError('unexpected sampler control flow')
    for before, after in [
            ('uint32_t ea{};', 'uint32_t ea{};\n\tuint32_t sampler_flag{};'),
            ('ctx.r7.s64 = 0;', 'ctx.r7.s64 = 0;\n\tsampler_flag = 0;'),
            ('ctx.r7.s64 = 1;', 'ctx.r7.s64 = 1;\n\tsampler_flag = 1;'),
            ('sub_82E86878(ctx, base);', 'sub_82E86878(ctx, base);\n\tsampler_flag = ctx.r7.u32;'),
            ('cr6.compare<uint32_t>(ctx.r7.u32, 0, xer);', 'cr6.compare<uint32_t>(sampler_flag, 0, xer);')]:
        if body.count(before) != 1:
            raise ValueError(before)
        body = body.replace(before, after)
    return body


def emit():
    OUT.mkdir(exist_ok=True)
    original = extract(ROOT/'out/trace55/gen/sa2_recomp.73.cpp')
    changed = localize(original)
    # The archived RAW and new Stage 2b outputs can use different partitions.
    variants = {'original':original, 'localized':changed, 'early':localize(original, True)}
    variants['flag_only'] = forward_sampler_flag(original)
    if (OUT/'raw/codegen.stamp').exists():
        variants['raw'] = extract(ROOT/'out/trace55/raw/sa2_recomp.226.cpp')
        for path in (OUT/'raw').glob('sa2_recomp.*.cpp'):
            if SIG in path.read_text():
                variants['stage2b'] = extract(path)
                break
        if 'stage2b' not in variants:
            raise ValueError('missing stage2b body')
    result = []
    for name, body in variants.items():
        print(name, 'explicit context GPR references', len(REG.findall(body)))
        result.append(body.replace(SIG, 'extern "C" __declspec(noinline) void '+name+'(PPCContext& __restrict ctx, uint8_t* base)'))
    (OUT/'sampler_variants.inc').write_text('\n'.join(result)+'\n')
    print('variants',len(variants))


if __name__ == '__main__':
    emit()
