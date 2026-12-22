"""Adds up '[me3-draws]' lines (me3_draw_census) by pass. python -I draw_census.py runtime.log [window|-1] [exe]
Passes by the innermost known function on the call path; what no rule names is listed by path."""
import os, re, sys, subprocess, collections
log = sys.argv[1]; pick = int(sys.argv[2]) if len(sys.argv) > 2 else -1
exe = sys.argv[3] if len(sys.argv) > 3 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../out/pc/sa2.exe')
wins = []
for l in open(log, errors='replace'):
    if '[me3-draws]' not in l: continue
    if m := re.search(r'window: (\d+) frames', l): wins.append((int(m[1]), [])); continue
    m = re.search(r'\] d (\d+) f (\d+) b (\d+) w (\d+) by (\d+) n (\d+) c (\d+) m (\d+) s (\d+) s1 (\d+) sp (\d+) vg (\d+) pg (\d+) ch (\S+) \| (.*)', l)
    if m and wins: wins[-1][1].append((list(map(int, m.groups()[:13])), m[14], m[15].strip().split('<')))
print('windows (frames, draws a frame):', [(f, round(sum(r[0][0] for r in rows) / max(f, 1))) for f, rows in wins])
frames, rows = wins[pick]
# image offsets -> names (hooked functions' bodies are not in the game's table)
off = sorted({p for r in rows for p in r[2] if int(p, 16) < 0x40000000})
sym = {}
if off:
    o = subprocess.run(['C:/Program Files/LLVM/bin/llvm-symbolizer.exe', '--obj=' + exe, '--relative-address', '--no-inlines', '--functions=linkage'],
                       input='\n'.join('0x' + p for p in off), capture_output=True, text=True).stdout
    for p, block in zip(off, o.strip().split('\n\n')): sym[p] = block.split('\n')[0]
def name(p):
    s = sym.get(p, p)
    m = re.search(r'sub_([0-9A-F]{8})', s)
    return m[1] if m else s
RULES = [  # innermost first match along the path
    ('Umbra box tests', {'82AC4760'}), ('prepass, Umbra', {'82AC3D10'}), ('prepass, game', {'82A0C5C8'}),
    ('base pass static', {'829D4ED8', '829D5448', '829D5278'}), ('velocity', set()),
    ('lights', {'829EA728'}), ('light setup/shadow', {'829EA140'}), ('shadow depth', {'82A23DA8'}),
    ('occlusion queries', {'82A12140'}), ('base pass, rest', {'82A0A8A0'}), ('DPG pass, rest', {'82A0AC90'}),
    ('postprocess', {'82A280B8', '82A29C08'}), ('InitViews', {'82A098C0'}), ('82A0B558 rest', {'82A0B558'}),
    ('82A0C0D8 rest', {'82A0C0D8'}), ('82549090', {'82549090'})]
tot = collections.defaultdict(lambda: [0] * 13); paths = collections.defaultdict(list)
for v, ch, path in rows:
    p = [name(x) for x in path]
    s = set(p)
    k = next((n for n, f in RULES if s & f), 'other')
    for i in range(13): tot[k][i] += v[i]
    paths[k].append((v, ch, p))
f = max(frames, 1)
print(f'window {pick}: {frames} frames; per frame: draws, attached, boxes | share: identical, constants only, + mesh buffers, one state chunk, more | after same path | bytes, VS+PS groups a draw')
for k, t in sorted(tot.items(), key=lambda x: -x[1][0]):
    d = t[0]
    print(f'{k:22} {d/f:7.1f} {t[1]/f:6.1f} {t[2]/f:6.1f} | {t[5]/d:4.0%} {t[6]/d:4.0%} {t[7]/d:4.0%} {t[9]/d:4.0%} {(t[8]-t[9])/d:4.0%} | {t[10]/d:4.0%} | {t[4]/d:5.0f} {t[11]/d:4.1f} {t[12]/d:4.1f}')
print('all', round(sum(t[0] for t in tot.values()) / f, 1))
SKIP = re.compile(r'82E8|Hook|hook|Queue|RtlUser|BaseThread|thread|std::|82B65')
for k, ps in sorted(paths.items(), key=lambda x: -tot[x[0]][0]):
    print('\n##', k)
    for v, ch, p in sorted(ps, key=lambda x: -x[0][0])[:7]:
        q = [x for x in p if not SKIP.search(x)][:9]
        print(f'  {v[0]/f:6.1f}  same {(v[5]+v[6]+v[7])/v[0]:4.0%} run {v[10]/v[0]:4.0%}  {"<".join(x[:40] for x in q)}  ch {",".join(sorted(ch.split(","), key=lambda c: -int(c.split(":")[1]) if ":" in c else 0)[:8])}')
