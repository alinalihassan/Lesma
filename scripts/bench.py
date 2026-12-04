#!/usr/bin/env python3
"""Record and compare Lesma benchmark baselines.

  scripts/bench.py record --label <name> [--runs 3]   # writes benchmark/baselines/<n>-<label>.json
  scripts/bench.py compare [A.json [B.json]]           # default: the two most recent baselines
  scripts/bench.py list
  scripts/bench.py ab OLD/lesma NEW/lesma [--rounds 4]  # interleaved A/B, robust to machine drift

`record` runs, from the Bench preset build (`cmake --preset Bench && cmake --build --preset Bench`):
  * the wall-clock suite (`benchmark suite lesma`: `lesma run -O3` on every success test) --runs
    times, keeping the per-test and total medians, and
  * the Google Benchmark micro-benchmarks with --runs repetitions (median and stddev).

Wall-clock numbers are only comparable on the same machine; each baseline records the machine,
LLVM version and git commit. `compare` flags a change only when it exceeds both the relative
threshold and the run-to-run spread observed in the two baselines.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import platform
import re
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BASELINES = REPO / "benchmark" / "baselines"
SCHEMA = 1


def run(cmd: list[str], **kw) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=REPO, check=False, text=True, capture_output=True, **kw)


def git(*args: str) -> str:
    return run(["git", *args]).stdout.strip()


def machine_info() -> dict:
    cpu = platform.processor() or platform.machine()
    if sys.platform == "darwin":
        brand = run(["sysctl", "-n", "machdep.cpu.brand_string"]).stdout.strip()
        cpu = brand or cpu
    return {"cpu": cpu, "cores": os.cpu_count(), "os": f"{platform.system()} {platform.release()}"}


def llvm_version(bench_dir: Path) -> str | None:
    cache = bench_dir / "CMakeCache.txt"
    if not cache.exists():
        return None
    m = re.search(r"^LLVM_DIR:PATH=(.*)$", cache.read_text(), re.MULTILINE)
    if not m:
        return None
    ver_file = Path(m.group(1)) / "LLVMConfigVersion.cmake"
    if not ver_file.exists():
        return None
    v = re.search(r'set\(PACKAGE_VERSION "([^"]+)"\)', ver_file.read_text())
    return v.group(1) if v else None


def spread(values: list[float]) -> dict:
    return {
        "median": round(statistics.median(values), 3),
        "min": round(min(values), 3),
        "max": round(max(values), 3),
    }


def record(args: argparse.Namespace) -> int:
    bench_dir = (REPO / args.bench_dir).resolve()
    bench, lesma = bench_dir / "benchmark", bench_dir / "lesma"
    for exe in (bench, lesma):
        if not exe.exists():
            print(f"error: {exe} not found; build it with: cmake --preset Bench && "
                  "cmake --build --preset Bench", file=sys.stderr)
            return 1

    # Capture tree state before running: edits made while recording don't affect the binaries.
    dirty = bool(git("status", "--porcelain", "--untracked-files=no"))
    commit = git("rev-parse", "--short", "HEAD")
    totals: list[float] = []
    per_test: dict[str, list[float]] = {}
    with tempfile.TemporaryDirectory() as tmp:
        for i in range(args.runs):
            out = Path(tmp) / f"suite{i}.json"
            print(f"suite run {i + 1}/{args.runs} ...", flush=True)
            res = run([str(bench), "suite", str(lesma), "--json-out", str(out)])
            if res.returncode != 0 or not out.exists():
                print(res.stdout[-2000:], res.stderr[-2000:], file=sys.stderr)
                return 1
            data = json.loads(out.read_text())
            if data["aggregate"].get("failures"):
                print(f"error: {data['aggregate']['failures']} suite programs failed; "
                      "fix them before recording a baseline", file=sys.stderr)
                return 1
            totals.append(data["aggregate"]["total_wall_milliseconds"])
            for row in data["tests"]:
                if row.get("milliseconds") is not None:
                    per_test.setdefault(row["file"], []).append(row["milliseconds"])

        print("micro-benchmarks ...", flush=True)
        micro_out = Path(tmp) / "micro.json"
        res = run([str(bench), f"--benchmark_repetitions={args.runs}",
                   "--benchmark_report_aggregates_only=true", "--benchmark_format=json",
                   f"--benchmark_out={micro_out}"])
        if res.returncode != 0 or not micro_out.exists():
            print(res.stdout[-2000:], res.stderr[-2000:], file=sys.stderr)
            return 1
        micro: dict[str, dict] = {}
        for b in json.loads(micro_out.read_text())["benchmarks"]:
            agg = b.get("aggregate_name")
            if agg not in ("median", "stddev"):
                continue
            scale = {"ns": 1, "us": 1e3, "ms": 1e6, "s": 1e9}[b["time_unit"]]
            micro.setdefault(b["run_name"], {})[f"{agg}_ns"] = round(b["real_time"] * scale, 1)

    baseline = {
        "schema": SCHEMA,
        "label": args.label,
        "note": args.note,
        "created": dt.datetime.now(dt.timezone.utc).isoformat(timespec="seconds"),
        "git": {"commit": commit,
                "branch": git("rev-parse", "--abbrev-ref", "HEAD"), "dirty": dirty},
        "machine": machine_info(),
        "llvm": llvm_version(bench_dir),
        "runs": args.runs,
        "suite": {
            "total_ms": spread(totals),
            "tests_median_ms": {k: round(statistics.median(v), 3) for k, v in sorted(per_test.items())},
        },
        "micro": micro,
    }

    BASELINES.mkdir(parents=True, exist_ok=True)
    seq = 1 + max((int(p.name.split("-", 1)[0]) for p in BASELINES.glob("[0-9]*-*.json")), default=0)
    slug = re.sub(r"[^a-z0-9]+", "-", args.label.lower()).strip("-")
    path = BASELINES / f"{seq:03d}-{slug}.json"
    path.write_text(json.dumps(baseline, indent=2) + "\n")
    print(f"wrote {path.relative_to(REPO)}  (suite median {baseline['suite']['total_ms']['median']:.0f} ms"
          f"{', DIRTY tree' if dirty else ''})")
    return 0


def baseline_files() -> list[Path]:
    return sorted(BASELINES.glob("[0-9]*-*.json"))


def pct(new: float, old: float) -> float:
    return (new - old) / old * 100.0 if old else 0.0


def compare(args: argparse.Namespace) -> int:
    files = [Path(f) for f in args.files] or baseline_files()[-2:]
    if len(files) != 2:
        print("error: need two baselines (record more, or pass two files)", file=sys.stderr)
        return 1
    a, b = (json.loads(f.read_text()) for f in files)
    print(f"A: {files[0].name}  [{a['git']['commit']}{'*' if a['git']['dirty'] else ''}] {a['label']}")
    print(f"B: {files[1].name}  [{b['git']['commit']}{'*' if b['git']['dirty'] else ''}] {b['label']}")
    if a["machine"] != b["machine"] or a.get("llvm") != b.get("llvm"):
        print("warning: different machine or LLVM version; wall-clock deltas are not comparable")

    ta, tb = a["suite"]["total_ms"], b["suite"]["total_ms"]
    noise = max((ta["max"] - ta["min"]) / ta["median"], (tb["max"] - tb["min"]) / tb["median"]) * 100
    d = pct(tb["median"], ta["median"])
    verdict = "within noise" if abs(d) <= max(args.threshold, noise) else (
        "REGRESSION" if d > 0 else "improvement")
    print(f"\nsuite total (median of {a['runs']}/{b['runs']} runs): "
          f"{ta['median']:.0f} ms -> {tb['median']:.0f} ms  ({d:+.1f}%, run spread {noise:.1f}%)"
          f"  {verdict}")

    print("\nmicro-benchmarks (median):")
    for name in sorted(set(a["micro"]) | set(b["micro"])):
        ma, mb = a["micro"].get(name), b["micro"].get(name)
        if not ma or not mb:
            print(f"  {name:32s} only in {'B' if mb else 'A'}")
            continue
        dm = pct(mb["median_ns"], ma["median_ns"])
        sd = max(ma.get("stddev_ns", 0) / ma["median_ns"], mb.get("stddev_ns", 0) / mb["median_ns"]) * 100
        flag = "" if abs(dm) <= max(args.threshold, 2 * sd) else ("  <-- slower" if dm > 0 else "  <-- faster")
        print(f"  {name:32s} {ma['median_ns'] / 1e6:10.3f} ms -> {mb['median_ns'] / 1e6:10.3f} ms "
              f"({dm:+6.1f}%){flag}")

    rows = []
    for test, va in a["suite"]["tests_median_ms"].items():
        vb = b["suite"]["tests_median_ms"].get(test)
        if vb is None:
            continue
        if abs(vb - va) >= args.min_ms and abs(pct(vb, va)) >= args.threshold:
            rows.append((pct(vb, va), va, vb, test))
    rows.sort(reverse=True)
    print(f"\nper-test changes >= {args.threshold:g}% and >= {args.min_ms:g} ms: {len(rows)}")
    for d, va, vb, test in rows[: args.top] + ([] if len(rows) <= args.top else rows[-args.top:]):
        print(f"  {d:+6.1f}%  {va:8.1f} -> {vb:8.1f} ms  {test}")
    return 0


def suite_total(bench: Path, lesma: Path, out: Path) -> float | None:
    res = run([str(bench), "suite", str(lesma), "--json-out", str(out)])
    if res.returncode != 0 or not out.exists():
        print(res.stdout[-2000:], res.stderr[-2000:], file=sys.stderr)
        return None
    data = json.loads(out.read_text())
    if data["aggregate"].get("failures"):
        print(f"error: {data['aggregate']['failures']} suite programs failed with {lesma}",
              file=sys.stderr)
        return None
    return data["aggregate"]["total_wall_milliseconds"]


def ab(args: argparse.Namespace) -> int:
    """Interleaved A/B of two lesma binaries: machine drift hits both sides equally."""
    bench = (REPO / args.bench_dir / "benchmark").resolve()
    a, b = Path(args.a).resolve(), Path(args.b).resolve()
    for exe in (bench, a, b):
        if not exe.exists():
            print(f"error: {exe} not found", file=sys.stderr)
            return 1
    totals: dict[str, list[float]] = {"A": [], "B": []}
    with tempfile.TemporaryDirectory() as tmp:
        for r in range(args.rounds):
            order = [("A", a), ("B", b)] if r % 2 == 0 else [("B", b), ("A", a)]
            for side, exe in order:
                print(f"round {r + 1}/{args.rounds}: {side} ...", flush=True)
                t = suite_total(bench, exe, Path(tmp) / f"{side}{r}.json")
                if t is None:
                    return 1
                totals[side].append(t)
    ma, mb = statistics.median(totals["A"]), statistics.median(totals["B"])
    print(f"\nA {a}\n  runs: {', '.join(f'{t:.0f}' for t in totals['A'])} ms  median {ma:.0f} ms")
    print(f"B {b}\n  runs: {', '.join(f'{t:.0f}' for t in totals['B'])} ms  median {mb:.0f} ms")
    paired = [pct(tb, ta) for ta, tb in zip(totals["A"], totals["B"])]
    print(f"\nB vs A: {pct(mb, ma):+.1f}% (median); per-round: "
          f"{', '.join(f'{d:+.1f}%' for d in paired)}")
    consistent = all(d > 0 for d in paired) or all(d < 0 for d in paired)
    print("direction consistent across rounds" if consistent else
          "direction flips between rounds: difference is within noise")
    return 0


def list_baselines(_: argparse.Namespace) -> int:
    for f in baseline_files():
        d = json.loads(f.read_text())
        print(f"{f.name:40s} {d['git']['commit']}{'*' if d['git']['dirty'] else ' '} "
              f"{d['suite']['total_ms']['median']:8.0f} ms  {d['created']}  {d.get('note') or ''}")
    return 0


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("record", help="run benchmarks and write a baseline")
    r.add_argument("--label", required=True, help="short name of the change being measured")
    r.add_argument("--note", default="", help="free-form note stored with the baseline")
    r.add_argument("--runs", type=int, default=3, help="suite passes / micro repetitions (default 3)")
    r.add_argument("--bench-dir", default="build/Bench", help="Bench preset build directory")
    r.set_defaults(func=record)
    c = sub.add_parser("compare", help="compare two baselines (default: the two most recent)")
    c.add_argument("files", nargs="*")
    c.add_argument("--threshold", type=float, default=5.0, help="relative change to report, in %%")
    c.add_argument("--min-ms", type=float, default=3.0, help="ignore per-test changes below this")
    c.add_argument("--top", type=int, default=8, help="per-test rows to show at each end")
    c.set_defaults(func=compare)
    sub.add_parser("list", help="list recorded baselines").set_defaults(func=list_baselines)
    x = sub.add_parser("ab", help="interleaved A/B of two lesma binaries (robust to drift)")
    x.add_argument("a", help="baseline lesma binary (e.g. from a worktree of the old commit)")
    x.add_argument("b", help="candidate lesma binary")
    x.add_argument("--rounds", type=int, default=4, help="A/B pairs, order alternates (default 4)")
    x.add_argument("--bench-dir", default="build/Bench", help="build dir providing `benchmark`")
    x.set_defaults(func=ab)
    args = p.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
