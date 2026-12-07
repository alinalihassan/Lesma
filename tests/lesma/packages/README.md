Packages that `scripts/test_packages.sh` publishes to a `file://` package mirror (one directory
per published version, `<repo>-<version>`), under the owner `lesma-test`:

- `greet` 1.0.0, 1.1.0 (published later in the test, for `lesma update`) and 2.0.0 (a second
  compatibility line, used together with 1.x in one program);
- `deco` 0.3.0, which requires `greet@1.1.0` (a transitive dependency that forces an upgrade);
- `local` 1.0.0, which has a path dependency (rejected: packages from GitHub are
  self-contained).
