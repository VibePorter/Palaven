"""Sorts the resolves (EDRAM -> texture copies) of the frames traced by --banjo_renut_diag_resolve_trace=true.

python -I resolve_trace.py runtime.log [--frames] [-n N]
For each resolve: what happens next to its source (cleared whole, partly cleared, drawn into: with how many draws), and whether the
texture is sampled later in the same frame. The trace has only the FIRST sample of a texture in a frame: a texture resolved
twice in a frame, or read only by the next frame or by the present, shows as 'not seen read' - a candidate, not a proof.
"""
import argparse
import re
from collections import Counter, defaultdict

RES = re.compile(r'\[trace\] resolve (\w+) (\w{8}) \((\d+)x(\d+) fmt (\d+) samples (\d+)\) -> texture (\w{8}) at \((-?\d+),(-?\d+)\) '
                 r'level (\d+) slice (\d+), rect \((-?\d+),(-?\d+)\)-\((-?\d+),(-?\d+)\), flags (\w+)')
VIEW = re.compile(r'\[trace\]   source view: .*host target of (\w{8}) \(scale (\d+), format (\d+), writes (\d+)\)')
TGT = re.compile(r'\[trace\] targets: (\d+) draws before; now (\d+) colour (\w{8}) (\w{8}) .* depth (\w{8})')
CLR = re.compile(r'\[trace\] clear (\w+) rect \((-?\d+),(-?\d+)\)-\((-?\d+),(-?\d+)\) of (\d+)x(\d+) .* target (\w{8})')
SMP = re.compile(r'\[trace\] sample (?:resolved|depth words(?: \(view\))?) (\w{8})(?:.*from the resolve of (\w{8}))?')


def frames(path):
    cur = None
    for line in open(path, encoding='utf-8', errors='replace'):
        if '[trace]' not in line:
            continue
        if 'frame start' in line:
            cur = []
        elif 'frame end' in line:
            if cur is not None:
                yield cur
            cur = None
        elif cur is not None:
            if m := RES.search(line):
                g = m.groups()
                bias = int(g[15], 16) >> 26
                cur.append(dict(k='res', kind=g[0], src=g[1], w=int(g[2]), h=int(g[3]), fmt=int(g[4]), ms=int(g[5]), dst=g[6],
                                at=(int(g[7]), int(g[8])), level=int(g[9]), slice=int(g[10]), rect=tuple(map(int, g[11:15])),
                                flags=int(g[15], 16), bias=bias - 64 if bias > 31 else bias))
            elif (m := VIEW.search(line)) and cur and cur[-1]['k'] == 'res':
                cur[-1]['host'] = m[1]
            elif m := TGT.search(line):
                if cur:
                    for e in reversed(cur):
                        if e['k'] == 'tgt':
                            e['draws'] = int(m[1])
                            break
                cur.append(dict(k='tgt', set={x for x in m.group(3, 4, 5) if x != '00000000'}, draws=0))
            elif m := CLR.search(line):
                r, w, h = tuple(map(int, m.group(2, 3, 4, 5))), int(m[6]), int(m[7])
                cur.append(dict(k='clr', flags=int(m[1], 16), tgt=m[8], whole=r[0] <= 0 and r[1] <= 0 and r[2] >= w and r[3] >= h))
            elif m := SMP.search(line):
                cur.append(dict(k='smp', tex=m[2] or m[1]))


def verdict(ev, i):
    r = ev[i]
    names = {r['src'], r.get('host', r['src'])}
    nxt, read = 'untouched for the rest of the frame', 'not seen read'
    again = False
    for e in ev[i + 1:]:
        if e['k'] == 'clr' and e['tgt'] in names and nxt.startswith('untouched'):
            nxt = 'cleared whole' if e['whole'] else 'cleared partly'
        elif e['k'] == 'tgt' and e['set'] & names and e['draws'] and nxt.startswith('untouched'):
            nxt = 'drawn into'
        elif e['k'] == 'smp' and e['tex'] == r['dst'] and not again:
            read = 'read'
        elif e['k'] == 'res' and e['dst'] == r['dst'] and (e['level'], e['slice'], e['at']) == (r['level'], r['slice'], r['at']):
            again = True
    if read != 'read' and any(e['k'] == 'smp' and e['tex'] == r['dst'] for e in ev[:i]):
        read = 'read before it (not known after)'
    return nxt, read


def main():
    p = argparse.ArgumentParser()
    p.add_argument('log')
    p.add_argument('--frames', action='store_true')
    p.add_argument('-n', type=int, default=30)
    a = p.parse_args()
    fs = list(frames(a.log))
    if not fs:
        raise SystemExit('no traced frame: run with --banjo_renut_diag_resolve_trace=true')
    total, px = Counter(), defaultdict(float)
    for f, ev in enumerate(fs):
        n = 0
        for i, e in enumerate(ev):
            if e['k'] != 'res':
                continue
            n += 1
            x0, y0, x1, y1 = e['rect']
            w, h = (x1 - x0, y1 - y0) if x1 > x0 else (e['w'], e['h'])
            whole = (w, h) == (e['w'], e['h']) and e['at'] == (0, 0) and not e['level'] and not e['slice']
            nxt, read = verdict(ev, i)
            key = (e['kind'], f"{w}x{h}", f"of {e['w']}x{e['h']}", f"fmt {e['fmt']}", f"bias {e['bias']}", f"samples {e['ms']}",
                   'whole' if whole else 'part', nxt, read)
            total[key] += 1
            px[key] += w * h
            if a.frames:
                print(f, i, e['src'], '->', e['dst'], *key, sep=' | ')
        print(f'frame {f}: {n} resolves, {sum(e["k"] == "clr" for e in ev)} clears, {sum(e["k"] == "tgt" for e in ev)} target changes')
    print(f'\na frame (mean of {len(fs)}): count, Mpixel, what')
    for key, c in sorted(total.items(), key=lambda x: -px[x[0]])[:a.n]:
        print(f'{c / len(fs):6.2f} {px[key] / len(fs) / 1e6:7.3f}  ' + ' | '.join(key))


if __name__ == '__main__':
    main()
