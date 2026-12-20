"""Summarize paired console reports. Use --start/--end on report timestamps for a fixed view."""
import argparse
import re
from statistics import mean, median

half = (r"([\d.]+) fps, render thread ([\d.]+) ms a frame, GPU ([\d.]+) ms a frame "
        r"\((\d+) s\)")
report = re.compile(r"^\[\S+ (\d\d:\d\d:\d\d).*\[renut A/B\].*\(target (\d+)\): on "
                    + half + "; off " + half)
umbra = re.compile(r"\[me3-umbra\] factor (\d+): (\d+) prepass meshes excluded, (\d+) boxes skipped, "
                   r"(\d+) reads forced visible \((\d+) frames, (\d+) A/B on\)")


ring = re.compile(r"^\[\S+ (\d\d:\d\d:\d\d).*?\[me3-ring\] (\d+) short draws, (\d+) control draws, (\d+) other items")
selective = re.compile(r"^\[\S+ (\d\d:\d\d:\d\d).*?\[me3-select\] (\d+) selective, (\d+) control, "
                       r"(\d+) audits, (\d+) filtered chunks, (\d+) guest marks, (\d+) misses, fallback (\d+)")
snapshot = re.compile(r"verify: (\d+) draws checked, (\d+) differ")
pc_checks = {
    'flush': re.compile(r'\[verify\] flush-mode flow: .*?(\d+) had to switch'),
    'codegen': re.compile(r'\[verify\] generated-code self-checks .*?(\d+) differences'),
    'store cards': re.compile(r'verify: (\d+) changed under clean cards'),
    'texture cards': re.compile(r'verify: (\d+) textures changed under clean cards'),
}


def sweep(args):
    """Targets 195 and 203 rotate one off gate while holding the others on."""
    targets = ((193, 194, 191, 189, 190) if args.target == 195 else
               (193, 194, 191, 189, 190, 196, 201, 202))
    with open(args.log, encoding="utf-8", errors="replace") as stream:
        lines = stream.readlines()
    # Interlocked init precedes the renderer stamp by three lines in B46.
    stamps = [i for i, line in enumerate(lines) if '[me2-deko]' in line and 'built ' in line]
    if not stamps:
        raise SystemExit("Missing renderer stamp")
    start = stamps[-1]
    earliest = max(start - 8, stamps[-2] + 1 if len(stamps) > 1 else 0)
    session = ''.join(lines[earliest:])
    startup_markers = ['[enh] interlocked loops: one pair of exclusives',
                       "capture pool: the two threads' batch lists in separate lines"]
    if args.target == 203:
        startup_markers.extend(('[me3-copy] TU6 render copy locals enabled',
                                '[me3-delta] fold40 active',
                                '[me3-delta] multiload active on 40 lines'))
    for marker in startup_markers:
        if marker not in session:
            raise SystemExit(f"Missing startup marker: {marker}")
    pairs = {t: [] for t in targets}
    activity = []
    pending = None
    expected = 193
    for line in lines[start:]:
        if s := re.search(r'\[me3-sweep\] next target (\d+), (on|off) first', line):
            expected = int(s[1])
        if r := ring.search(line):
            if args.start <= r[1] <= args.end:
                activity.append(tuple(map(int, r.groups()[1:3])))
        if u := umbra.search(line):
            pending = tuple(map(int, u.groups()))
        if not (m := report.match(line)):
            continue
        counters, pending = pending, None
        target = int(m[2])
        if target != expected:
            raise SystemExit(f"Unexpected target {target} at {m[1]}, expected {expected}")
        expected = None
        if not args.start <= m[1] <= args.end:
            continue
        row = tuple(map(float, m.groups()[2:]))
        if row[3] != 5 or row[7] != 5 or min(row[0], row[4]) <= 0:
            continue
        if target not in pairs or not counters or min(counters) <= 0 or counters[5] >= counters[4]:
            raise SystemExit(f"Check sweep config or Umbra activity at {m[1]}")
        pairs[target].append(row)
    if not activity or not all(sum(c) for c in zip(*activity)):
        raise SystemExit("Missing short or control draws in sweep window")
    for target, rows in pairs.items():
        if not rows:
            raise SystemExit(f"No complete sweep pairs for {target}")
        summarize(target, rows)


worker = re.compile(
    r"\[me3-raster\] worker submitted (\d+) busy (\d+) completed (\d+) expired (\d+) prepare (\d+) us draw (\d+) us "
    r"ready (\d+)/(\d+) hidden (\d+); sync (\d+) views (\d+) us ready (\d+)/(\d+) hidden (\d+); rejected (\d+) cut views (\d+)")
audit = re.compile(
    r"\[me3-raster-audit\] matched (\d+) issues: CPU hidden GPU zero (\d+) nonzero (\d+); CPU visible GPU zero (\d+) nonzero (\d+)")
schedule = re.compile(
    r"\[me3-raster-start\] early (\d+) invalid (\d+) unused (\d+) early ready (\d+)/(\d+) hidden (\d+) "
    r"normal ready (\d+)/(\d+) hidden (\d+) LOD checks before (\d+)/(\d+) views after (\d+)/(\d+) views")


def schedule_summary(target, rows):
    if not rows:
        if target != 197:
            raise SystemExit("No raster scheduling reports in the last session and window.")
        return
    valid, invalid, unused, er, et, eh, nr, nt, nh, before, bv, after, av = map(sum, zip(*rows))
    print(f"Early views {valid} valid, {invalid} invalid, {unused} unused.")
    for label, ready, tests, hidden in (('Early', er, et, eh), ('Normal', nr, nt, nh)):
        if tests:
            print(f"{label} worker ready {ready}/{tests} ({ready/tests:.1%}), hidden {hidden} ({hidden/tests:.1%})")
    for label, checks, views in (('Before bounds', before, bv), ('After bounds', after, av)):
        if views:
            print(f"{label} {checks/views:.1f} LOD checks/view ({views} views)")
    if target == 199 and not (valid and et and nt):
        raise SystemExit("Need tests with both worker start times.")
    if target == 200 and not (bv and av):
        raise SystemExit("Need views with both LOD orders.")


def raster_summary(rows, comparisons, target=197):
    if not rows:
        raise SystemExit("No worker reports in this window")
    sent, busy, done, expired, _, _, ready, tests, hidden, sync, _, sr, st, sh, stale, cuts = map(sum, zip(*rows))
    if target == 197 and (not sent or not sync or not tests or not st):
        raise SystemExit("Need worker and synchronous views with Umbra tests")
    if not tests:
        raise SystemExit("Missing worker tests")
    def us(value, weight):
        count = sum(r[weight] for r in rows)
        return f"{sum(r[value]*r[weight] for r in rows)/count:.0f}" if count else "unknown"
    print(f"Worker {sent} submissions, {busy} busy, {done} complete, {expired} expired, "
          f"prepare {us(4,0)} us, draw {us(5,2)} us, ready {ready}/{tests} ({ready/tests:.1%}), {hidden} hidden")
    if st:
        print(f"Synchronous {sync} views, {us(10,9)} us, ready {sr}/{st} ({sr/st:.1%}), {sh} hidden")
    print(f"Combined {stale} rejected, {cuts} cut views")
    if not comparisons:
        raise SystemExit("No matched GPU issues in the last session. Keep answer mode off.")
    audit_summary(comparisons)


def audit_summary(comparisons):
    total, hh, hv, vh, vv = map(sum, zip(*comparisons))
    if total != hh+hv+vh+vv:
        raise SystemExit("Inconsistent GPU audit counts")
    print(f"Whole last session, {total} matched issues. CPU hidden GPU zero {hh}, nonzero {hv}. "
          f"CPU visible GPU zero {vh}, nonzero {vv}.")
    if hv or not hh:
        print("Keep answer mode off. Hidden predictions lack confirmation or disagree with the GPU.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log")
    parser.add_argument("--target", type=int, default=184)
    parser.add_argument("--verify-pc", action="store_true", help="Check B45 target 192 with exhaustive verification")
    parser.add_argument("--start", default="00:00:00")
    parser.add_argument("--end", default="23:59:59")
    args = parser.parse_args()
    if args.verify_pc and args.target != 192:
        parser.error("--verify-pc requires --target 192")
    if args.target in (195, 203):
        return sweep(args)
    marker = {184: "[me3-delta] compare8 active", 185: "[me3-peak] six-channel DSP entered with NEON enabled",
              186: "[me3-light] head prefetch active",
              204: "[me3-stack] TU6 stack vector addressing enabled",
              196: "[me3-copy] TU6 render copy locals enabled",
              197: "[me3-raster] worker enabled", 198: "[me3-occlusion] on: mode 2",
              199: "[me3-raster] worker enabled", 201: "[me3-delta] multiload active"}.get(args.target)
    borders = []
    border = re.compile(r"\[me3-raster-border\] interior zero (\d+) nonzero (\d+) ring zero (\d+) nonzero (\d+)")
    jobs, comparisons, starts = [], [], []
    pairs = []
    counters = []
    ring_counts = []
    selection = []
    failures, checked = set(), set()
    rebuilt = 0
    pending = None
    active = False
    with open(args.log, encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "[me2-deko]" in line and "built " in line:
                pairs.clear()
                jobs.clear()
                comparisons.clear()
                borders.clear()
                starts.clear()
                counters.clear()
                ring_counts.clear()
                selection.clear()
                failures.clear()
                checked.clear()
                rebuilt = 0
                pending = None
                active = False
            if args.target in (197, 199, 200, 201):
                if match := border.search(line):
                    borders.append(tuple(map(int, match.groups())))
                if (start := schedule.search(line)) and args.start <= line[12:20] <= args.end:
                    starts.append(tuple(map(int, start.groups())))
                if (w := worker.search(line)) and args.start <= line[12:20] <= args.end:
                    jobs.append(tuple(map(int, w.groups())))
                if match := audit.search(line):
                    comparisons.append(tuple(map(int, match.groups())))
            if args.target == 192:
                # Fallback lasts until exit. A later window cannot be accepted
                # after an earlier failure in this session.
                if '[me3-select] fallback:' in line or 'Device snapshot delta: the rebuilt device differs' in line:
                    failures.add('fallback')
                if v := snapshot.search(line):
                    if int(v[2]):
                        failures.add('reconstruction')
                    rebuilt += int(v[1])
                if s := selective.search(line):
                    fast, control, audits, filtered, guest, misses, failed = map(int, s.groups()[1:])
                    if misses or failed or filtered > fast * 41:
                        failures.add('miss or invalid mask')
                    if args.verify_pc and (audits < fast or not snapshot.search(line)):
                        failures.add('incomplete verification')
                    if args.start <= s[1] <= args.end:
                        selection.append((fast, control, audits, filtered, guest))
                if args.verify_pc:
                    for label, pattern in pc_checks.items():
                        if value := pattern.search(line):
                            checked.add(label)
                            if int(value[1]):
                                failures.add(label)
            if args.target == 191 and (r := ring.search(line)) and args.start <= r[1] <= args.end:
                # Consumer reports use a separate clock. Confirm activity over
                # the selected window, without assigning counts to an FPS pair.
                ring_counts.append(tuple(map(int, r.groups()[1:])))
            if args.target in (189, 190) and (u := umbra.search(line)):
                pending = tuple(map(int, u.groups()))
            if marker and marker in line:
                active = True
            if marker and not active:
                continue
            m = report.match(line)
            if not m:
                continue
            current, pending = pending, None
            if int(m[2]) != args.target or not args.start <= m[1] <= args.end:
                continue
            row = tuple(map(float, m.groups()[2:]))
            if min(row[0], row[3], row[4], row[7]) > 0:
                pairs.append(row)
                if args.target in (189, 190):
                    counters.append(current)
    if marker and not active:
        raise SystemExit(f"Missing {marker} in last session. Check config before interpreting results.")
    if args.target == 192:
        if failures:
            raise SystemExit("B45 failed: " + ', '.join(sorted(failures)))
        if not selection or not all(map(sum, zip(*selection))):
            raise SystemExit("Missing B45 activity. Need both paths, audits, filtered chunks and guest marks.")
        fast, control, audits, filtered, guest = map(sum, zip(*selection))
        print(f"B45: {fast} selective, {control} control, {audits} audits, {guest} guest marks, "
              f"{filtered/(41*fast):.2%} of chunks filtered before audit cost")
        if args.verify_pc:
            if not rebuilt or checked != set(pc_checks) or not pairs:
                raise SystemExit("Missing PC verification counters or A/B pairs.")
            print(f"PC verification: {rebuilt} reconstructed draws checked, no reported differences or fallback.")
            return
        if rebuilt or audits >= fast:
            raise SystemExit("Exhaustive verification enabled. Do not interpret timings as performance results.")
    if not pairs:
        raise SystemExit("No complete pairs in last session for this target and time range.")
    if args.target == 191:
        if not ring_counts or not all(sum(x) for x in list(zip(*ring_counts))[:2]):
            raise SystemExit("Missing short or control draws for target 191 in this window.")
        short, control, other = map(sum, zip(*ring_counts))
        print(f"Queue activity: {short} short, {control} control, {other} other items")
    if counters:
        if None in counters:
            raise SystemExit("Missing B42 counters for a paired report.")
        factors, cuts, boxes, reads, frames, on_frames = zip(*counters)
        if args.target == 189:
            if len(set(factors)) != 1 or not sum(cuts) or sum(boxes) or sum(reads):
                raise SystemExit("No isolated prepass effect. Check the scene and both overrides.")
        elif any(factors) or sum(cuts) or not sum(boxes) or not sum(reads):
            raise SystemExit("No isolated box skip with visible reads. Check the scene and both overrides.")
        print(f"Factor {factors[0]}, {sum(cuts)} exclusions, {sum(boxes)} skipped boxes, "
              f"{sum(reads)} forced-visible reads, {sum(on_frames)}/{sum(frames)} frames on")
    summarize(args.target, pairs)
    if args.target == 201 and comparisons:
        audit_summary(comparisons)
    if borders:
        iz, iv, rz, rv = map(sum, zip(*borders))
        print(f"Whole last session, one pixel interior GPU zero {iz}, nonzero {iv}. "
              f"Extra tile GPU zero {rz}, nonzero {rv}.")
    if args.target in (197, 199, 200):
        schedule_summary(args.target, starts)
    if args.target in (197, 199) or (args.target == 200 and jobs):
        raster_summary(jobs, comparisons, args.target)


def summarize(target, pairs):
    print(f"Target {target}, {len(pairs)} paired reports, equal weight per report")
    for i, label in enumerate(("FPS", "Renut ms", "GPU ms")):
        on, off = zip(*((r[i], r[i+4]) for r in pairs))
        delta = [a-b for a, b in zip(on, off)]
        center = median(delta)
        mad = median(abs(d-center) for d in delta)
        print(f"{label}: on {mean(on):.3f}, off {mean(off):.3f}, "
              f"on-off mean {mean(delta):+.3f}, median {center:+.3f}, MAD {mad:.3f}")


if __name__ == "__main__":
    main()
