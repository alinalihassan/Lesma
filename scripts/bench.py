#!/usr/bin/env python3
"""Interleaved A/B of two Lesma compilers.

  scripts/bench.py OLD/lesma NEW/lesma [--rounds 4] [--what suite|programs|micro|all]

Nothing is stored: a change that may affect performance is measured against its base commit
(build both with `cmake --preset Bench && cmake --build --preset Bench`, the base in a worktree)
and the result goes in the pull request. Rounds alternate A and B, so machine drift hits both
sides equally; a difference counts only if every round moves the same way.

  * `suite` (default): the wall-clock suite (`benchmark suite lesma`: `lesma run` on every success
    test) with the object cache disabled, so mostly compile time.
  * `programs`: run time of benchmark/programs, each side with its own primed object cache.
  * `micro`: the Google Benchmark micro-benchmarks of each side's own `benchmark` executable
    (beside its `lesma`).
`--home-a/--home-b DIR` run a side with HOME=DIR: builds from before the stdlib was read from the
checkout read DIR/.lesma/stdlib.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


def run(cmd: list[str], env: dict[str, str] | None = None, **kw) -> subprocess.CompletedProcess:
    full_env = None if env is None else {**os.environ, **env}
    return subprocess.run(cmd, cwd=REPO, check=False, text=True, capture_output=True, env=full_env,
                          **kw)


PROGRAMS = REPO / "benchmark" / "programs"
PROGRAM_TIMEOUT_S = 30


def lesma_env(args: argparse.Namespace, side: str, **extra: str) -> dict[str, str]:
    """Environment for one side's lesma: `extra`, its --env-a/--env-b pairs and its --home."""
    suffix = f"_{side.lower()}"
    env = {**extra, **dict(p.split("=", 1) for p in getattr(args, "env" + suffix))}
    home = getattr(args, "home" + suffix)
    if home:
        env["HOME"] = str(Path(home).resolve())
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


def suite_times(bench: Path, lesma: Path, out: Path, env: dict[str, str], profile: str,
                root: Path) -> dict[str, float] | None:
    """One pass of the wall-clock suite: milliseconds per program that passed (a program that
    failed is left out); None (after reporting) if the suite itself did not run."""
    res = run([str(bench), "suite", str(lesma), "--repo-root", str(root),
               *suite_args(lesma, profile), "--json-out", str(out)], env=env)
    if not out.exists():
        print(res.stdout[-2000:], res.stderr[-2000:], file=sys.stderr)
        return None
    data = json.loads(out.read_text())
    return {t["file"]: t["milliseconds"] for t in data["tests"]
            if t.get("milliseconds") is not None and not t.get("unexpected")}


def timed_program(lesma: Path, prog: Path, profile: str,
                  env: dict[str, str]) -> tuple[float, int]:
    """Wall milliseconds and exit code of `lesma run prog` (raises TimeoutExpired)."""
    start = time.perf_counter()
    res = run([str(lesma), "run", *profile_args(lesma, profile), str(prog)], env=env,
              timeout=PROGRAM_TIMEOUT_S)
    return (time.perf_counter() - start) * 1000.0, res.returncode


def pct(new: float, old: float) -> float:
    return (new - old) / old * 100.0 if old else 0.0


def one_direction(deltas: list[float]) -> bool:
    """Whether every round moved the same way (otherwise the difference is noise)."""
    return all(d > 0 for d in deltas) or all(d < 0 for d in deltas)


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
    if args.what in ("micro", "all") and ab_micro(Path(args.a).resolve(), Path(args.b).resolve(),
                                                  args) != 0:
        return 1
    if args.what in ("programs", "all") and ab_programs(a, b, args) != 0:
        return 1
    if args.what in ("programs", "micro"):
        return 0
    passes: dict[str, list[dict[str, float]]] = {"A": [], "B": []}
    with tempfile.TemporaryDirectory() as tmp:
        for r in range(args.rounds):
            order = [("A", a), ("B", b)] if r % 2 == 0 else [("B", b), ("A", a)]
            for side, exe in order:
                print(f"round {r + 1}/{args.rounds}: {side} ...", flush=True)
                times = suite_times(bench, exe, Path(tmp) / f"{side}{r}.json",
                                    lesma_env(args, side, LESMA_NO_CACHE="1"), args.profile,
                                    Path(args.repo_root).resolve())
                if times is None:
                    return 1
                passes[side].append(times)
    # Only programs every run of both compilers passed are compared: a base that fails a test
    # (one written for a later fix) would otherwise make its total smaller.
    every = passes["A"] + passes["B"]
    common = set.intersection(*(set(t) for t in every))
    left_out = sorted(set.union(*(set(t) for t in every)) - common)
    if left_out:
        print(f"\nleft out ({len(left_out)}: failed in some run of A or B): {', '.join(left_out)}")
    totals = {side: [sum(t[f] for f in common) for t in runs] for side, runs in passes.items()}
    ma, mb = statistics.median(totals["A"]), statistics.median(totals["B"])
    print(f"\nA {a}\n  runs: {', '.join(f'{t:.0f}' for t in totals['A'])} ms  median {ma:.0f} ms")
    print(f"B {b}\n  runs: {', '.join(f'{t:.0f}' for t in totals['B'])} ms  median {mb:.0f} ms")
    paired = [pct(tb, ta) for ta, tb in zip(totals["A"], totals["B"])]
    print(f"\nB vs A: {pct(mb, ma):+.1f}% (median); per-round: "
          f"{', '.join(f'{d:+.1f}%' for d in paired)}")
    print("direction consistent across rounds" if one_direction(paired) else
          "direction flips between rounds: difference is within noise")
    return 0


def ab_programs(a: Path, b: Path, args: argparse.Namespace) -> int:
    """Interleaved run time of benchmark/programs (`lesma run`, each side with its own
    primed object cache, so the time is mostly the program's execution)."""
    progs = sorted(PROGRAMS.glob("*.les"))
    times: dict[str, dict[str, list[float]]] = {"A": {}, "B": {}}
    with tempfile.TemporaryDirectory() as tmp:
        envs = {}
        for side, exe in (("A", a), ("B", b)):
            envs[side] = lesma_env(args, side, LESMA_CACHE_DIR=str(Path(tmp) / side))
            for prog in progs:  # prime the cache
                timed_program(exe, prog, args.profile, envs[side])
        for r in range(args.rounds):
            order = [("A", a), ("B", b)] if r % 2 == 0 else [("B", b), ("A", a)]
            print(f"programs round {r + 1}/{args.rounds} ...", flush=True)
            for prog in progs:
                for side, exe in order:
                    elapsed, code = timed_program(exe, prog, args.profile, envs[side])
                    if code != 0:
                        print(f"error: {prog.name} exited {code} with {exe}", file=sys.stderr)
                        return 1
                    times[side].setdefault(prog.name, []).append(elapsed)
    print(f"\nruntime programs, {args.profile}, median wall ms (A -> B):")
    sum_a = sum_b = 0.0
    for prog in progs:
        ta, tb = times["A"][prog.name], times["B"][prog.name]
        ma, mb = statistics.median(ta), statistics.median(tb)
        sum_a, sum_b = sum_a + ma, sum_b + mb
        same = one_direction([pct(y, x) for x, y in zip(ta, tb)])
        print(f"  {prog.name:16s} {ma:9.1f} -> {mb:9.1f} ({pct(mb, ma):+6.1f}%)"
              f"{'' if same else '  (noise: direction flips)'}")
    print(f"  {'total':16s} {sum_a:9.1f} -> {sum_b:9.1f} ({pct(sum_b, sum_a):+6.1f}%)\n")
    return 0


def ab_micro(a: Path, b: Path, args: argparse.Namespace) -> int:
    """Interleaved Google Benchmark runs of each side's `benchmark` (median real time)."""
    exes = {"A": a.parent / "benchmark", "B": b.parent / "benchmark"}
    for exe in exes.values():
        if not exe.exists():
            print(f"error: {exe} not found (micro needs each side's Bench build)", file=sys.stderr)
            return 1
    times: dict[str, dict[str, list[float]]] = {"A": {}, "B": {}}
    with tempfile.TemporaryDirectory() as tmp:
        for r in range(args.rounds):
            print(f"micro round {r + 1}/{args.rounds} ...", flush=True)
            for side in ("AB" if r % 2 == 0 else "BA"):
                out = Path(tmp) / f"{side}{r}.json"
                res = run([str(exes[side]), "--benchmark_format=json", f"--benchmark_out={out}"],
                          env=lesma_env(args, side))
                if res.returncode != 0 or not out.exists():
                    print(res.stdout[-2000:], res.stderr[-2000:], file=sys.stderr)
                    return 1
                for row in json.loads(out.read_text())["benchmarks"]:
                    scale = {"ns": 1e-6, "us": 1e-3, "ms": 1.0, "s": 1e3}[row["time_unit"]]
                    times[side].setdefault(row["name"], []).append(row["real_time"] * scale)
    print("\nmicro-benchmarks, median ms (A -> B):")
    for name in sorted(set(times["A"]) & set(times["B"])):
        ta, tb = times["A"][name], times["B"][name]
        ma, mb = statistics.median(ta), statistics.median(tb)
        same = one_direction([pct(y, x) for x, y in zip(ta, tb)])
        print(f"  {name:32s} {ma:10.3f} -> {mb:10.3f} ({pct(mb, ma):+6.1f}%)"
              f"{'' if same else '  (noise: direction flips)'}")
    print()
    return 0


def main() -> int:
    x = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    x.add_argument("a", help="base lesma binary (e.g. from a worktree of the base commit)")
    x.add_argument("b", help="candidate lesma binary")
    x.add_argument("--rounds", type=int, default=4, help="A/B pairs, order alternates (default 4)")
    x.add_argument("--bench-dir", default="build/Bench", help="build dir providing `benchmark`")
    x.add_argument("--profile", default="release", choices=("release", "debug"),
                   help="build profile for `lesma run` (default release; debug is the default dev "
                        "loop, where the compiler's own work is a larger share than LLVM's)")
    x.add_argument("--what", default="suite", choices=("suite", "programs", "micro", "all"),
                   help="compile-time suite (default), run time of benchmark/programs, the "
                        "micro-benchmarks, or all three")
    x.add_argument("--env-a", action="append", default=[], metavar="KEY=VALUE",
                   help="extra environment for A (repeatable); with --env-b, A/B one binary "
                        "under two settings")
    x.add_argument("--env-b", action="append", default=[], metavar="KEY=VALUE",
                   help="extra environment for B (repeatable)")
    x.add_argument("--repo-root", default=str(REPO),
                   help="checkout whose tests/lesma/success the suite runs (default: this one); "
                        "the base worktree when the change adds tests the base cannot compile")
    x.add_argument("--home-a", help="HOME for A (its own ~/.lesma/stdlib)")
    x.add_argument("--home-b", help="HOME for B")
    argv = sys.argv[1:]
    return ab(x.parse_args(argv[1:] if argv[:1] == ["ab"] else argv))  # `ab` was a subcommand


if __name__ == "__main__":
    sys.exit(main())
