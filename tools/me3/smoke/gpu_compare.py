"""GPU time by kind of work (renut_gpu_profile + banjo_renut_diag_gpu_shaders) of two newgame.ps1 runs, over the opening scene.
gpu_compare.py RUN_A [RUN_B] [-n LINES]. ms a frame, each report weighted by its frames; reports before the scene are left out.
A kind outside a report's top 60 counts as 0 there. PC numbers: use them for which pass changed, not for console time."""
import os, re, sys
from collections import defaultdict
args = sys.argv[1:]; n = 30
if '-n' in args: i = args.index('-n'); n = int(args[i + 1]); del args[i:i + 2]
def load(run):
    reports, scene, cur = [], False, None
    for l in open(os.path.join(run, 'runtime.log'), encoding='utf-8', errors='replace'):
        if m := re.search(r'\[game-draws\] \d+ swaps: ([\d.]+)', l):
            if float(m[1]) == 0: reports, scene = [], True  # the opening video: what follows is the scene
        if m := re.search(r'GPU profile: ([\d.]+) ms per frame over (\d+) frames', l):
            cur = (float(m[1]), int(m[2]), {}); reports.append(cur); continue
        m = re.match(r'\s+([\d.]+) ms  (.+?)(?:  \(([\d.]+) draws a frame\))?\s*$', l)
        if m and cur: cur[2][m[2]] = (float(m[1]), float(m[3] or 0))
        elif l.startswith('['): cur = None
    frames = sum(r[1] for r in reports) or 1
    kinds = defaultdict(lambda: [0.0, 0.0])
    for _, f, k in reports:
        for name, (ms, d) in k.items(): kinds[name][0] += ms * f / frames; kinds[name][1] += d * f / frames
    return sum(r[0] * r[1] for r in reports) / frames, kinds, len(reports), scene
runs = [load(a) for a in args]
for a, r in zip(args, runs): print(f'{os.path.basename(a)}: {r[0]:.3f} ms a frame, {r[2]} reports' + ('' if r[3] else ' (NO opening video found: whole run)'))
if len(runs) == 1: rows = [(v[0], k, v, None) for k, v in runs[0][1].items()]
else: rows = [(abs(runs[1][1][k][0] - runs[0][1][k][0]), k, runs[0][1][k], runs[1][1][k]) for k in set(runs[0][1]) | set(runs[1][1])]
for _, k, a, b in sorted(rows, key=lambda r: -r[0])[:n]:
    print(f'{a[0]:7.3f} ({a[1]:6.1f})' + (f' -> {b[0]:7.3f} ({b[1]:6.1f})  {b[0]-a[0]:+.3f}' if b else '') + f'  {k}')
