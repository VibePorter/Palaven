"""Compare B56 timed heap reports and nearby audio events in the last console session."""
import argparse
import datetime as dt
from pathlib import Path
import re
from statistics import median

MARKER = re.compile(r'\[heap744\] report=(\d+) every=(-?\d+) (walk|break)_ms=(\d+\.\d+)')
MEMORY = re.compile(r'\[t(\d+)\] Memory: (process|heap|GPU:|host:)')


def parse(text):
    lines = text.splitlines()
    stamps = [i for i, line in enumerate(lines) if '[me2-deko]' in line and 'built ' in line]
    if not stamps:
        raise ValueError('missing build stamp')
    rows, audio, pending = [], [], []
    for line in lines[stamps[-1]:]:
        try:
            now = dt.datetime.fromisoformat(line[1:24])
        except ValueError:
            continue
        if '[audio] dropout:' in line:
            audio.append(now)
        m = MEMORY.search(line)
        if not m:
            continue
        thread, tag = m.groups()
        if tag != ('process', 'heap', 'GPU:', 'host:')[len(pending)]:
            raise ValueError(f'incomplete or out-of-order memory report at {now}')
        if pending and thread != pending[0][0]:
            raise ValueError('report thread changed')
        pending.append((thread, now, line))
        if tag != 'host:':
            continue
        _, t, heap = pending[1]
        match = MARKER.search(heap)
        if not match or 'break unavailable' in heap:
            raise ValueError(f'missing timing or invalid break at {t}')
        number, every = map(int, match.groups()[:2])
        if number != len(rows) + 1 or (rows and every != rows[0]['every']):
            raise ValueError(f'unexpected report number or cadence at {t}')
        mode = 'walk' if every > 0 and (number - 1) % every == 0 else 'break'
        if match[3] != mode or (' pieces)' in heap) != (mode == 'walk'):
            raise ValueError(f'wrong heap path at report {number}')
        rows.append(dict(number=number, every=every, mode=mode, time=t, ms=float(match[4]),
                         gap=(t - pending[0][1]).total_seconds() * 1000))
        pending.clear()
    if not rows or pending:
        raise ValueError('no complete series in last session')
    for row in rows:
        stop = row['time'] + dt.timedelta(milliseconds=150)
        row['events'] = sum(row['time'] <= stamp <= stop for stamp in audio) if stop <= now else None
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    rows = parse(parser.parse_args().log.read_text(errors='replace'))
    print('every =', rows[0]['every'])
    for r in rows:
        print(r['time'].time(), r['number'], r['mode'], r['ms'], 'ms, dropout ends', r['events'])
    for mode in ('walk', 'break'):
        group = [r for r in rows if r['mode'] == mode]
        if not group:
            print(mode, 'no measurements')
            continue
        values = [r['ms'] for r in group]
        events = [r['events'] for r in group if r['events'] is not None]
        print(mode, len(group), 'min/median/max ms', min(values), median(values), max(values),
              'median process-to-heap gap ms', median(r['gap'] for r in group),
              'reports with dropout ends within 150 ms', sum(v > 0 for v in events), '/', len(events))


if __name__ == '__main__':
    main()
