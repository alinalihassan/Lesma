#!/usr/bin/env python3

"""Compile and run every ```les example in the docs, so none goes stale.

  scripts/check-examples.py                      # all of content/
  scripts/check-examples.py content/docs/language/classes.mdx ...
  scripts/check-examples.py -v ...               # full compiler output for failures
  scripts/check-examples.py --wasm ...           # as the Run buttons do: compile to WebAssembly
                                                 # and run with Node (24+)

Each block is run as its own program with `lesma run` (LESMA=<path>, default: the repository's
build/Debug/lesma) and must exit 0 without compiler warnings. A block that cannot run alone (one file of a multi-file
example, a program that reads input, code that is wrong on purpose) is marked ```les nocheck. A
block marked ```les native needs what only native programs have (directories: the WebAssembly
host keeps files by path) and is skipped by --wasm.
LESMA may also be the compiler built for the web (tools/wasm/lesma-web.mjs, run with Node): it has
no `lesma run`, so it implies --wasm.
"""
import concurrent.futures
import os
import pathlib
import re
import subprocess
import sys
import tempfile

DOCS = pathlib.Path(__file__).resolve().parent.parent
LESMA = os.path.abspath(os.environ.get("LESMA", str(DOCS.parent.parent / "build" / "Debug" / "lesma")))
RUN_WASM = DOCS.parent / "wasm" / "run.mjs"
BLOCK = re.compile(r"```(?:les|lesma)([^\n]*)\n(.*?)```", re.S)


def check(code: str, compiler: list[str], wasm: bool) -> tuple[bool, str]:
    """Runs one example: whether it exited 0 without warnings, and what it printed."""
    with tempfile.TemporaryDirectory() as directory:
        source = os.path.join(directory, "main.les")
        pathlib.Path(source).write_text(code)
        try:
            if wasm:
                module = os.path.join(directory, "main.wasm")
                run = subprocess.run(
                    [*compiler, "compile", "--target", "wasm", source, "-o", module],
                    capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL, cwd=directory,
                )
                output = run.stdout + run.stderr
                if run.returncode == 0:
                    run = subprocess.run(
                        ["node", str(RUN_WASM), module],
                        capture_output=True, text=True, timeout=20, stdin=subprocess.DEVNULL, cwd=directory,
                    )
                    output += run.stdout + run.stderr
            else:
                run = subprocess.run(
                    [*compiler, "run", source],
                    capture_output=True, text=True, timeout=20, stdin=subprocess.DEVNULL, cwd=directory,
                )
                output = run.stdout + run.stderr
        except subprocess.TimeoutExpired:
            return False, "timed out"
    # The Run button shows compiler warnings: an example must not have any.
    return run.returncode == 0 and "Warning:" not in output, output


def main() -> int:
    args = [a for a in sys.argv[1:] if a not in ("-v", "--wasm")]
    verbose = "-v" in sys.argv
    compiler = ["node", LESMA] if LESMA.endswith(".mjs") else [LESMA]
    wasm = "--wasm" in sys.argv or LESMA.endswith(".mjs")
    files = [pathlib.Path(a) for a in args] or sorted((DOCS / "content").rglob("*.mdx"))
    examples = []
    for file in files:
        text = file.read_text()
        for match in BLOCK.finditer(text):
            if "nocheck" not in match.group(1) and not (wasm and "native" in match.group(1)):
                examples.append((file, text[: match.start()].count("\n") + 1, match.group(2)))
    # Each example is its own process: run them side by side (JOBS, default: one per processor).
    jobs = int(os.environ.get("JOBS", "0")) or os.cpu_count() or 1
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda example: check(example[2], compiler, wasm), examples))
    failed = 0
    for (file, line, _), (ok, output) in zip(examples, results):
        if not ok:
            failed += 1
            lines = re.sub(r"\x1b\[[0-9;]*m", "", output).strip().splitlines()
            print(f"FAIL {file}:{line}\n    " + "\n    ".join(lines if verbose else lines[:5]))
    print(f"{len(examples)} examples, {failed} failing")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
