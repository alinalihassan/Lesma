<h1 align="center">
  <img src="tools/docs/public/logo.svg" height="160" alt="Lesma">
  <br>
  Lesma
</h1>

<p align="center">
  A statically typed language that reads like a script and compiles to native code.
</p>

<p align="center">
  <a href="https://github.com/alinalihassan/Lesma/releases/latest"><img alt="Release" src="https://img.shields.io/github/v/release/alinalihassan/Lesma?color=teal"></a>
  <a href="https://github.com/alinalihassan/Lesma/actions/workflows/ci.yaml?query=branch%3Adev"><img alt="CI" src="https://img.shields.io/github/actions/workflow/status/alinalihassan/Lesma/ci.yaml?branch=dev&label=CI"></a>
  <a href="https://marketplace.visualstudio.com/items?itemName=hassanalinali.lesma"><img alt="VS Code extension" src="https://img.shields.io/visual-studio-marketplace/v/hassanalinali.lesma?label=VS%20Code"></a>
  <a href="LICENSE.txt"><img alt="License: MIT" src="https://img.shields.io/github/license/alinalihassan/Lesma?color=yellow"></a>
</p>

<p align="center">
  <a href="https://lesma.dev/docs">Documentation</a> ·
  <a href="https://lesma.dev/playground">Playground</a> ·
  <a href="https://github.com/alinalihassan/Lesma/releases">Releases</a>
</p>

---

Lesma has classes, enums with data, traits, generics, optionals and `async`/`await`, with every type
checked before the program runs. A file runs from its first line, `lesma run` compiles it in memory
and runs it at once, and `lesma compile --release` turns the same file into an optimized executable
through LLVM. Memory is managed by reference counting: no garbage collector, no manual `free`.

```swift
enum Shape {
  Circle(float)
  Rect(float, float)

  func area() -> float {
    return match self {
      Circle(r) => 3.14159 * r * r
      Rect(w, h) => w * h
    }
  }
}

class Order impl Display {
  let id: int
  var items: list<str> = []

  func str() -> str {
    return "#${self.id}: ${self.items}"
  }
}

// An async function runs as a task on a pool of threads.
async func totalArea(shapes: list<Shape>) -> float {
  var total = 0.0
  for shape in shapes {
    total += shape.area()
  }
  return total
}

let order = Order(7)
order.items.push("coffee")
order.items.push("bagel")
print("Order ${order}")

let task = totalArea([Shape.Circle(1.0), Shape.Rect(2.0, 3.0)])
print("Total area: ${await task}")
```

```text
Order #7: ["coffee", "bagel"]
Total area: 9.14159
```

Try it in the [playground](https://lesma.dev/playground): the compiler runs in your browser, so
nothing is installed and nothing is sent to a server.

## Install

On macOS (Apple silicon) or Linux (x86_64, ARM64):

```bash
bash -c "$(curl -fsSL https://raw.githubusercontent.com/alinalihassan/Lesma/main/scripts/get-lesma.sh)"
```

The script installs the latest [release](https://github.com/alinalihassan/Lesma/releases) into
`~/.lesma` and offers to add `~/.lesma/bin` to your `PATH`. You can also download the archive for
your platform yourself (`Lesma-Darwin-arm64`, `Lesma-Linux-x86_64`, `Lesma-Linux-aarch64`; checksums
in `SHA256SUMS`) and unpack it anywhere: it holds the `lesma` executable, the standard library and
its precompiled objects.

```bash
echo 'print("Hello, World!")' > hello.les
lesma run hello.les                     # compile in memory and run
lesma compile --release hello.les       # write an optimized executable, ./hello
lesma compile --target wasm hello.les   # or a WebAssembly module
lesma fmt .                             # format every .les file
```

For editor support, install the **Lesma** extension from the
[Visual Studio Marketplace](https://marketplace.visualstudio.com/items?itemName=hassanalinali.lesma)
or [Open VSX](https://open-vsx.org/extension/hassanalinali/lesma). It starts `lesma lsp`, the
language server built into the compiler, which works with any LSP editor (see
[Editor & Language Server](https://lesma.dev/docs/getting-started/editor-lsp)).

## What you get

- **One executable.** `lesma` holds the compiler, LLVM, the linker (LLD), the standard library, the
  formatter and the language server. Compiled programs depend only on the system C library.
- **Fast edit-and-run.** Debug builds by default, the standard library ships precompiled, and
  compiled code is cached, so `lesma run` feels like an interpreter. `--release` turns on LLVM's
  optimizer.
- **Types without ceremony.** Local types are inferred; classes, traits, generics with bounds, enums
  with payloads and `match`, union types, optionals that must be checked before use, and definite
  assignment checking.
- **Concurrency.** `async`/`await` tasks on a thread pool, plus threads, channels, mutexes and
  atomics in the `thread` module.
- **A standard library** for strings, lists and dicts, files, JSON, regular expressions, hashing,
  base64, dates and times, URLs, sockets and HTTP (libcurl), random numbers and math.
- **C interop.** `func extern` calls any C function; `func extern "curl"` names the library it
  comes from.
- **WebAssembly.** `--target wasm` builds a module that runs in browsers and Node; the compiler
  itself also runs in the browser, which is how the playground and the docs' Run buttons work.

macOS and Linux are supported; Windows is not.

## Documentation

[lesma.dev](https://lesma.dev/docs) has the guide: [a tour of the language](https://lesma.dev/docs/getting-started/tour),
one page per [language feature](https://lesma.dev/docs/language/variables), the
[standard library](https://lesma.dev/docs/guides/overview) and the [command line](https://lesma.dev/docs/tooling/cli).
Its source is in [`tools/docs/content`](tools/docs/content), and every code example in it is
compiled and run in CI.

## Build from source

You need CMake 3.24+, Ninja and a C++23 compiler (Clang recommended):

```bash
git clone --recurse-submodules https://github.com/alinalihassan/Lesma
cd Lesma
./vcpkg/bootstrap-vcpkg.sh
./scripts/build-llvm.sh                 # once: the pinned LLVM and LLD, into ~/.lesma/toolchain
cmake --preset Debug && cmake --build --preset Debug
./scripts/run_tests.sh                  # the language test suite
```

The compiler is `build/Debug/lesma`. [Build From Source](https://lesma.dev/docs/getting-started/build-from-source)
covers the presets, the WebAssembly runtime and the tests; [AGENTS.md](AGENTS.md) describes how
the compiler works inside.

## Repository

| Path | What it is |
| --- | --- |
| [`src/liblesma`](src/liblesma) | The compiler: lexer, parser, typechecker, LLVM code generation, JIT and linking. |
| [`src/stdlib`](src/stdlib) | The standard library, written in Lesma. |
| [`src/cli`](src/cli), [`src/lsp`](src/lsp) | The `lesma` command line and its language server. |
| [`tests/lesma`](tests/lesma) | Programs that must run (`success/`) and programs that must be rejected (`failure/`). |
| [`tools/docs`](tools/docs) | The documentation site and playground, deployed to [lesma.dev](https://lesma.dev). |
| [`tools/vscode`](tools/vscode) | The VS Code extension. |
| [`tools/wasm`](tools/wasm) | The WebAssembly host and the in-browser compiler driver. |
| [`benchmark`](benchmark) | Benchmarks and the A/B tool for performance changes. |

## Contributing

Pull requests are welcome; for larger changes, open an issue first. [CONTRIBUTING.md](CONTRIBUTING.md)
has the workflow. Releases are automatic: every merge to `dev` that changes what ships is
versioned from the pull requests it contains, tested, tagged and published with its archives and the
VS Code extension, so pull request titles become the release notes.

Please follow the [code of conduct](CODE_OF_CONDUCT.md).

## License

[MIT](LICENSE.txt) © [Alin Ali Hassan](https://github.com/alinalihassan)
