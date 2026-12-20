#!/usr/bin/env python3
"""Ports the Dunwall tree's XDK-21076 value changes onto this tree with ME3 (XDK 20764, TU6) values.

Reads the Dunwall diff against the common Lazarus base (git diff -U0 d9486ba, written to a file), pairs each removed
line with its added line, and when the two differ ONLY in numbers / guest addresses, replaces that base line in this
tree with the added line, every Dunwall value translated to ME3:
  - device offsets: the region rule of out/d3d/me3_device_layout.txt (< 0x2B40 +0, 0x2FB8-0x34F4 -0x18,
    >= 0x3520 -0x10; values in the gaps are refused);
  - guest addresses: the matched Direct3D pairs (out/d3d/match_d3d_range_good.txt) plus the hand-checked ones below.
Anything else (other changes, unknown addresses, gap offsets, base line not found) is reported, not applied.

  python tools/me3/port_values.py <dunwall diff> [--apply]
"""
import difflib, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOKEN = re.compile(r'0x[0-9A-Fa-f]+u?|\b\d+u?\b|(?<![0-9A-Za-z])sub_[0-9A-F]{8}\b')

# Hand-checked (2026-12-10, aligned disassembly of Direct3D_CreateDevice / IsFencePending, see memory me3-d3d-layout).
ADDR = {
    0x82DA4678: 0x8314AB38,  # physical allocator (CreateDevice's 1st / 2nd bl)
    0x82D9ABC8: 0x831473D8,  # GetCurrentThreadId
    0x82B135B8: 0x82E96368,  # D3D hardware init
    0x834CFE60: 0x83A5F1A8,  # D3D's device pointer global (CreateDevice stw r31,-0xE58(r30))
    0x83495AC8: 0x839C4670,  # the global qword (CreateDevice ld r11,0x4670)
    0x820007BC: 0x82000854,  # VdGlobalDevice import slot (same resolved value 0xFFCAE000)
}


# Lines whose new value is not a plain device offset, written whole (2026-12-10, checked by hand).
SPECIAL = {
    # The game's XMemFree, as D3DResource_Destroy calls it (ME3 sub_82E7FE58 bl 0x8314AC70 in the slots where ME2's
    # sub_82A8E7A0 calls sub_82C4B2D8 and Dunwall's sub_82AF7010 calls sub_82DA47B0; Dunwall's tree kept ME2's address).
    'REX_IMPORT(__imp__sub_82C4B2D8, GameXMemFree, void(u32, u32));':
        'REX_IMPORT(__imp__sub_8314AC70, GameXMemFree, void(u32, u32));  /* ME3: D3DResource_Destroy sub_82E7FE58 calls it '
        '(Lazarus/ME2 sub_82C4B2D8) */  // me2-nx-deko: ME2\'s free (D3DResource_Destroy calls it)',
    # A size, not an offset: ME3's Direct3D_CreateDevice sub_82E817E8 `li r5,0x6080`, as Dunwall's.
    'constexpr u32 kDeviceAllocSize':
        'constexpr u32 kDeviceAllocSize = 0x6080;  /* ME3: Direct3D_CreateDevice sub_82E817E8 `li r5,0x6080` (Lazarus/ME2 0x5E00) */',
    # 64-byte chunk bounds: from the chunk of 11008 (+0) to the chunk holding the vertex declaration (ME3 12216 -> 12160).
    'constexpr u32 kDeltaPrivateUnreadBegin':
        'constexpr u32 kDeltaPrivateUnreadBegin = 11008, kDeltaPrivateUnreadEnd = 12160;  /* ME3: 11008 = 172 * 64 (+0 '
        'region), 12160 = the 64-byte chunk holding the vertex declaration (12216); Lazarus/ME2 10880, 11776 */',
}


def load_pairs():
    for name in ('out/d3d/match_d3d_range_good.txt', 'out/d3d/match_vs_dishonored.txt'):
        for l in open(os.path.join(ROOT, name)):
            m = re.match(r'\w+\s+ref 0x([0-9A-F]+) \(\s*\d+ ins\) -> sub_([0-9A-F]+) ([\d.]+)', l)
            if m and float(m.group(3)) >= 0.86:
                ADDR.setdefault(int(m.group(1), 16), int(m.group(2), 16))


def dev(v):
    if v < 0x2B40:
        return v
    if 0x2FB8 <= v <= 0x34F4:
        return v - 0x18
    if 0x3520 <= v <= 0x6080:
        return v - 0x10
    return None


def translate(tok_old, tok_new):
    """Base token -> Dunwall token -> ME3 token (None if unknown)."""
    if tok_new.startswith('sub_'):
        a = ADDR.get(int(tok_new[4:], 16))
        return f'sub_{a:08X}' if a else None
    suffix = 'u' if tok_new.endswith('u') else ''
    t = tok_new.rstrip('u')
    v = int(t, 0)
    hexa = t.lower().startswith('0x')
    if 0x82000000 <= v < 0x84000000:
        a = ADDR.get(v)
        return (f'0x{a:08X}' + suffix) if a else None
    m = dev(v)
    if m is None:
        return None
    return (f'0x{m:X}' if hexa else str(m)) + suffix


def main():
    diff_path, apply = sys.argv[1], '--apply' in sys.argv
    load_pairs()
    files, cur, hunk = {}, None, None
    for l in open(diff_path, encoding='utf-8', errors='replace'):
        if l.startswith('+++ '):
            cur = l[6:].rstrip('\n')
            files[cur] = []
        elif l.startswith('@@'):
            hunk = ([], [])
            files[cur].append(hunk)
        elif l.startswith('-') and not l.startswith('---'):
            hunk[0].append(l[1:].rstrip('\n'))
        elif l.startswith('+') and not l.startswith('+++'):
            hunk[1].append(l[1:].rstrip('\n'))
    applied, review = 0, []
    for path, hunks in files.items():
        target = os.path.join(ROOT, path)
        if not os.path.exists(target):
            review.append(f'{path}: not in this tree')
            continue
        text = open(target, encoding='utf-8', newline='').read()
        eol = '\r\n' if '\r\n' in text else '\n'
        lines = text.split(eol)
        changed = False
        for old, new in hunks:
            sm = difflib.SequenceMatcher(None, old, new, autojunk=False)
            for tag, i1, i2, j1, j2 in sm.get_opcodes():
                if tag != 'replace' or (i2 - i1) != (j2 - j1):
                    if tag != 'equal':
                        review.append(f'{path}: {tag} -{i2 - i1}/+{j2 - j1} lines: ' +
                                      ((new[j1:j2] or old[i1:i2]) or [''])[0].strip()[:150])
                    continue
                for o, n in zip(old[i1:i2], new[j1:j2]):
                    code_o, code_n = o.split('//')[0], n.split('//')[0]
                    code_o_cmp = re.sub(r'/\*.*?\*/', '', code_o)
                    if not code_o_cmp.strip():
                        continue  # a comment-only line: nothing to translate
                    special = SPECIAL.get(code_o_cmp.strip().split('=')[0].strip())
                    if special:
                        k = lines.index(o) if o in lines else None
                        if k is None:
                            review.append(f'{path}: base line not found: {o.strip()[:120]}')
                        else:
                            if '--show' in sys.argv:
                                print(f'SHOW {path}:{k + 1}: {o.strip()[:110]}\n     -> {special.strip()[:150]}')
                            lines[k] = special
                            changed = True
                            applied += 1
                        continue
                    if TOKEN.sub('#', code_o_cmp).rstrip() != TOKEN.sub('#', re.sub(r'/\*.*?\*/', '', code_n)).rstrip():
                        review.append(f'{path}: not values-only: {n.strip()[:150]}')
                        continue
                    to, tn = TOKEN.findall(code_o_cmp), TOKEN.findall(re.sub(r'/\*.*?\*/', '', code_n))
                    out, bad = code_o, []
                    for a, b in zip(to, tn):
                        if a == b:
                            continue
                        t = translate(a, b)
                        if t is None:
                            bad.append(f'{a}->{b}')
                            continue
                        out = re.sub(r'(?<![0-9A-Za-z])' + re.escape(a) + r'(?![0-9A-Za-z_])', t, out, count=1)
                    if bad:
                        review.append(f'{path}: untranslated {bad}: {n.strip()[:120]}')
                        continue
                    note = ' '.join(f'{a}' for a, b in zip(to, tn) if a != b)
                    comment = o[len(code_o):]
                    new_line = out.rstrip() + f'  /* ME3 (Lazarus/ME2: {note}) */' + (' ' + comment.lstrip() if comment else '')
                    try:
                        k = lines.index(o)
                    except ValueError:
                        review.append(f'{path}: base line not found: {o.strip()[:120]}')
                        continue
                    if '--show' in sys.argv:
                        print(f'SHOW {path}:{k + 1}: {o.strip()[:110]}\n     -> {new_line.strip()[:150]}')  # SHOW
                    lines[k] = new_line
                    changed = True
                    applied += 1
        if changed and apply:
            open(target, 'w', encoding='utf-8', newline='').write(eol.join(lines))
    print(f'{"applied" if apply else "would apply"} {applied} lines; {len(review)} for review:')
    for r in review:
        print('  ' + r)


if __name__ == '__main__':
    main()
