"""Two newgame.ps1 runs side by side: draws a frame per window from the opening scene on, and a picture sheet.
compare_runs.py RUN_A RUN_B [sheet.png]"""
import re, sys, os
from datetime import datetime
def load(run):
    out = []
    for l in open(os.path.join(run, 'runtime.log'), encoding='utf-8', errors='replace'):
        if m := re.search(r'^\[(\S+ \S+)\].*\[game-draws\] \d+ swaps: ([\d.]+) game draws a frame \(min (\d+), max (\d+)\)', l):
            out.append((datetime.fromisoformat(m[1]), float(m[2]), int(m[3]), int(m[4])))
    zero = [i for i, r in enumerate(out) if r[1] == 0]  # the opening video draws nothing; the scene starts after it
    start = zero[-1] + 1 if zero else 0
    return [((r[0] - out[start][0]).total_seconds(),) + r[1:] for r in out[start:]]
a, b = load(sys.argv[1]), load(sys.argv[2])
print('  t A    mean  max |  t B    mean  max | mean B-A')
for x, y in zip(a, b): print(f'{x[0]:5.0f} {x[1]:7.0f} {x[3]:5} |{y[0]:5.0f} {y[1]:7.0f} {y[3]:5} | {y[1]-x[1]:+7.0f}')
n = min(len(a), len(b))
if n: print(f'mean of the scene: A {sum(r[1] for r in a[:n])/n:.0f}, B {sum(r[1] for r in b[:n])/n:.0f}')
if len(sys.argv) > 3:
    from PIL import Image
    pics = sorted(set(f for f in os.listdir(sys.argv[1]) if re.match(r't\d+\.png', f)) & set(os.listdir(sys.argv[2])))[-9:]
    w, h = 480, 270; s = Image.new('RGB', (w * 4 + 10, h * ((len(pics) + 1) // 2)))
    for i, f in enumerate(pics):
        for k, run in enumerate(sys.argv[1:3]):
            s.paste(Image.open(os.path.join(run, f)).convert('RGB').resize((w, h)), ((i % 2) * (2 * w + 10) + k * w, i // 2 * h))
    s.save(sys.argv[3]); print(sys.argv[3], pics)
