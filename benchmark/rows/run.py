#!/usr/bin/env python3
"""Times benchmark/rows/rows.les row by row, one process per row, rounds interleaved.

  benchmark/rows/run.py [--rounds 5] NAME=COMMAND...

Each COMMAND is a Lesma compiler (an executable named `lesma`; it compiles rows.les with --release first) or any executable
that takes `--only ROW` and prints `ROW <name> <checksum> <ns> ...`, as Blood's own suite does:

  git clone https://github.com/anomalyco/blood && cd blood
  echo 'Package { name: "bench.bvr", ffi: Ffi {} }' > bench/bvr/package.blood
  # add "bench/bvr" to the members in workspace.blood, then:
  blood build bench.bvr.suite.main -o /tmp/bvr      # run it from blood's checkout

  benchmark/rows/run.py base=/tmp/lesma-base/build/Bench/lesma new=build/Bench/lesma blood=/tmp/bvr

Prints each side's median milliseconds and the ratio of every side to the first.
"""

from __future__ import annotations

import argparse
import math
import re
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "rows.les"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("sides", nargs="+", metavar="NAME=COMMAND")
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--only", default="", help="comma-separated rows (default: all)")
    parser.add_argument("--cwd", help="directory the non-Lesma sides run in (Blood's checkout)")
    args = parser.parse_args()

    rows = re.findall(r'^(?:rowOn|plainRow)\("(\w+)"', SOURCE.read_text(), re.M)
    if args.only:
        rows = [r for r in rows if r in args.only.split(",")]
    with tempfile.TemporaryDirectory(dir=HERE.parent.parent / "build") as tmp:
        sides: dict[str, tuple[list[str], str | None]] = {}
        for side in args.sides:
            name, command = side.split("=", 1)
            command = str(Path(command).resolve())
            if Path(command).name == "lesma":
                exe = str(Path(tmp) / f"rows-{name}")
                subprocess.run([command, "compile", "--release", str(SOURCE), "-o", exe],
                               check=True, stderr=subprocess.DEVNULL)
                sides[name] = ([exe], None)
            else:
                sides[name] = ([command, "--only"], args.cwd)
        times: dict[tuple[str, str], list[int]] = {}
        for _ in range(args.rounds):
            for row in rows:
                for name, (command, cwd) in sides.items():
                    out = subprocess.run([*command, row], capture_output=True, text=True,
                                         check=False, cwd=cwd)
                    found = re.search(rf"^ROW {row} \d+ (\d+)", out.stdout, re.M)
                    if out.returncode == 0 and found:
                        times.setdefault((row, name), []).append(int(found.group(1)))
                    elif out.stderr:
                        print(f"{name} {row}: {out.stderr.strip()}", file=sys.stderr)

    first, *others = sides
    print(f"{'ms':20}" + "".join(f"{n:>10}" for n in sides) +
          "".join(f"{n + '/' + first:>14}" for n in others))
    logs: dict[str, list[float]] = {n: [] for n in others}
    for row in rows:
        mid = {n: statistics.median(times[row, n]) / 1e6 for n in sides if (row, n) in times}
        line = f"{row:20}" + "".join(f"{mid[n]:10.2f}" if n in mid else f"{'-':>10}"
                                     for n in sides)
        for name in others:
            if name in mid and first in mid:
                ratio = mid[name] / mid[first]
                logs[name].append(math.log(ratio))
                line += f"{ratio:14.2f}"
            else:
                line += f"{'-':>14}"
        print(line)
    print(f"{'geometric mean':20}" + " " * 10 * len(sides) +
          "".join(f"{math.exp(statistics.mean(v)) if v else float('nan'):14.2f}"
                  for v in logs.values()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
