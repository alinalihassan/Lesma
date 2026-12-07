Here is an updated version of your `CONTRIBUTING.md` file with some changes to improve clarity and organization:

# Contributing

Thank you for your interest in contributing to Lesma! In this document, you'll find guidelines, tips, and tricks to help
you contribute effectively.

## Getting Started

Before making any code changes, we strongly recommend visiting
the [Getting Started](https://lesma-lang.com/docs/getting-started/install/) section of the documentation to install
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
3. To avoid commit history issues, always create your PR branches from the `dev` branch (`main` only points at the
   latest release).

Refer to the [official GitHub documentation](https://help.github.com/) for more information. Some useful resources
include:

* [Forking a Repo](https://help.github.com/articles/fork-a-repo/)
* [Creating a Pull Request](https://help.github.com/articles/creating-a-pull-request/)
* [Syncing a Fork](https://help.github.com/articles/syncing-a-fork/)

## Pull Requests

The release notes are built from pull request titles, so give your PR a title that says what changes for someone
using Lesma ("Add async/await on a pool of worker threads", not "Fix stuff"). Labels decide where it is listed:
`breaking` (programs that compiled before no longer do, or behave differently), `language`/`stdlib`/`enhancement`,
`performance`, `bug`, `tooling`/`documentation`, or `skip-changelog` to leave it out. Commit messages have no required
format; see [Writing a Good Commit Message](http://chris.beams.io/posts/git-commit/).

When submitting a PR, remember to:

* Create one PR per feature. Don't combine unrelated changes.
* Ensure your PR is based on the latest `dev`

## Releases

Lesma follows [Semantic Versioning](https://semver.org/), where the public interface is the **language**: its syntax
and meaning, the standard library's exported API and the `lesma` command line. The compiler's internals are not part of
it: the C++ library, the LLVM IR it emits, the object cache and the stdlib's shipped objects can change in any release
(objects are keyed on the compiler build, so a new compiler never reuses an old one's).

Before 1.0, as SemVer allows:

* **`0.MINOR.0`** — any release that changes the language, the standard library or the CLI. It may break programs;
  the notes list what breaks under "Breaking changes".
* **`0.MINOR.PATCH`** — fixes only. A program that compiled and ran correctly keeps doing so. A fix may still reject a
  program that only compiled because of the bug (as Rust's stability policy allows for soundness fixes).

After 1.0, a major release is the only one that may break correct programs.

To release, run the **Release** workflow (Actions → Release → Run workflow, or `gh workflow run release.yaml -f
bump=minor`) from `dev`, choosing `minor` or `patch` (or an exact `version`). It runs the full CI on that commit with the
new version, and only if everything passes: sets the version in `vcpkg.json` (`scripts/set-version.sh`), prepends the
release notes to [CHANGELOG.md](CHANGELOG.md), commits and tags `vX.Y.Z`, publishes the GitHub release with the
archives and their `SHA256SUMS`, and moves `main` to it (the install script is fetched from `main`). The notes list the
pull requests merged since the previous release, grouped by label ([.github/release.yml](.github/release.yml)); pick
`draft` to add highlights before publishing.
