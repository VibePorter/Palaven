"""Offline B55 memory predictor experiment. Never writes game rules or edits captures."""
import argparse
import csv
import hashlib
import re
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import trace_replay as tr

GEN = tr.ROOT / 'me3-nx/out/trace55/gen'


def fingerprint(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def verify_sources(sites):
    manifest = {s: h for h, s in (line.split() for line in
                (GEN.parent / 'trees.sha256').read_text().splitlines() if line.strip())}
    files = {f'sa2_recomp.{part}.cpp' for part, *_ in tr.B55_PAIRS}
    files.update(name for name, _ in sites.values() if re.fullmatch(r'sa2_recomp\.\d+\.cpp', name))
    for name in sorted(files):
        if manifest.get('gen/' + name) != fingerprint(GEN / name):
            tr.fail(f'B55 archive mismatch for {name}')


def run(exe, trace, request, show=False):
    cmd = ['wsl.exe', '-d', 'Ubuntu-24.04', '--exec', tr.wsl_path(exe),
           tr.wsl_path(trace), '--serve', '--memory', '200', '--jobs', '1']
    if show:
        cmd.append('--trail-show')
    result = subprocess.run(cmd, input=request.encode(), capture_output=True)
    err = result.stderr.decode(errors='replace')
    lines = result.stdout.decode().splitlines()
    if result.returncode or not lines or lines[-1] != 'done' or 'failed' in lines:
        tr.fail(f'replay failed for {trace.name}: {err[-600:]}')
    return lines[:-1], [s.strip() for s in err.splitlines() if 'trail of thread' in s]


def fixed_rules(sites, train_counts):
    by_line = {site: sid for sid, site in sites.items()}
    if len(by_line) != len(sites):
        tr.fail('ambiguous site mapping')
    rules = {'none': ()}
    waits = set()
    for i, (part, src, dst, offset, label) in enumerate(tr.B55_PAIRS):
        path = f'sa2_recomp.{part}.cpp'
        producer, consumer = by_line.get((path, src)), by_line.get((path, dst))
        if not consumer or not any(c[i][1] for c in train_counts):
            continue
        waits.add(consumer)
        tag = label.split()[0]
        rules['trail_' + tag] = (f'{consumer} trail',)
        if producer and any(c[i][2] for c in train_counts):
            for suffix in ('', 'f'):
                rules['direct_' + tag + suffix] = (f'{producer} lines {offset}{suffix}',)
    if not waits:
        tr.fail('no B55 target consumers on the training render thread')
    for prefix in ('direct', 'trail'):
        group = tuple(r[0] for k, r in rules.items() if k.startswith(prefix) and not k.endswith('f'))
        if len(group) > 1:
            rules[prefix + '_group'] = group
    return rules, waits


def mine(exe, trains, waits, out, sites):
    ask = out / 'consumers.txt'
    ask.write_text(''.join(f'{i}\n' for i in sorted(waits)), encoding='ascii')
    ranked = {}
    for trace in trains:
        dest = out / (trace.stem + '_mine.txt')
        run(exe, trace, f'set none\nmine|{tr.wsl_path(ask)}|{tr.wsl_path(dest)}\n')
        for line in dest.read_text().splitlines():
            target, source, kind, delta, share, lead = line.split()
            sid = int(source)
            if int(target) not in waits or sid not in sites or kind not in ('v', 'a'):
                tr.fail('unexpected mining result')
            name, number = sites[sid]
            if not re.fullmatch(r'sa2_recomp\.\d+\.cpp', name):
                continue
            source_lines = (GEN / name).read_bytes().splitlines()
            if not 1 <= number <= len(source_lines):
                tr.fail('invalid earlier hint line')
            statement = source_lines[number-1]
            if b'REX_LOAD_' not in statement:
                continue
            if kind == 'v' and not re.search(rb'REX_LOAD_(D_)?U32\(', statement):
                continue
            op = 'lines' if kind == 'v' else 'ahead'
            key = int(target), sid, op, int(delta)
            ranked[key] = ranked.get(key, 0) + int(share) * min(int(lead), 160)
    # Keep two distinct early hints per consumer. They still need a TU6 placement check.
    rules = {}
    for target in sorted(waits):
        seen = set()
        for key in sorted(ranked, key=lambda k: (-ranked[k], k)):
            dst, sid, op, delta = key
            if dst != target or (sid, op, delta >> 5) in seen:
                continue
            seen.add((sid, op, delta >> 5))
            rules[f'early_{dst}_{len(seen)}'] = (f'{sid} {op} {delta}',)
            if len(seen) == 2:
                break
    return rules


def score(exe, trace, rules, render, show=False):
    text = ''.join(f'set {name}\n' + ''.join(line+'\n' for line in lines)
                   for name, lines in rules.items())
    lines, helper = run(exe, trace, text + 'go\n', show)
    scores = {}
    for line in lines:
        name, total, traffic, *threads = line.split()
        parts = [list(map(int, t.split(':'))) for t in threads]
        hits = [t for t in parts if t[0] == render]
        if len(hits) != 1 or len(hits[0]) != 5:
            tr.fail(f'{trace.name}: missing render score (reference omits threads at or below 1%)')
        scores[name] = (*hits[0][1:], int(total), int(traffic.split(':')[1]))
    if list(scores) != list(rules) or len(lines) != len(rules):
        tr.fail('incomplete replay results')
    return scores, helper


def choose(training):
    # Minimize worst-scene normalized render cycles. Retain baseline on ties
    # or if any training scene regresses in aggregate cycles.
    def key(name):
        return max(s[name][0] / s['none'][0] for s in training)
    return min((name for name in training[0]
                if all(s[name][4] <= s['none'][4] for s in training)), key=key)


def experiment(exe, traces, counts, sites, render, out):
    trains, judge = traces[:-1], traces[-1]
    rules, waits = fixed_rules(sites, [counts[p] for p in trains])
    rules.update(mine(exe, trains, waits, out, sites))
    with (out / 'candidates.tsv').open('w', newline='') as f:
        w = csv.writer(f, delimiter='\t')
        w.writerow(['set', 'site_rule', 'source', 'line'])
        for name, group in rules.items():
            for rule in group:
                w.writerow([name, rule, *sites[int(rule.split()[0])]])
    with (out / 'scores.tsv').open('w', newline='') as f:
        w = csv.writer(f, delimiter='\t')
        w.writerow(['split', 'trace', 'set', 'render_cycles', 'wait', 'prefetch_wait',
                    'prefetches', 'all_cycles', 'fetched', 'render_change_pct'])
        def evaluate(trace, candidates, split):
            # The reference helper cost report omits the set name. Isolate
            # each trail to attribute its busy cycles to the correct rule.
            plain = {k:v for k,v in candidates.items() if not k.startswith('trail_')}
            scores, _ = score(exe, trace, plain, render)
            for name in candidates.keys() - plain.keys():
                extra, helper = score(exe, trace, {name:candidates[name]}, render, True)
                scores.update(extra)
                (out / f'{trace.stem}_{name}_helper.txt').write_text('\n'.join(helper))
            scores = {k:scores[k] for k in candidates}
            for name, values in scores.items():
                change = 100 * (values[0] / scores['none'][0] - 1)
                w.writerow([split, trace.name, name, *values, f'{change:.5f}'])
                print(f'{trace.name} {name} {change:+.3f}% modeled render cycles')
            return scores
        training = [evaluate(t, rules, 'train') for t in trains]
        winner = choose(training)
        (out / 'selection.txt').write_text(winner + '\n')
        print('Frozen training choice:', winner)
        evaluate(judge, {'none': (), winner: rules[winner]}, 'holdout')
    return winner


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('session', type=Path)
    parser.add_argument('output', type=Path, help='new offline results directory')
    parser.add_argument('--render-thread', type=int, help='trace thread ID matching the RenderingThread handle')
    args = parser.parse_args()
    session, out = args.session.resolve(), args.output.resolve()
    if out == session or session in out.parents or out.exists():
        tr.fail('choose a new output directory outside the session')
    sites, threads = tr.load_metadata(session)
    verify_sources(sites)
    render, = tr.render_ids(threads, args.render_thread)
    counts = {}
    traces, *_ = tr.validate_traces(session, sites, threads, True, pair_counts=counts, render_thread=render)
    if len(traces) < 2:
        tr.fail('need separate training and held-out captures')
    hashes = [fingerprint(p) for p in traces]
    if len(set(hashes)) != len(traces):
        tr.fail('duplicate captures cannot serve as separate scenes')
    out.mkdir(parents=True)
    (out / 'inputs.sha256').write_text(''.join(f'{h}  {p.name}\n' for h,p in zip(hashes,traces)))
    exe, _ = tr.ensure_replay(out, None, True)
    experiment(exe, traces, counts, sites, render, out)


if __name__ == '__main__':
    main()
