"""Summarize one numbered B43 PC log. Exit 1 for misses, 2 for missing evidence."""
import re
import sys
from pathlib import Path

REPORT = re.compile(r'\[me3-watch\] (\d+) deltas, (\d+) marks \((\d+) guest\), (\d+) chunks/delta checked, (\d+) changed unmarked')
UMBRA = re.compile(r'\[me3-umbra\] factor 20: (\d+) prepass meshes excluded, (\d+) boxes skipped, (\d+) reads forced visible \((\d+) frames')


def report(text):
    rows = [tuple(map(int, row)) for row in REPORT.findall(text)]
    deltas = sum(d for d, *_ in rows)
    checked = sum(d*c for d, _, _, c, _ in rows)
    marks = sum(row[1] for row in rows)
    guest = sum(row[2] for row in rows)
    misses = sum(row[4] for row in rows)
    offsets = sorted(set(re.findall(r'\[me3-watch\] unmarked delta \d+ device \+([0-9A-F]+)', text)))
    print(f'{len(rows)} intervals, {deltas} deltas, {marks}/{checked} marked chunks ({guest} guest), {misses} changed unmarked')
    if checked and deltas:
        print(f'{marks/deltas:.3f} marked chunks per delta, {100*(checked-marks)/checked:.2f}% potentially skippable')
        dense = [(d,m,c) for d,m,_,c,_ in rows if d >= 500000]
        if dense:
            print(f'{len(dense)} reports with at least 500k deltas: '
                  f'{100*sum(m for _,m,_ in dense)/sum(d*c for d,_,c in dense):.2f}% marked')
    if offsets:
        print('Unmarked device offsets:', *offsets)
    checks = {
        'flush': r'\[verify\] flush-mode flow: .*?(\d+) had to switch',
        'generated': r'\[verify\] generated-code self-checks .*?(\d+) differences',
        'cards': r'verify: (\d+) changed under clean cards',
        'textures': r'verify: (\d+) textures changed under clean cards',
    }
    missing, failures = [], []
    for label, pattern in checks.items():
        counts = re.findall(pattern, text)
        if not counts:
            missing.append(label)
        elif any(map(int, counts)):
            failures.append(label)
    if misses or '[me3-watch] unmarked' in text:
        failures.append('watch')
    if not guest or not deltas or any(not (g <= m <= d*c and c in (41, 77)) for d,m,g,c,_ in rows):
        missing.append('active guest tracking')
    umbra = UMBRA.findall(text)
    if umbra:
        cuts, boxes, reads, frames = (sum(map(int, col)) for col in zip(*umbra))
        print(f'{frames} frames: {cuts} exclusions, {boxes} skipped boxes, {reads} visible reads')
        if boxes != reads:
            print('Review box/read difference; boundaries can split a batch.')
    for i, label in enumerate(('prepass', 'boxes', 'readback')):
        if not any(int(row[i]) for row in umbra):
            missing.append(label)
    if missing:
        print('Inconclusive:', ', '.join(missing))
    if failures:
        print('Failed:', ', '.join(failures))
        return 1
    if missing:
        return 2
    print('No misses in reported intervals. Visual correctness still requires gameplay review.')
    return 0


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit('Usage: python tools/me3/watch_report.py out/pc/logs/me3_NNN.log')
    sys.exit(report(Path(sys.argv[1]).read_text(encoding='utf-8', errors='replace')))
