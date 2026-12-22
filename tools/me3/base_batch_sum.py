"""Sums '[base-batch]' lines per list; prints the busiest windows. python -I base_batch_sum.py runtime.log"""
import re, sys, collections
T = collections.defaultdict(lambda: [0, 0]); W = collections.defaultdict(list); bad = 0
for l in open(sys.argv[1], errors='replace'):
    if m := re.search(r'^\[\S+ ([\d:]+).*\[base-batch\] (.*?), a frame: ([\d.]+) static meshes, ([\d.]+) drawn.*?attached, ([\d.]+) attached, ([\d.]+) alone \(in links not known(.*?)\); groups refused(.*?); check: (\d+) compared, (\d+) wrong', l):
        T[m[2]][0] += int(m[9]); T[m[2]][1] += int(m[10])
        W[m[2]].append((float(m[3]), m[1], float(m[4]), float(m[5]), float(m[6]), m[7], m[8]))
    elif '[base-batch]' in l and 'ms a frame' not in l:
        bad += 1
        if bad < 9: print(l.strip()[:260])
for k, t in T.items():
    print(f'{k}: {t[0]} compared, {t[1]} wrong; meshes, time, leaders, attached, alone, unknown, refused:')
    for w in sorted(W[k], reverse=True)[:3]: print('   ', w, f'{w[3] / max(w[0], .01):.0%}')
