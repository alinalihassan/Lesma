#!/usr/bin/env python3
"""Compile and run every ```les example in the docs, so none goes stale.

  scripts/check-examples.py                      # all of content/
  scripts/check-examples.py content/docs/language/classes.mdx ...
  scripts/check-examples.py -v ...               # full compiler output for failures

Each block is run as its own program with `lesma run` (LESMA=<path>, default: the repository's
build/Debug/lesma) and must exit 0 without compiler warnings. A block that cannot run alone (one file of a multi-file
example, a program that reads input, code that is wrong on purpose) is marked ```les nocheck.
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

DOCS = pathlib.Path(__file__).resolve().parent.parent
LESMA = os.path.abspath(os.environ.get("LESMA", str(DOCS.parent.parent / "build" / "Debug" / "lesma")))
BLOCK = re.compile(r"```(?:les|lesma)([^\n]*)\n(.*?)```", re.S)


def main() -> int:
    args = [a for a in sys.argv[1:] if a != "-v"]
    verbose = "-v" in sys.argv
    files = [pathlib.Path(a) for a in args] or sorted((DOCS / "content").rglob("*.mdx"))
    total = failed = 0
    for file in files:
        text = file.read_text()
        for match in BLOCK.finditer(text):
            if "nocheck" in match.group(1):
                continue
            total += 1
            line = text[: match.start()].count("\n") + 1
            with tempfile.TemporaryDirectory() as directory:
                source = os.path.join(directory, "main.les")
                pathlib.Path(source).write_text(match.group(2))
                try:
                    run = subprocess.run(
                        [LESMA, "run", source],
                        capture_output=True, text=True, timeout=20, stdin=subprocess.DEVNULL, cwd=directory,
                    )
                    output = run.stdout + run.stderr
                    # The Run button shows compiler warnings: an example must not have any.
                    ok = run.returncode == 0 and "Warning:" not in output
                except subprocess.TimeoutExpired:
                    ok, output = False, "timed out"
            if not ok:
                failed += 1
                lines = re.sub(r"\x1b\[[0-9;]*m", "", output).strip().splitlines()
                print(f"FAIL {file}:{line}\n    " + "\n    ".join(lines if verbose else lines[:5]))
    print(f"{total} examples, {failed} failing")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
