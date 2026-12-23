#!/usr/bin/env python3
"""Compares everyday.les between Lesma compilers, and with Go, row by row.

  benchmark/everyday/run.py [--rounds 5] base=<lesma> new=build/Bench/lesma [go=go]

A command named `go` runs everyday.go. Prints the best microseconds of each side over all rounds
(which alternate the sides) and every side's ratio to the first; a row whose results differ fails.
"""

from __future__ import annotations

import argparse
import math
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("sides", nargs="+", metavar="NAME=COMMAND")
    parser.add_argument("--rounds", type=int, default=5)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(dir=HERE.parent.parent / "build") as tmp:
        programs = {}
        for side in args.sides:
            name, command = side.split("=", 1)
            programs[name] = str(Path(tmp) / name)
            if Path(command).name == "go":
                build = [command, "build", "-o", programs[name], str(HERE / "everyday.go")]
            else:
                build = [command, "compile", "--release", str(HERE / "everyday.les"), "-o", programs[name]]
            subprocess.run(build, check=True)
        best: dict[str, dict[str, int]] = {name: {} for name in programs}
        results: dict[str, set[str]] = {}
        for _ in range(args.rounds):
            for name, program in programs.items():
                output = subprocess.run([program], check=True, capture_output=True, text=True).stdout
                for line in output.splitlines():
                    row, result, micros = line.split()
                    best[name][row] = min(int(micros), best[name].get(row, 1 << 62))
                    results.setdefault(row, set()).add(result)

    names = list(programs)
    print(f"{'row':<16}" + "".join(f"{n:>10}" for n in names) + "".join(f"{n + '/' + names[0]:>12}" for n in names[1:]))
    logs: dict[str, list[float]] = {n: [] for n in names}
    for row in best[names[0]]:
        line = f"{row:<16}" + "".join(f"{best[n][row]:>10}" for n in names)
        for n in names[1:]:
            ratio = max(best[n][row], 1) / max(best[names[0]][row], 1)
            logs[n].append(math.log(ratio))
            line += f"{ratio:>12.2f}"
        print(line + ("  RESULTS DIFFER" if len(results[row]) > 1 else ""))
    print(f"{'geometric mean':<16}" + " " * 10 * len(names) + "".join(
        f"{math.exp(sum(logs[n]) / len(logs[n])):>12.2f}" for n in names[1:]))
    return 1 if any(len(r) > 1 for r in results.values()) else 0


if __name__ == "__main__":
    sys.exit(main())
