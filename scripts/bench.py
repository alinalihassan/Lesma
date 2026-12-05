#!/usr/bin/env python3
"""Record and compare Lesma benchmark baselines.

  scripts/bench.py record --label <name> [--runs 3]   # writes benchmark/baselines/<n>-<label>.json
  scripts/bench.py compare [A.json [B.json]]           # default: the two most recent baselines
  scripts/bench.py list
  scripts/bench.py ab OLD/lesma NEW/lesma [--rounds 4] [--what suite|programs|both]  # interleaved A/B

`record` runs, from the Bench preset build (`cmake --preset Bench && cmake --build --preset Bench`):
  * the wall-clock suite (`benchmark suite lesma`: `lesma run --release` on every success test) --runs
    times with the object cache disabled (`suite`: cold compiles), keeping per-test and total
    medians, then --runs more times against a primed cache (`suite_warm`: unchanged programs),
  * the runtime programs in benchmark/programs (`programs`: `lesma run --release`, primed cache, so
    the time is mostly execution), and
  * the Google Benchmark micro-benchmarks with --runs repetitions (median and stddev).
`--home DIR` runs lesma with HOME=DIR. Builds read their own checkout's stdlib; builds from
before that change read ~/.lesma/stdlib, so this measures one against DIR/.lesma/stdlib.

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
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BASELINES = REPO / "benchmark" / "baselines"
SCHEMA = 1


def run(cmd: list[str], env: dict[str, str] | None = None, **kw) -> subprocess.CompletedProcess:
    full_env = None if env is None else {**os.environ, **env}
    return subprocess.run(cmd, cwd=REPO, check=False, text=True, capture_output=True, env=full_env,
                          **kw)


PROGRAMS = REPO / "benchmark" / "programs"
PROGRAM_TIMEOUT_S = 30


def lesma_env(args: argparse.Namespace, **extra: str) -> dict[str, str]:
    env = dict(extra)
    if getattr(args, "home", None):
        env["HOME"] = str(Path(args.home).resolve())
    return env


def has_profiles(lesma: Path) -> bool:
    """Builds from before `--release` took -O levels instead (-O3 / -O0)."""
    return "--release" in run([str(lesma), "run", "--help"]).stdout


def profile_args(lesma: Path, profile: str) -> list[str]:
    """`lesma run` flags for a build profile."""
    if has_profiles(lesma):
        return ["--release"] if profile == "release" else []
    return ["-O3"] if profile == "release" else ["-O0"]


def suite_args(lesma: Path, profile: str) -> list[str]:
    return ["--profile", profile] + ([] if has_profiles(lesma) else ["--legacy-opt-flags"])


def run_suite(bench: Path, lesma: Path, runs: int, env: dict[str, str], tmp: str,
              tag: str, root: Path = REPO) -> tuple[list[float], dict[str, list[float]]] | None:
    totals: list[float] = []
    per_test: dict[str, list[float]] = {}
    for i in range(runs):
        out = Path(tmp) / f"{tag}{i}.json"
        print(f"{tag} suite run {i + 1}/{runs} ...", flush=True)
        res = run([str(bench), "suite", str(lesma), "--repo-root", str(root),
                   *suite_args(lesma, "release"), "--json-out", str(out)], env=env)
        if res.returncode != 0 or not out.exists():
            print(res.stdout[-2000:], res.stderr[-2000:], file=sys.stderr)
            return None
        data = json.loads(out.read_text())
        if data["aggregate"].get("failures"):
            print(f"error: {data['aggregate']['failures']} suite programs failed; "
                  "fix them before recording a baseline", file=sys.stderr)
            return None
        totals.append(data["aggregate"]["total_wall_milliseconds"])
        for row in data["tests"]:
            if row.get("milliseconds") is not None:
                per_test.setdefault(row["file"], []).append(row["milliseconds"])
    return totals, per_test


def run_programs(lesma: Path, runs: int, env: dict[str, str]) -> dict[str, dict] | None:
    results: dict[str, dict] = {}
    for prog in sorted(PROGRAMS.glob("*.les")):
        times: list[float] = []
        failure = None
        for i in range(runs + 1):  # first run primes the object cache and is not counted
            start = time.perf_counter()
            try:
                res = run([str(lesma), "run", *profile_args(lesma, "release"), str(prog)], env=env,
                          timeout=PROGRAM_TIMEOUT_S)
            except subprocess.TimeoutExpired:
                failure = f"timeout after {PROGRAM_TIMEOUT_S}s"
                break
            elapsed = (time.perf_counter() - start) * 1000.0
            if res.returncode != 0:
                failure = f"exit {res.returncode}"
                break
            if i > 0:
                times.append(elapsed)
        if failure is not None:
            # Recorded rather than fatal: an older build may not survive every program.
            results[prog.name] = {"error": failure}
            print(f"  {prog.name:20s} FAILED ({failure})", flush=True)
            continue
        results[prog.name] = spread(times)
        print(f"  {prog.name:20s} {results[prog.name]['median']:9.1f} ms", flush=True)
    return results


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
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(args.repo_root).resolve() if args.repo_root else REPO
        cold = run_suite(bench, lesma, args.runs, lesma_env(args, LESMA_NO_CACHE="1"), tmp, "cold",
                         root)
        if cold is None:
            return 1
        totals, per_test = cold
        warm_env = lesma_env(args, LESMA_CACHE_DIR=str(Path(tmp) / "cache"))
        warm = run_suite(bench, lesma, args.runs + 1, warm_env, tmp, "warm", root)
        if warm is None:
            return 1
        warm_totals = warm[0][1:]  # the first pass populated the cache
        print("runtime programs ...", flush=True)
        programs = run_programs(lesma, args.runs, warm_env)
        if programs is None:
            return 1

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
        "suite_warm": {"total_ms": spread(warm_totals)},
        "programs": programs,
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
    llvm_a, llvm_b = a.get("llvm"), b.get("llvm")
    if a["machine"] != b["machine"] or (llvm_a and llvm_b and llvm_a != llvm_b):
        print("warning: different machine or LLVM version; wall-clock deltas are not comparable")

    ta, tb = a["suite"]["total_ms"], b["suite"]["total_ms"]
    noise = max((ta["max"] - ta["min"]) / ta["median"], (tb["max"] - tb["min"]) / tb["median"]) * 100
    d = pct(tb["median"], ta["median"])
    verdict = "within noise" if abs(d) <= max(args.threshold, noise) else (
        "REGRESSION" if d > 0 else "improvement")
    print(f"\nsuite total (median of {a['runs']}/{b['runs']} runs): "
          f"{ta['median']:.0f} ms -> {tb['median']:.0f} ms  ({d:+.1f}%, run spread {noise:.1f}%)"
          f"  {verdict}")

    ca, cb = a["suite"]["tests_median_ms"], b["suite"]["tests_median_ms"]
    common = sorted(set(ca) & set(cb))
    if len(common) != len(ca) or len(common) != len(cb):
        sa, sb = sum(ca[t] for t in common), sum(cb[t] for t in common)
        print(f"suite over the {len(common)} tests both ran (sum of per-test medians): "
              f"{sa:.0f} ms -> {sb:.0f} ms ({pct(sb, sa):+.1f}%, {sa / sb:.1f}x)")
    wa, wb = a.get("suite_warm"), b.get("suite_warm")
    if wa and wb:
        print(f"suite total, warm object cache: {wa['total_ms']['median']:.0f} ms -> "
              f"{wb['total_ms']['median']:.0f} ms ({pct(wb['total_ms']['median'], wa['total_ms']['median']):+.1f}%)")
    pa, pb = a.get("programs") or {}, b.get("programs") or {}
    if pa or pb:
        print("\nruntime programs (median wall ms):")
        for name in sorted(set(pa) | set(pb)):
            va, vb = pa.get(name), pb.get(name)
            if not va or not vb:
                print(f"  {name:32s} only in {'B' if vb else 'A'}")
                continue
            if "error" in va or "error" in vb:
                fmt_side = lambda v: v.get("error") or f"{v['median']:.1f} ms"  # noqa: E731
                print(f"  {name:32s} {fmt_side(va):>13s} -> {fmt_side(vb)}")
                continue
            print(f"  {name:32s} {va['median']:10.1f} ms -> {vb['median']:10.1f} ms "
                  f"({pct(vb['median'], va['median']):+6.1f}%, {va['median'] / vb['median']:.1f}x)")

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


def suite_total(bench: Path, lesma: Path, out: Path, env: dict[str, str],
                profile: str = "release") -> float | None:
    res = run([str(bench), "suite", str(lesma), *suite_args(lesma, profile), "--json-out",
               str(out)], env=env)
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
    # Run both binaries from fresh copies side by side under build/: on macOS an executable's
    # location changes its launch cost (one in /tmp started ~2 ms slower here, per run), and a new
    # file pays a one-time check on its first launches. Then launch each a few times untimed.
    staging = REPO / "build" / "ab-staging"
    shutil.rmtree(staging, ignore_errors=True)
    for side, exe in (("A", a), ("B", b)):
        (staging / side).mkdir(parents=True)
        shutil.copy2(exe, staging / side / exe.name)
        # The stdlib's objects ship beside the compiler (builds since they did).
        if (exe.parent / "stdlib-objects").is_dir():
            shutil.copytree(exe.parent / "stdlib-objects", staging / side / "stdlib-objects")
    a, b = staging / "A" / a.name, staging / "B" / b.name
    for exe in (a, b):
        for _ in range(5):
            subprocess.run([str(exe), "--version"], stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, check=False)
    if args.what in ("programs", "both"):
        if ab_programs(a, b, args) != 0:
            return 1
        if args.what == "programs":
            return 0
    totals: dict[str, list[float]] = {"A": [], "B": []}
    with tempfile.TemporaryDirectory() as tmp:
        for r in range(args.rounds):
            order = [("A", a), ("B", b)] if r % 2 == 0 else [("B", b), ("A", a)]
            for side, exe in order:
                print(f"round {r + 1}/{args.rounds}: {side} ...", flush=True)
                env = {"LESMA_NO_CACHE": "1", **side_env(args, side)}
                home = args.home_a if side == "A" else args.home_b
                if home:
                    env["HOME"] = str(Path(home).resolve())
                t = suite_total(bench, exe, Path(tmp) / f"{side}{r}.json", env, args.profile)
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


def side_env(args: argparse.Namespace, side: str) -> dict[str, str]:
    pairs = args.env_a if side == "A" else args.env_b
    return dict(p.split("=", 1) for p in pairs)


def ab_programs(a: Path, b: Path, args: argparse.Namespace) -> int:
    """Interleaved run time of benchmark/programs (`lesma run`, each side with its own
    primed object cache, so the time is mostly the program's execution)."""
    progs = sorted(PROGRAMS.glob("*.les"))
    times: dict[str, dict[str, list[float]]] = {"A": {}, "B": {}}
    with tempfile.TemporaryDirectory() as tmp:
        envs = {}
        for side, exe in (("A", a), ("B", b)):
            env = {"LESMA_CACHE_DIR": str(Path(tmp) / side), **side_env(args, side)}
            home = args.home_a if side == "A" else args.home_b
            if home:
                env["HOME"] = str(Path(home).resolve())
            envs[side] = env
            for prog in progs:  # prime the cache
                run([str(exe), "run", *profile_args(exe, args.profile), str(prog)], env=env,
                    timeout=PROGRAM_TIMEOUT_S)
        for r in range(args.rounds):
            order = [("A", a), ("B", b)] if r % 2 == 0 else [("B", b), ("A", a)]
            print(f"programs round {r + 1}/{args.rounds} ...", flush=True)
            for prog in progs:
                for side, exe in order:
                    start = time.perf_counter()
                    res = run([str(exe), "run", *profile_args(exe, args.profile), str(prog)],
                              env=envs[side],
                              timeout=PROGRAM_TIMEOUT_S)
                    elapsed = (time.perf_counter() - start) * 1000.0
                    if res.returncode != 0:
                        print(f"error: {prog.name} exited {res.returncode} with {exe}",
                              file=sys.stderr)
                        return 1
                    times[side].setdefault(prog.name, []).append(elapsed)
    print(f"\nruntime programs, {args.profile}, median wall ms (A -> B):")
    sum_a = sum_b = 0.0
    for prog in progs:
        ta, tb = times["A"][prog.name], times["B"][prog.name]
        ma, mb = statistics.median(ta), statistics.median(tb)
        sum_a, sum_b = sum_a + ma, sum_b + mb
        paired = [pct(y, x) for x, y in zip(ta, tb)]
        same = all(d > 0 for d in paired) or all(d < 0 for d in paired)
        print(f"  {prog.name:16s} {ma:9.1f} -> {mb:9.1f} ({pct(mb, ma):+6.1f}%)"
              f"{'' if same else '  (noise: direction flips)'}")
    print(f"  {'total':16s} {sum_a:9.1f} -> {sum_b:9.1f} ({pct(sum_b, sum_a):+6.1f}%)\n")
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
    r.add_argument("--home", help="run lesma with HOME=DIR (older builds read DIR/.lesma/stdlib)")
    r.add_argument("--repo-root", help="checkout whose tests/lesma/success the suite runs "
                   "(default: this one), e.g. an older worktree")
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
    x.add_argument("--profile", default="release", choices=("release", "debug"),
                   help="build profile for `lesma run` (default release; debug is the default dev "
                        "loop, where the compiler's own work is a larger share than LLVM's)")
    x.add_argument("--what", default="suite", choices=("suite", "programs", "both"),
                   help="compile-time suite (default), run time of benchmark/programs, or both")
    x.add_argument("--env-a", action="append", default=[], metavar="KEY=VALUE",
                   help="extra environment for A (repeatable); with --env-b, A/B one binary "
                        "under two settings")
    x.add_argument("--env-b", action="append", default=[], metavar="KEY=VALUE",
                   help="extra environment for B (repeatable)")
    x.add_argument("--home-a", help="HOME for A (its own ~/.lesma/stdlib)")
    x.add_argument("--home-b", help="HOME for B")
    x.set_defaults(func=ab)
    args = p.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
