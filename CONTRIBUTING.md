Here is an updated version of your `CONTRIBUTING.md` file with some changes to improve clarity and organization:

# Contributing

Thank you for your interest in contributing to Lesma! In this document, you'll find guidelines, tips, and tricks to help
you contribute effectively.

## Getting Started

Before making any code changes, we strongly recommend visiting
the [Getting Started](https://lesma.dev/docs/getting-started/install/) section of the documentation to install
the necessary prerequisites.

## Feature Requests

If you have an idea for a new feature or an enhancement to
Lesma, [start a discussion](https://github.com/alinalihassan/Lesma/discussions/new) and provide detailed information
about the proposed changes and their benefits.

## Bug Reports

Before reporting a bug, please [search existing issues](https://github.com/alinalihassan/lesma/issues) to ensure it
hasn't already been reported. If you can't find a suitable
issue, [create a new one](https://github.com/alinalihassan/lesma/issues/new) and provide the following details:

* A short summary of what you were trying to achieve
* The code causing the bug
* The expected result
* The actual results
* Environment details, such as operating system and compiler version (`lesma -v`)

If possible, isolate the problem and provide just enough code to demonstrate it. Include any related information that
might help to fix the issue.

## Contributing Code

We use a standard GitHub pull request workflow. If you have already contributed to a project via GitHub pull request,
you can skip this section and proceed to the [specific details of what we ask for in a pull request](#pull-requests). If
this is your first time contributing to a project via GitHub, follow these steps:

1. Fork the Lesma repo using the GitHub website. This will create a copy of the Lesma repo under your GitHub account.
2. Clone your Lesma repo to your local machine.
3. Create a branch for your changes.
4. Make your changes on that branch.
5. Push your changes to your repo.
6. Use the GitHub website to open a pull request (PR).

Keep these points in mind:

1. Your fork doesn't automatically stay up to date with changes in the main repo.
2. Any changes you make on your PR branch will automatically appear in the PR, so always create different branches for
   multiple PRs.
3. To avoid commit history issues, always create your PR branches from the `dev` branch (`main` only receives `dev`
   when it is released).

Refer to the [official GitHub documentation](https://help.github.com/) for more information. Some useful resources
include:

* [Forking a Repo](https://help.github.com/articles/fork-a-repo/)
* [Creating a Pull Request](https://help.github.com/articles/creating-a-pull-request/)
* [Syncing a Fork](https://help.github.com/articles/syncing-a-fork/)

## Pull Requests

Pull requests go into `dev`, where they collect until the next release, and the release notes list their titles, so give your PR a title that says what changes for someone using Lesma ("Add async/await on a
pool of worker threads", not "Update stuff"). Start the title with "Fix" for a fix. Changes that make programs
that compiled before no longer compile, or behave differently, ship as minor versions: don't add the `breaking` label
(which makes a major release) unless the maintainer asks for one, and say in the PR description what breaks. Add
`skip-changelog` to leave a PR out of the notes.
Commit messages have no required format; see [Writing a Good Commit Message](http://chris.beams.io/posts/git-commit/).

When submitting a PR, remember to:

* Create one PR per feature. Don't combine unrelated changes.
* Ensure your PR is based on the latest `dev`

## Releases

Lesma follows [Semantic Versioning](https://semver.org/), where the public interface is the **language**: its syntax
and meaning, the standard library's exported API and the `lesma` command line. The compiler's internals are not part of
it: the C++ library, the LLVM IR it emits, the object cache and the stdlib's shipped objects can change in any release
(objects are keyed on the compiler build, so a new compiler never reuses an old one's).

* **Major** (`2.0.0`): programs that compiled and ran correctly may no longer do so. The notes say what breaks.
* **Minor** (`1.1.0`): new language features, standard library APIs or CLI options.
* **Patch** (`1.0.1`): fixes only. A fix may still reject a program that only compiled because of the bug (as Rust's
  stability policy allows for soundness fixes).

Features and fixes collect on `dev`; a release is made by merging `dev` into `main`, with a pull request from `dev` to
`main` (or a fast-forward push), so several pull requests ship in one release. Nobody edits versions by hand. After
every push to `main`, CI's **Release plan** job
(`scripts/release.py`) looks at what changed since the latest release tag. If anything that ships changed (the compiler,
the standard library, the build, the VS Code extension), the push is a release: the version is the latest tag bumped by the pull requests merged
since, not counting the ones that merge `dev` into `main` (`breaking` label: major; anything but a fix or a docs-and-tooling-only change: minor; else patch). The builds are
made with that version, and once every job has passed, the **Release** job tags the commit `vX.Y.Z`, publishes the
GitHub release with the archives (macOS arm64, Linux x86_64 and aarch64) and their `SHA256SUMS` (the install script is
fetched from `main`). The **VS Code extension release** workflow then publishes the extension
(`tools/vscode`) under the same version, to the Visual Studio Marketplace (trusted publishing) and Open VSX (the
`OVSX_PAT` secret), so the extension always matches a compiler release and its language server. A failed run releases
nothing; the next push to `main` releases everything since.
On a pull request, the job's summary previews the release: for one into `dev`, the release that merging `dev` into
`main` would make with it.

The version is the tag: nothing in the repository holds it. CMake asks `git describe` (a build between releases reports
`1.0.0-12-gabc1234`), and release builds get theirs from CI (`LESMA_RELEASE_VERSION`).

The notes list the pull requests by kind. To write highlights for a release, or to make a major release without a
`breaking` PR, add `.github/release-notes/vX.Y.Z.md` (see the README there): the next release is then at least that
version, and the file goes at the top of its notes.
