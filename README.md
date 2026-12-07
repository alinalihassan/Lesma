<h1 align="center">
  <img src="tools/docs/public/logo.svg" height="180px" style="height: 180px" alt="Lesma Programming Language" title="Lesma Programming Language">
  <br>
  Lesma
</h1>

<div align="center">

[![License: MIT](https://img.shields.io/github/license/alinalihassan/Lesma?color=yellow)](https://github.com/alinalihassan/Lesma/blob/main/LICENSE.txt)
[![Version](https://img.shields.io/github/v/release/alinalihassan/Lesma?color=blue)](https://github.com/alinalihassan/Lesma/releases)
[![Platform](https://img.shields.io/badge/platforms-%20Linux%20|%20macOS-green.svg?color=lightgrey)](https://github.com/alinalihassan/Lesma/releases)
[![Build](https://img.shields.io/github/actions/workflow/status/alinalihassan/Lesma/ci.yaml?branch=main)](https://github.com/alinalihassan/Lesma/actions/workflows/ci.yaml)

</div>

**Lesma** is a compiled, statically typed, imperative, and object-oriented programming language with a focus on
expressiveness, elegance, and simplicity without sacrificing performance.

## 📝 Features

- 🚀 Fast Compilation: compiling at a rate of ≈230k
  loc/s, [because waiting for code to compile is a thing of the past](https://xkcd.com/303/)
- ⚡ Blazing Fast Execution: because it should be, it's as fast as C, using LLVM's state-of-the-art optimizations, but it
  won't ever oblige you to make an extra effort just for the sake of performance
- 🔬 Statically Typed: because IDE completion is like heaven, while unknown behaviour and runtime exceptions are like
  hell
- 🧑‍🎨 Simple: because the code should be easily readable, and it shouldn't make you guess what it does or take long to
  learn

## ✍️ Example

![Lesma Fibonacci](imgs/lesma_fib.svg)

## 📖 Documentation

- [Official Documentation](https://lesma-lang.com/)
- [Examples](https://github.com/alinalihassan/Lesma/blob/main/tests/lesma)
- In-repo docs source: `tools/docs/content/docs/` (e.g. [language/types.mdx](tools/docs/content/docs/language/types.mdx))

## Installation

Every Lesma release contains archives with the binary and standard library which you can grab. Alternatively, you can
use the installer script to do all the work for you. The [get-lesma.sh](scripts/get-lesma.sh) script downloads and
installs the latest release.

Run the following in your terminal:

```bash
bash -c "$(curl -fsSL https://raw.githubusercontent.com/alinalihassan/Lesma/main/scripts/get-lesma.sh)"
```

## 🔧 Build

In order to build Lesma, you need a C++23 compiler, LLVM 23 or newer (see **AGENTS.md**), `lld`, and Ninja installed. We recommend using Clang as the host C++ compiler. It's currently only supported on Linux and macOS.
For a more comprehensive guide, and more information on how to install the prerequisites,
read the documentation on [Getting Started](https://lesma-lang.com/docs/getting-started/install/)

### Prerequisites

**Required:**
- CMake 3.24+
- Ninja
- C++23 compiler (Clang recommended)
- LLVM 23+ (required; CMake rejects older releases)
- lld (same release as LLVM)

### vcpkg (submodule)

vcpkg is included as a git submodule for dependency management. After cloning Lesma, init and bootstrap it:

```bash
git submodule update --init --recursive
cd vcpkg
./bootstrap-vcpkg.sh  # On Linux/macOS
cd ..
```

### Installing LLVM

Lesma links a pinned LLVM and LLD statically (`tools/llvm/toolchain.env`). Build them once; CMake
then finds them on its own (they live in `~/.lesma/toolchain`, shared by all checkouts):

```bash
./scripts/build-llvm.sh   # ~5 min on a 15-core Mac; needs CMake and Ninja
```

Without it, CMake falls back to a system LLVM 23 and LLD, e.g. `brew install llvm@23 lld@23` with
`LLVM_DIR` / `LLD_DIR` set to their `lib/cmake/llvm` and `lib/cmake/lld` (the compiler then depends
on those libraries at run time).

### Building Lesma

1. Clone the repository and init the vcpkg submodule
    ```bash
    git clone --recurse-submodules https://github.com/alinalihassan/Lesma
    cd Lesma
    ```
    If you already cloned without `--recurse-submodules`, run `git submodule update --init --recursive` and bootstrap vcpkg (see above).

2. Run CMake to configure and build
    ```bash
    # Using presets (recommended)
    cmake --preset Debug
    cmake --build --preset Debug

    # Or manually
    cmake . -Bbuild -DCMAKE_TOOLCHAIN_FILE="$(pwd)/vcpkg/scripts/buildsystems/vcpkg.cmake" -G Ninja
    cmake --build build
    ```

3. Run tests (optional)
    ```bash
    cd build/Debug  # or build/Release
    ctest --output-on-failure
    ```

### Benchmark suite (optional)

Enable **`LESMA_BUILD_BENCHMARKS`** in CMake, build the **`benchmark`** target, then from the **repository root** run the integration wall-clock harness (it spawns `lesma run` per test and writes JSON plus an optional Vega-Lite chart spec):

```bash
./build/Debug/benchmark suite ./build/Debug/lesma \
  --vega-lite-out suite.vl.json \
  --json-out bench.json
```

Timings in `bench.json` are in **milliseconds** (`milliseconds` per test; `total_wall_milliseconds` / `mean_milliseconds_per_test` in `aggregate`). Render a static SVG with Vega-Lite’s CLI (no native `canvas` required); **redirect stdout** so the SVG is not printed in the terminal:

```bash
npx -p vega-lite vl2svg suite.vl.json > chart.svg
```

See **AGENTS.md** for flags (`--suite`, `--opt`, GitHub Actions JSON, and PNG options).

## 💬 Contributing

Pull requests are welcome. For major changes, please open an issue to discuss your proposal and what you'd like to
change.

Repository tooling lives under `tools/`:

- `tools/docs` contains the Fumadocs (Vite + React Router) documentation site, including the in-app playground at `/playground`, and is built into the **unified** container image.
- `tools/playground` includes **`wrangler.jsonc`** + **`worker.ts`** + **`Dockerfile`** for **Cloudflare Workers + Containers**: one image serves the combined docs SPA at `/` (playground route included) and the compiler API at `/api`.
- `tools/vscode` contains the VS Code extension that starts the language server (`lesma lsp`).
- `tools/wasm` is the WebAssembly side: `lesma compile --target wasm app.les` builds a module that `node tools/wasm/run.mjs app.wasm` (or `runtime.mjs` in a page) runs, and `scripts/build-web.sh` builds the compiler itself for the browser, which is what the playground uses to compile and run programs with no server (`--install` puts it in `tools/docs/public/lesma`; `build/Web/dist/demo.html` is a minimal page).

- To keep updated with releases, consider starring the project.
- Check the [code of conduct](CODE_OF_CONDUCT.md) and [contributing guidelines](CONTRIBUTING.md)

## 📎 License

This software is licensed under the [MIT](https://github.com/alinalihassan/Lesma/blob/main/LICENSE.txt)
© [Alin Ali Hassan](https://github.com/alinalihassan).