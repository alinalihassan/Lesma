#!/usr/bin/env python3
"""Plans the release CI makes after a push to main: whether there is one, its version and its notes.

  scripts/release.py [--head REV] [--pr N] [--notes FILE] [--github-output FILE]

Releases are git tags (vX.Y.Z); nothing in the repository holds the version (CMake asks
`git describe`, and CI builds a release with $LESMA_RELEASE_VERSION). Pull requests are merged into
dev, and dev is merged into main (a pull request from dev, or a fast-forward) when they should be
released together. A push to main releases when it changed what ships (RELEASE_PATHS) since the
latest release. The version follows SemVer from the
pull requests merged since then, found in the commit subjects ("Merge pull request #N",
"Title (#N)"; the pull requests that merge dev into main are not counted):

  * major if one has the `breaking` label,
  * minor if one is not a fix (title starting with "Fix", or the `bug` label) and does not touch
    only docs and tooling,
  * patch otherwise.

`.github/release-notes/vX.Y.Z.md` plans a release: the next release is at least the lowest
planned version above the latest tag, and a planned release's file is the top of its notes (a
`<!-- since: YYYY-MM-DD -->` line in it lists only the pull requests merged from that day). The
notes list the pull requests by kind. Needs `git` and `gh` (GH_TOKEN in CI).

--pr N counts an open pull request as merged, to preview the release it would make. On dev (or a
pull request into it) the preview is the release merging dev into main would make: a release tag on
main's merge commit counts from the dev commit it merged.
"""
import argparse
import concurrent.futures
import json
import pathlib
import re
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent
NOTES_DIR = REPO / ".github" / "release-notes"
# Changes under these paths change what a release ships. The VS Code extension is published with
# every release, under the same version (.github/workflows/vscode-release.yaml), so a change to
# it alone is a release too.
RELEASE_PATHS = re.compile(
    r"^(src/|cmake/|CMakeLists\.txt$|CMakePresets\.json$|vcpkg\.json$|vcpkg$|tools/llvm/|tools/wasm/"
    r"|tools/vscode/|scripts/(build-llvm|build-wasm-runtime|get-lesma)\.sh$)"
)
# A pull request that only touches these is docs and tooling.
TOOLING_PATHS = re.compile(r"^(\.github/|tools/(docs|vscode|playground|linux|tree-sitter-lesma)/|benchmark/|scripts/|tests/|[^/]+\.md$|\.)")
VERSION = re.compile(r"^v(\d+)\.(\d+)\.(\d+)$")


def run(*args: str) -> str:
    return subprocess.run(args, cwd=REPO, check=True, capture_output=True, text=True).stdout.strip()


def gh_json(path: str) -> object:
    return json.loads(run("gh", "api", "--paginate", "--slurp", path))


def is_ancestor(commit: str, head: str) -> bool:
    return subprocess.run(["git", "merge-base", "--is-ancestor", commit, head], cwd=REPO).returncode == 0


def latest_release(head: str) -> tuple[tuple[int, int, int], str, str] | None:
    """The latest release head contains: its version, tag and the commit of head's history it
    released. A release tags main's commit, which dev does not contain when dev was merged into
    main with a merge commit; on dev that release starts from the dev commit main merged."""
    tags = run("git", "tag", "--list", "v[0-9]*.[0-9]*.[0-9]*").split()
    for version, tag in sorted(((tuple(int(x) for x in m.groups()), t) for t in tags if (m := VERSION.match(t))),
                               reverse=True):
        commit, *parents = run("git", "rev-list", "--parents", "-n", "1", f"{tag}^{{commit}}").split()
        for released in [commit, *parents[1:]]:
            if is_ancestor(released, head):
                return version, tag, released
    return None


def pull_request(repo: str, number: int) -> dict:
    pr = gh_json(f"repos/{repo}/pulls/{number}")[0]
    files = [f["filename"] for page in gh_json(f"repos/{repo}/pulls/{number}/files?per_page=100") for f in page]
    labels = {label["name"] for label in pr["labels"]}
    if "breaking" in labels:
        kind = "breaking"
    elif files and all(TOOLING_PATHS.match(f) for f in files):
        kind = "tooling"
    elif "bug" in labels or re.match(r"(?i)fix(es|ed)?\b", pr["title"]):
        kind = "fix"
    else:
        kind = "change"
    return {
        "number": number,
        "title": pr["title"].strip(),
        "author": pr["user"]["login"],
        "merged": (pr["merged_at"] or "")[:10],
        "kind": kind,
        "skip": "skip-changelog" in labels,
        # Merges dev into main: a release, not a change of its own.
        "promotion": pr["base"]["ref"] == "main",
    }


def planned_versions(after: tuple[int, int, int]) -> list[tuple[int, int, int]]:
    planned = []
    for path in NOTES_DIR.glob("v*.md"):
        if (m := VERSION.match(path.stem)) and (v := tuple(int(x) for x in m.groups())) > after:
            planned.append(v)
    return sorted(planned)


def bump(version: tuple[int, int, int], kinds: set[str]) -> tuple[int, int, int]:
    major, minor, patch = version
    if "breaking" in kinds:
        return (major + 1, 0, 0) if major > 0 else (0, minor + 1, 0)
    if "change" in kinds:
        return (major, minor + 1, 0)
    return (major, minor, patch + 1)


SECTIONS = [
    ("breaking", "Breaking changes"),
    ("change", "New and improved"),
    ("fix", "Fixes"),
    ("tooling", "Docs and tooling"),
]


def notes(repo: str, version: str, previous: str | None, prs: list[dict]) -> str:
    out = []
    highlights = NOTES_DIR / f"v{version}.md"
    since = ""
    if highlights.exists():
        text = highlights.read_text()
        if m := re.search(r"<!--\s*since:\s*(\d{4}-\d{2}-\d{2})\s*-->\n?", text):
            since = m.group(1)
            text = text.replace(m.group(0), "")
        out.append(text.strip() + "\n")
    listed = [pr for pr in prs if not pr["skip"] and pr["merged"] >= since]
    if listed:
        out.append("## Pull requests\n" if highlights.exists() else "## What's changed\n")
        for kind, title in SECTIONS:
            group = [pr for pr in listed if pr["kind"] == kind]
            if group:
                out.append(f"### {title}\n")
                out.extend(f"* {pr['title']} (#{pr['number']})" for pr in group)
                out.append("")
    out.append("## Install\n")
    out.append("```bash")
    out.append(f'bash -c "$(curl -fsSL https://raw.githubusercontent.com/{repo}/v{version}/scripts/get-lesma.sh)"')
    out.append("```\n")
    out.append("Or download the archive for your platform below; `SHA256SUMS` has their checksums.\n")
    if previous:
        out.append(f"**Full changelog**: https://github.com/{repo}/compare/{previous}...v{version}")
    return "\n".join(out).rstrip() + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--head", default="HEAD")
    parser.add_argument("--pr", type=int, action="append", default=[])
    parser.add_argument("--repo", default=None, help="owner/name; default: the GitHub repository of origin")
    parser.add_argument("--notes", type=pathlib.Path)
    parser.add_argument("--github-output", type=pathlib.Path)
    args = parser.parse_args()
    repo = args.repo or run("gh", "repo", "view", "--json", "nameWithOwner", "--jq", ".nameWithOwner")
    head = run("git", "rev-parse", args.head)

    latest = latest_release(head)
    base, previous, released = latest if latest else ((0, 0, 0), None, None)
    revs = f"{released}..{head}" if released else head
    reason = ""
    if released == head:
        reason = f"{head[:9]} is already {previous}"
    changed = run("git", "diff", "--name-only", released, head).splitlines() if released else ["src/"]
    if not reason and not any(RELEASE_PATHS.match(f) for f in changed):
        reason = f"nothing that ships changed since {previous}"

    numbers = []
    for subject in run("git", "log", "--format=%s", revs).splitlines():
        if m := re.match(r"Merge pull request #(\d+) ", subject) or re.search(r"\(#(\d+)\)$", subject):
            numbers.append(int(m.group(1)))
    numbers = sorted(set(numbers + args.pr))
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        prs = list(pool.map(lambda n: pull_request(repo, n), numbers)) if not reason else []
    prs = [pr for pr in prs if not pr["promotion"]]

    version = bump(base, {pr["kind"] for pr in prs})
    planned = planned_versions(base)
    if planned:
        version = max(version, planned[0])
    text = ".".join(map(str, version))

    release = not reason
    summary = (f"Release v{text} (after {previous or 'no release'}, {len(prs)} pull requests)"
               if release else f"No release: {reason}")
    print(summary, file=sys.stderr)
    if args.notes:
        args.notes.write_text(notes(repo, text, previous, prs) if release else summary + "\n")
    if args.github_output:
        with args.github_output.open("a") as out:
            out.write(f"release={'true' if release else 'false'}\nversion={text if release else ''}\n")
            out.write(f"summary={summary}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
