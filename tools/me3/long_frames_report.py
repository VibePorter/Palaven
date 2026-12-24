#!/usr/bin/env python3
"""Reads rex_long_frames.log (switch_profile_long_frame_ms, 2026-12-24) and says what each long frame waited for.

  python3 tools/me3/long_frames_report.py <rex_long_frames.log> --elf out/deployments/<sha256 of the NRO>/me3.elf

The ELF must be the one of the NRO that wrote the log, or every name is wrong. Run it in WSL or with devkitPro installed.
--all prints every followed thread (default: game, UE3 render, our render thread), --only N one frame.

Per thread:
  ran       CPU time in the frame, measured by the system.
  waited    share of the samples inside a system call, times the frame's length. An estimate.
  no core   the rest: ready, but not running (another thread had the core), or before the sampling began. An estimate.
  common    functions on the stack in at least a third of the thread's samples, innermost first, with the ms they span.
"""
import argparse
import bisect
import collections
import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
from switch_profile_report import demangle, load_symbols  # noqa: E402

MAIN = (('X82BEC130', 'game'), ('X824DFBB8', 'UE3 render'), ('renut render', 'our render'))
HEAD = re.compile(r'^== long frame (\d+) \| ([\d.]+) ms \| over at (.*?) \| after frame (\d+) \| usual ([\d.]+) ms \| '
                  r'sampled from ([\d.]+) ms \| (\d+) samples \| (\d+) not kept')
THREAD = re.compile(r'^-- thread "(.*)" \| ran ([\d.]+|-) ms \| (\d+) samples \| (\d+)% in the kernel \| priority (\S+) '
                    r'core (-?\d+) mask (\S+)')
STACK = re.compile(r'^   (\d+) (\d+)-(\d+) ([0-9a-f ]+)$')


def parse(path):
    records, gaps = [], []
    for line in open(path, encoding='utf-8', errors='replace'):
        line = line.rstrip('\n')
        if m := HEAD.match(line):
            records.append({'n': int(m[1]), 'ms': float(m[2]), 'when': m[3], 'frame': int(m[4]), 'usual': float(m[5]),
                            'from': float(m[6]), 'skipped': int(m[8]), 'notes': '', 'threads': []})
        elif line.startswith('== gap'):
            gaps.append(line.strip('= '))
        elif not records:
            continue
        elif m := THREAD.match(line):
            records[-1]['threads'].append({'name': m[1], 'ran': None if m[2] == '-' else float(m[2]), 'n': int(m[3]),
                                           'kernel': int(m[4]) / 100, 'place': f'{m[5]} core {m[6]} mask {m[7]}',
                                           'stacks': []})
        elif (m := STACK.match(line)) and records[-1]['threads']:
            records[-1]['threads'][-1]['stacks'].append((int(m[1]), int(m[2]), int(m[3]), [int(x, 16) for x in m[4].split()]))
        elif line.startswith('   ') and not records[-1]['threads']:
            records[-1]['notes'] += line.strip() + ' '
    return records, gaps


class Names:
    def __init__(self, elf):
        self.addrs, self.names = load_symbols(elf) if elf else ([], [])
        self.nice = demangle(self.names) if elf else {}

    def __call__(self, address, is_return):
        if not self.addrs:
            return f'+{address:x}'
        i = bisect.bisect_right(self.addrs, address - (4 if is_return else 0)) - 1
        if i < 0:
            return f'+{address:x}'
        name = self.nice.get(self.names[i], self.names[i])
        name = re.sub(r'\(anonymous namespace\)::', '', name).replace('__imp__', '')
        return re.sub(r'\(.*', '', name)[:70] or f'+{address:x}'


def common(thread, names, ms_per_sample):
    """function -> [samples, sum of depths, first ms, last ms]; a function counts once per stack."""
    out = collections.defaultdict(lambda: [0, 0, 1 << 30, 0])
    for n, first, last, stack in thread['stacks']:
        seen = set()
        for depth, address in enumerate(stack):
            f = names(address, depth > 0)
            if f in seen:
                continue
            seen.add(f)
            e = out[f]
            e[0] += n
            e[1] += n * depth
            e[2] = min(e[2], first)
            e[3] = max(e[3], last)
    return {f: (e[0] * ms_per_sample, e[0], e[1] / e[0], e[2], e[3]) for f, e in out.items()}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log')
    ap.add_argument('--elf')
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--only', type=int)
    ap.add_argument('--top', type=int, default=25, help='lines of the summary')
    a = ap.parse_args()
    records, gaps = parse(a.log)
    if not records:
        sys.exit('no long frames in this file')
    names = Names(a.elf)
    if not a.elf:
        print('no --elf: addresses instead of names\n')
    total = collections.defaultdict(lambda: collections.defaultdict(list))  # thread -> function -> [(ms, record)]
    share = collections.defaultdict(lambda: [0.0, 0.0, 0.0])
    for r in records:
        show = a.only in (None, r['n'])
        if show:
            print(f"== {r['n']}: {r['ms']:.0f} ms at {r['when']} (usual {r['usual']:.0f}), frame {r['frame']}"
                  + (f", {r['skipped']} more not kept before it" if r['skipped'] else ''))
            if r['notes']:
                print('   ' + r['notes'].strip())
        for t in r['threads']:
            role = next((role for key, role in MAIN if t['name'].startswith(key)), None)
            if t['ran'] is None or not (role or a.all):
                continue
            waited = t['kernel'] * r['ms']
            other = max(0.0, r['ms'] - t['ran'] - waited)
            per_sample = (r['ms'] - r['from']) / max(1, t['n'])
            table = common(t, names, per_sample)
            if role:
                for k, v in enumerate((t['ran'], waited, other)):
                    share[role][k] += v
                for f, e in table.items():
                    total[role][f].append((e[0], r['n']))
            if not show:
                continue
            print(f"   {role or t['name']}: ran {t['ran']:.0f}, waited ~{waited:.0f}, no core ~{other:.0f} ms  ({t['place']})")
            wide = sorted((e[2], f, e) for f, e in table.items() if e[1] * 3 >= t['n'])
            for _, f, e in wide[:6]:
                print(f'      {e[0]:6.0f} ms  {e[3]:4d}-{e[4]:<4d}  {f}')
        if show:
            print()
    if a.only is not None:
        return
    print(f"==== all {len(records)} long frames, {sum(r['ms'] for r in records):.0f} ms, "
          f"{sum(r['skipped'] for r in records)} more not kept")
    for g in gaps:
        print('   ' + g)
    for _, role in MAIN:
        if role not in share:
            continue
        ran, waited, other = share[role]
        print(f'\n-- {role}: ran {ran:.0f}, waited ~{waited:.0f}, no core ~{other:.0f} ms')
        print('   ms on the stack | in how many long frames >= 10 ms | function')
        # Everything on every stack (the thread's own loop) says nothing: left out from 95 % of the samples on.
        whole = sum(r['ms'] - r['from'] for r in records)
        rows = [(sum(ms for ms, _ in v), sum(ms >= 10 for ms, _ in v), f) for f, v in total[role].items()]
        rows = sorted((x for x in rows if x[0] < 0.95 * whole), reverse=True)
        for ms, count, f in rows[:a.top]:
            print(f'   {ms:8.0f} | {count:3d} | {f}')


if __name__ == '__main__':
    main()
