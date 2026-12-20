#!/usr/bin/env python3
"""Validate and run a no-rule replay of a miss-census session.

Usage: python -I trace_replay.py SESSION_DIR [--replay miss_replay.exe]
       python -I trace_replay.py SESSION_DIR --build [--gen GEN --raw RAW]

SESSION_DIR contains miss_trace_N.bin, miss_trace_sites.txt, and
miss_trace_threads.tsv (header: thread guest_id name). Trace records use the
reference 12-byte Access layout: little-endian ea, value, packed what.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
REFERENCE = ROOT / "work" / "references" / "renut_nx_ultimate_base_latest"
RECORD = struct.Struct("<III")


def fail(message: str) -> "NoReturn":
    raise SystemExit(f"trace_replay: {message}")


def load_metadata(session: Path):
    sites_path = session / "miss_trace_sites.txt"
    threads_path = session / "miss_trace_threads.tsv"
    for path in (sites_path, threads_path):
        if not path.is_file():
            fail(f"missing {path.name} in {session}")
    sites = {}
    for n, line in enumerate(sites_path.read_text(encoding="utf-8-sig").splitlines(), 1):
        if not line.strip():
            continue
        m = re.fullmatch(r"\s*(\d+)\s+(\S+)\s+(\d+)\s*", line)
        if not m:
            fail(f"{sites_path.name}:{n}: expected 'id path line'")
        site_id = int(m[1])
        if not 1 <= site_id < (1 << 20):
            fail(f"{sites_path.name}:{n}: site ID out of 20-bit range")
        if site_id in sites:
            fail(f"{sites_path.name}:{n}: duplicate site ID {site_id}")
        sites[site_id] = (m[2], int(m[3]))
    rows = threads_path.read_text(encoding="utf-8-sig").splitlines()
    if not rows or rows[0].split("\t") != ["thread", "guest_id", "name"]:
        fail(f"{threads_path.name}: expected TSV header 'thread<TAB>guest_id<TAB>name'")
    threads = {}
    for n, line in enumerate(rows[1:], 2):
        if not line.strip():
            continue
        fields = line.split("\t", 2)
        if len(fields) != 3:
            fail(f"{threads_path.name}:{n}: expected three TSV columns")
        try:
            tid, guest_id = int(fields[0]), int(fields[1], 0)
        except ValueError:
            fail(f"{threads_path.name}:{n}: thread and guest_id must be integers")
        if not 1 <= tid <= 255 or tid in threads:
            fail(f"{threads_path.name}:{n}: thread must be unique and in 1..255")
        threads[tid] = (guest_id, fields[2])
    if not sites:
        fail("site map is empty")
    return sites, threads


# B55 only. work/re_tools/trace55_sites.py verified these lines with the
# reference parser and both archived source trees. Never reuse after codegen.
B55_PAIRS = (
    (47, 12580, 12583, 224, "82A0D17C -> 82A0D180"),
    (298, 11928, 11932, 232, "82A118C4 -> 82A118CC"),
    (105, 10654, 10656, 44, "829226B8 -> 829226BC"),
    (154, 10785, 10797, 232, "829D55A0 -> 829D55B8"),
)


def render_ids(threads, selected=None):
    ids = {tid for tid, (_, name) in threads.items() if name.startswith("X824DFBB8 ")}
    if selected is not None:
        if selected not in ids:
            fail("selected trace thread is not an X824DFBB8 thread")
        return {selected}
    if len(ids) != 1:
        fail(f"render candidates {sorted(ids)}: use --render-thread ID matching the RenderingThread handle in the PC log")
    return ids


def validate_traces(session: Path, sites, threads, b55=False, *, pair_counts=None, render_thread=None):
    traces = sorted((p for p in session.glob("miss_trace_*.bin") if re.fullmatch(r"miss_trace_\d+", p.stem)),
                    key=lambda p: int(p.stem.rsplit("_", 1)[1]))
    if not traces:
        fail(f"no miss_trace_N.bin files found in {session}")
    seen_threads, count, max_site = set(), 0, 0
    render = render_ids(threads, render_thread) if b55 else set()
    by_line = {site: sid for sid, site in sites.items()}
    pairs = {}
    for index, (part, producer, consumer, _, _) in enumerate(B55_PAIRS):
        for line in (producer, consumer):
            sid = by_line.get((f"sa2_recomp.{part}.cpp", line))
            if sid:
                pairs[sid] = (index, line == producer)
    for path in traces:
        size = path.stat().st_size
        if b55 and size != 18432 * 2048 * RECORD.size:
            fail(f"{path.name}: incomplete B55 capture ({size} bytes)")
        pending = {}
        counts = [[0, 0, 0] for _ in B55_PAIRS]
        if size == 0 or size % RECORD.size:
            fail(f"{path.name}: size {size} is not a non-empty multiple of 12")
        with path.open("rb") as f:
            while True:
                blob = f.read(RECORD.size * 65536)
                if not blob:
                    break
                for ea, value, what in struct.iter_unpack("<III", blob):
                    site_id, kind, tid = what & 0xFFFFF, (what >> 20) & 0xF, what >> 24
                    if kind > 2 or (kind and value) or (kind == 2 and ea & 127):
                        fail(f"{path.name}: record {count} has invalid access kind, value or prefetch alignment")
                    if site_id not in sites:
                        fail(f"{path.name}: record {count} refers to unmapped site {site_id}")
                    if not 1 <= tid <= 255:
                        fail(f"{path.name}: record {count} has invalid thread ID {tid}")
                    if b55 and tid in render and site_id in pairs and kind == 0:
                        index, producer = pairs[site_id]
                        key = tid, index
                        if producer:
                            counts[index][0] += 1
                            pending[key] = (value + B55_PAIRS[index][3]) & 0xFFFFFFFF
                        else:
                            counts[index][1] += 1
                            counts[index][2] += pending.pop(key, None) == ea
                    seen_threads.add(tid)
                    max_site = max(max_site, site_id)
                    count += 1
        if b55:
            if pair_counts is not None:
                pair_counts[path] = counts
            print(f"{path.name} X824DFBB8 trace thread {next(iter(render))}, most recent unpaired producer on the same thread")
            for pair, (loads, uses, matches) in zip(B55_PAIRS, counts):
                print(f"  {pair[-1]}  producers={loads} consumers={uses} pointer+offset matches={matches}")
    unmapped = sorted(seen_threads - threads.keys())
    if unmapped:
        fail("trace thread IDs missing from miss_trace_threads.tsv: " + ", ".join(map(str, unmapped)))
    return traces, count, seen_threads, max_site


def wsl_path(path: Path) -> str:
    # Construct the standard DrvFs mount directly. WSL's redirected output is
    # UTF-16 in Windows PowerShell, and its wslpath mishandles argv in that host.
    win = str(path.resolve())
    match = re.match(r"^([A-Za-z]):[\\/](.*)$", win)
    if not match:
        fail(f"cannot map non-drive path into WSL: {win}")
    return "/mnt/" + match[1].lower() + "/" + match[2].replace("\\", "/")


def ensure_replay(session: Path, replay: Path | None, build: bool) -> tuple[Path, bool]:
    if replay and replay.is_file():
        return replay.resolve(), False
    if not build:
        fail("provide --replay PATH or pass --build to compile the reference replay")
    source = REFERENCE / "tools" / "miss_replay.cpp"
    if not source.is_file():
        fail(f"read-only reference source not found: {source}")
    target = (session / "miss_replay").resolve()
    inc_a = wsl_path(REFERENCE / "app" / "src")
    inc_b = wsl_path(REFERENCE / "sdk" / "include")
    src = wsl_path(source)
    out = wsl_path(target)
    r = subprocess.run(["wsl.exe", "-d", "Ubuntu-24.04", "--exec", "g++",
                        "-std=c++23", "-O3", "-I" + inc_a, "-I" + inc_b, src, "-o", out])
    if r.returncode or not target.is_file():
        fail("reference replay compilation failed")
    return target, True


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session_dir", type=Path)
    ap.add_argument("--replay", type=Path, help="built reference-compatible miss_replay executable")
    ap.add_argument("--build", action="store_true", help="compile the read-only reference replay with WSL Ubuntu-24.04")
    ap.add_argument("--gen", type=Path, help="matching generated C++ tree (recorded for provenance; not edited)")
    ap.add_argument("--raw", type=Path, help="matching raw recompilation C++ tree (recorded for provenance; not edited)")
    ap.add_argument("--jobs", type=int, default=max(1, os.cpu_count() or 1))
    ap.add_argument("--b55", action="store_true", help="require full B55 traces and check the four TU6 render-thread pairs")
    ap.add_argument("--render-thread", type=int, help="B55 trace thread ID matching the RenderingThread handle")
    a = ap.parse_args(argv)
    session = a.session_dir.resolve()
    if not session.is_dir():
        fail(f"not a directory: {session}")
    for label, path in (("GEN", a.gen), ("RAW", a.raw)):
        if path is not None and not path.is_dir():
            fail(f"{label} directory does not exist: {path}")
    sites, threads = load_metadata(session)
    traces, records, seen_threads, max_site = validate_traces(session, sites, threads, a.b55, render_thread=a.render_thread)
    replay, replay_in_wsl = ensure_replay(session, a.replay, a.build)
    with tempfile.TemporaryDirectory(prefix="me3_trace_replay_") as d:
        sets = Path(d) / "sets.txt"
        sets.write_text("set none\n", encoding="ascii")
        command = [str(replay), *(str(p) for p in traces), "--sets", str(sets), "--jobs", str(max(1, a.jobs))]
        if replay_in_wsl:
            linux_command = " ".join(shlex.quote(wsl_path(Path(arg))) if arg.lower().endswith((".bin", ".txt")) or arg == str(replay) else shlex.quote(arg) for arg in command)
            result = subprocess.run(["wsl.exe", "-d", "Ubuntu-24.04", "--", "bash", "-lc", linux_command], capture_output=True)
            stdout = result.stdout.decode("utf-8", errors="replace")
            stderr = result.stderr.decode("utf-8", errors="replace")
        else:
            result = subprocess.run(command, capture_output=True, text=True)
            stdout, stderr = result.stdout, result.stderr
    if result.returncode:
        fail(f"replay exited {result.returncode}: {stderr[-1200:].strip()}")
    parsed = {}
    for line in stdout.splitlines():
        match = re.match(r"^none\s+(\d+)\s+fetched:(\d+)(.*)$", line)
        if not match:
            continue
        for item in re.finditer(r"\s(\d+):(\d+):(\d+):(\d+):(\d+)", match[3]):
            tid, cycles, waited, p_waited, p_count = map(int, item.groups())
            parsed[tid] = (cycles, waited, p_waited, p_count)
    if not parsed:
        fail("replay succeeded but emitted no parseable 'none' thread score")
    print(f"Validated {records:,} records across {len(traces)} trace(s); max site {max_site}; no-rule replay:")
    for tid, (cycles, waited, p_waited, p_count) in sorted(parsed.items(), key=lambda p: -p[1][0]):
        guest, name = threads.get(tid, (None, "(unmapped metadata)"))
        pct = waited * 100.0 / cycles if cycles else 0.0
        print(f"  trace thread {tid}: guest_id={guest} name={name!r} cycles={cycles:,} waited={waited:,} ({pct:.1f}%) prefetch_waited={p_waited:,} prefetches={p_count:,}")
    if a.gen or a.raw:
        print(f"Source trees: GEN={a.gen or '(not supplied)'} RAW={a.raw or '(not supplied)'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
