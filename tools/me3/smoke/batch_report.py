"""Per 10 s window: draws a frame, static meshes and how many could follow the first of their link. batch_report.py runtime.log"""
import re, sys
rows, cur, draws = [], {}, 0
tot = dict(same=0, diff=0, ok=0, bad=0, walk=0, walkbad=0, wex=0, wbad=0, missed=0, checked=0); offs = {}; why = {}
for l in open(sys.argv[1], encoding='utf-8', errors='replace'):
    t = l[12:20]
    if m := re.search(r'\[game-draws\] \d+ swaps: ([\d.]+) game', l): draws = float(m[1]); continue
    if m := re.search(r'\[static-batch\] (\w+), ([\w ]+): a frame ([\d.]+) meshes, ([\d.]+) follow.*?: ([\d.]+) need.*?, ([\d.]+) also st.*?, ([\d.]+) also te.*?, ([\d.]+) cannot.*?; ([\d.]+) rep', l):
        rows.append((t, draws, m[1] + ' ' + m[2].split()[0], *map(float, m.groups()[2:]))); continue
    if m := re.search(r'\[static-batch-why\] (\w+), (\w+).*?frame ([\d.]+) further.*?, ([\d.]+) for.*?setter: (\d+) of (\d+)', l):
        w = why.setdefault(m[1] + ' ' + m[2], [0] * 5); w[0] += 1
        for i in range(4): w[i + 1] += float(m[i + 3])
        continue
    if m := re.search(r'walk: (\d+) draws.*?, (\d+) did', l): tot['walk'] += int(m[1]); tot['walkbad'] += int(m[2])
    if m := re.search(r'(\d+) seen again: .*?the same, (\d+) different', l): tot['same'] += int(m[1]) - int(m[2]); tot['diff'] += int(m[2])
    if m := re.search(r'offset: (\d+) exact, (\d+) NOT', l): tot['wex'] += int(m[1]); tot['wbad'] += int(m[2])
    if m := re.search(r'missed setters: (\d+) of (\d+) checked', l):
        tot['missed'] += int(m[1]); tot['checked'] += int(m[2])
        for o, n in re.findall(r'\+(\w+): (\d+)', l.split('offsets')[-1]): offs[o] = offs.get(o, 0) + int(n)
print('time      draws  list               meshes follow  const  +strm  +tex  cannot repeat')
for r in rows:
    if r[3] >= 5: print(f'{r[0]} {r[1]:6.0f}  {r[2]:18}' + ''.join(f'{v:7.0f}' for v in r[3:]))
print(tot); print('missed offsets', dict(sorted(offs.items(), key=lambda x: -x[1])))
for k, w in why.items(): print(f'{k}: further leaders a frame {w[1]/w[0]:.1f} culling/bias, {w[2]/w[0]:.1f} other; follower missed setters {w[3]:.0f} of {w[4]:.0f}')
