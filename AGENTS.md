# AGENTS.md — Lesma project guide for AI agents

This file gives future agents (and humans) a quick reference for how the Lesma compiler works, how to build it, and how to validate changes.

---

## What Lesma is

Lesma is a compiled, statically typed, imperative, object-oriented language that targets LLVM. The compiler is C++23 and uses LLVM for code generation, optimization, JIT, and object-file emission. The standard library is written in Lesma (`.les` files in `src/stdlib/`).

---

## Project layout

- **`src/`** — Compiler and stdlib
  - **`src/cli/main.cpp`** — CLI entry point (when `LESMA_BUILD_CLI` is on).
  - **`src/liblesma/`** — Core library:
    - **`Common/`** — Utils, logging, errors (`LesmaError`, `CodegenError` in `Backend/CodegenError.h`).
    - **`Frontend/`** — Lexer, Parser (tokens → AST).
    - **`AST/`** — AST node definitions and visitor interface.
    - **`Token/`** — Token types and `Token` class.
    - **`Symbol/`** — Symbol table, `Type`, `Value`, `TypeUtils`.
    - **`Backend/`** — Codegen (AST → LLVM IR), `MangleUtils`, `CodegenTypeUtils`, linking/JIT.
    - `Typechecker` and `Codegen` are each one class whose members are split by topic: `Typecheck/Typechecker.cpp` (driver, statements, remaining expressions) plus `TypecheckCalls`, `TypecheckTypes` (type expressions, generics, assignability), `TypecheckNarrowing`, `TypecheckClasses`, `TypecheckImports`, `TypecheckDiagnostics`; `Backend/CodegenVisit.cpp` (constructor, functions, declarations) plus `CodegenCalls`, `CodegenExpressions`, `CodegenUnions` (unions, `any`, `cast`), `CodegenClasses`, `CodegenControlFlow`, `CodegenStrings`, and the older `CodegenPipeline`/`CodegenObjects`/`CodegenImport`/`CodegenSpecialize`/`CodegenTypesTraits`/`CodegenBufferHelpers`/`CodegenBuiltinIntrinsics`. Put a new member next to the ones on the same topic.
  - **`src/stdlib/`** — Lesma standard library: the prelude `base.les` plus `base64`, `collections`, `datetime`, `fs`, `hash`, `json`, `math`, `net`, `os`, `platform`, `random`, `regex`, `requests` (libcurl, through `func extern "curl"`), `thread`, `time` and `url`. Every file is a module (`import json`), embedded in the compiler and prebuilt into `stdlib-objects/`: a stdlib file that does not compile breaks the build's stdlib-object step.
  - **`src/lsp/`** — the language server, `lesma lsp`: compiled into the `lesma` executable (`LESMA_BUILD_LSP`, on by default; `lsp_srv::runLanguageServer` in `LspServer.cpp`), so an editor needs only the compiler and the two cannot differ. Against a build without it the executable is 1.7 MB larger and starts ~0.05 ms slower (under 1%; 2,000 interleaved launches). `scripts/test_lsp.sh` (ctest `test_lesma_lsp`) checks it starts and answers `initialize`. Advertises **UTF-8 position encoding** (`PositionEncodingKind::UTF8`); clients must send `Position.character` as UTF-8 code units (bytes) from the line start. Enables vcpkg feature **`lsp`** (**libgit2**, minimal: `pcre2` only, no HTTPS/SSH) for workspace-wide `.les` discovery in Git work trees without shelling out to `git`.
- **`tests/lesma/success/`** — Programs that must compile and run (exit 0).
- **`tests/lesma/failure/`** — Programs that must be rejected (expected to fail).
- **`scripts/run_tests.sh`** — Runs the compiler on all success/failure cases (JIT `run`; `LESMA_TEST_COMPILE=1` also compiles success cases and runs the executables; `LESMA_TEST_WASM=1` tests the WebAssembly target instead).
- **`tools/wasm/`** — The WebAssembly side in JavaScript: the host that runs compiled programs (`runtime.mjs`, `run.mjs`), the driver of the compiler built for the browser (`compiler.mjs`, `playground-worker.mjs`), and `syscalls.c` (see *WebAssembly*).
- **`benchmark/`** — Google Benchmark targets plus the **`benchmark suite`** integration harness (`benchmark/SuiteWallClock.cpp`).

---

## Performance A/B (`scripts/bench.py`)

**Every change that might affect performance** (parser, typechecker, codegen, emitted ARC/runtime calls, data-structure or ownership refactors) is measured against its base commit, and the result goes in the pull request description. Nothing is stored in the repository: recorded baselines were only comparable on one machine at one moment, and conflicted between branches. Docs, CI and test-script changes don't need a measurement.

```bash
cmake --preset Bench && cmake --build --preset Bench       # optimized build with benchmarks (build/Bench)
git worktree add --detach /tmp/lesma-base <base-commit>    # symlink vcpkg into it (ln -s "$PWD/vcpkg" /tmp/lesma-base/vcpkg), then build its Bench preset
./scripts/bench.py /tmp/lesma-base/build/Bench/lesma build/Bench/lesma --rounds 4
```

Rounds alternate the two compilers, which is robust to machine drift (on a busy laptop, sequential runs drifted ~8% over an hour while the code got faster); a difference counts only when every round moves the same way. `--what suite` (the default) runs the wall-clock suite (`lesma run --release` on every success test, object cache disabled: mostly compile time), `--what programs` times the execution-heavy programs in `benchmark/programs/` (each side with its own primed object cache), `--what micro` runs each side's own Google Benchmark executable (beside its `lesma`), and `--what all` does all three: use it for changes to the optimization pipeline, which trade compile time against run time. `--profile debug` measures the default dev loop, where the compiler's own work is a larger share than LLVM's. When the change adds tests the base cannot compile, pass `--repo-root /tmp/lesma-base` so the suite runs the base's tests.

A compiler run from its build tree reads the stdlib of the checkout it was built from (see *Standard library location*), so a base worktree's build measures its own stdlib. **Both binaries must run from the same place.** On a Mac with endpoint-security software, an executable launched from `/tmp` (or another temp dir) started ~2 ms slower per run than the same file under `build/`, and a freshly copied binary pays a one-time check on its first launches: a "before" binary in a temp worktree made several earlier A/Bs look 5–10% better than they were. `bench.py` therefore copies both binaries (with their `stdlib-objects/`) side by side into `build/ab-staging/` and launches each a few times before timing. Builds from before the stdlib was read from the checkout read `~/.lesma/stdlib`: copy their stdlib to `<dir>/.lesma/stdlib` and pass `--home-a`/`--home-b`, which runs that side with `HOME=<dir>`. `--env-a`/`--env-b KEY=VALUE` A/B one binary under two settings. Google Benchmark comes from `FetchContent` (the pinned vcpkg port fails to configure under CMake 4).

## Wall-clock benchmark (`benchmark suite`)

The **`benchmark`** executable can run an integration suite that measures **end-to-end wall time** for `lesma run` on each `.les` file (subprocess startup, compile/JIT, and the test program). Enable **`LESMA_BUILD_BENCHMARKS`** in CMake, build the **`benchmark`** target, then run from the **repository root** so paths like `tests/lesma/success/...` resolve:

```bash
./build/Debug/benchmark suite ./build/Debug/lesma \
  --vega-lite-out suite.vl.json \
  --json-out bench.json
```

- **`--json-out`** — Full payload: `tests[]` with **`milliseconds`** per row, **`aggregate`** with **`total_wall_milliseconds`** and **`mean_milliseconds_per_test`**, plus embedded **`vegaLite`** for charting.
- **`--vega-lite-out`** — Same chart as a **standalone Vega-Lite v5** JSON file (handy for `vl2svg` / other tooling).
- **`--suite`** — `success` (default), `failure`, or `both` (default success-only matches `tests/lesma/success/` file count; `both` matches the combined count used by `run_tests.sh`).
- **`--profile`** — `release` (default, `lesma run --release`) or `debug`; `--legacy-opt-flags` passes `-O3`/`-O0` instead, for compilers from before `--release` (`bench.py` adds it when needed).
- **`--gha-benchmark-json`** — Writes [github-action-benchmark](https://github.com/benchmark-action/github-action-benchmark)-style JSON with totals in **milliseconds**.

**Static SVG chart** (works with `npx` alone; Node **`vl2png`** usually needs native **canvas**/Cairo). **`vl2svg` writes the SVG to stdout**—redirect to a file so it does not flood the terminal:

```bash
npx -p vega-lite vl2svg suite.vl.json > chart.svg
```

**PNG** without Node canvas: use **[vl-convert](https://github.com/vega/vl-convert)** (`vl-convert vl2png -i suite.vl.json -o chart.png`) or similar; see `--help` on `benchmark suite` for a short reminder.

---

## Compilation pipeline

1. **Driver** (`Driver/Driver.cpp`) — Reads source (file or string), creates `SourceMgr`, adds the main buffer, then runs:
2. **Lexer** — Scans the buffer into tokens. Uses LLVM `SourceMgr`; **buffer IDs are 1-based**: the “current” buffer ID is `srcMgr->getNumBuffers()` (not `getNumBuffers() - 1`).
3. **Parser** — Builds an AST from tokens (visitor-style).
4. **Typecheck** — `Typechecker` checks the main unit; every import (the implicit `base.les` too) is parsed and typechecked **once per program**: sub-typecheckers share a `ProgramImportRegistry` and the main unit's `SourceMgr`, so all modules see the same `Type` objects and any span resolves in that one `SourceMgr`.
5. **Codegen** — Walks the AST and emits LLVM IR. Imports reuse their analysis from the registry (no second parse/typecheck) and each gets its own `Codegen`/`llvm::Module`. `Codegen::prepareProgramModules` then picks one of two layouts. **Whole program** (debug builds, or the cache disabled): the imports are linked into the main module, everything but `main` (which also runs module initializers) is internalized and GlobalDCE drops the unused stdlib before anything is compiled. **Per module** (`--release` with the object cache): imports stay separate objects so their (program-independent) objects are reused by every program and an edited program only re-optimizes its own module; small import functions the program calls are copied into it as `available_externally` (ThinLTO-style import) so they still inline, and the program's copies of ODR symbols an import defines become declarations. Generic instantiations (names with a `|` binding suffix), `__lesma_arc_*` helpers (including the outlined `__lesma_arc_retain`/`__lesma_arc_release`), vtables and type infos are `weak_odr` in imports, since several modules may emit them.
6. **Stdlib objects** — The stdlib's objects ship with the compiler, as Rust's and Swift's standard libraries do. After every link of `lesma`, the build runs `lesma build-stdlib-objects <dir>` (hidden subcommand, `Driver::buildStdlibObjects`; CMake option `LESMA_PREBUILD_STDLIB`, on by default) to compile each stdlib module for both build profiles (debug and `--release`) for the target's baseline CPU (`apple-m1` on Apple silicon, `generic` elsewhere) into `stdlib-objects/` beside the executable, installed as `lib/lesma/stdlib-objects/`. For `--release` the optimized IR each object was compiled from ships beside it (`<hash>.bc`). A module's mangled names carry a prefix of its own (`MangleUtils::getModuleSymbolPrefix`: the file's stem for a stdlib module, the stem plus a hash of its portable path for any other file, so same-named files in different directories do not collide), never the name the importer gives it, so `import m`, `import m as x` and `from m import ...` build the same module and use the same shipped object. Without `-g`, `-d ir` or `--arc-debug`/`--arc-trace` (whose live-object counter is per module), a stdlib import whose object exists is not linked into the program: its codegen runs with `declarationsOnly` (no function bodies), filling in the types, vtables and symbols the program needs while the shipped object supplies the code. A `--release` program also reads the shipped IR lazily: small functions it calls are imported as `available_externally` for inlining (`importInlinableDefinitions`), the program's copies of ODR functions the stdlib defines become declarations, and declarations get the attributes LLVM inferred for exact definitions (`annotateShippedDeclarations`). The object's file name (`Codegen::stdlibObjectPath`) hashes the sources the module is built from (its own, the prelude's and those of the modules it imports, by file name and `Stdlib::sourceHash`: equal for the built-in copy and an identical copy on disk, and recorded as `Stdlib::openFile` reads each file, so it costs no extra I/O), the module, its symbol prefix, the compiler build (`Codegen::compilerBuildIdentity`: the executable's LC_UUID / GNU build ID, which survive install), the target without OS version, and the build profile, so a hit is known before any IR exists. Anything else (an edited stdlib, a stale or missing directory) compiles the stdlib from source, as before. Symbols named after a module's path (globals, module init/fini) use `Stdlib::portablePath`, so they are the same wherever the stdlib is.

   What every program pays for the stdlib is kept small (the prelude alone is ~1,500 lines):
   - **Bodies the shipped objects supply are neither parsed nor checked.** When `Codegen::usesStdlibObjects`, `Driver::compileProgram` sets `Options::skipStdlibFunctionBodies`: stdlib modules are parsed with `Parser::setSkipFunctionBodies` (bodies of non-generic functions and of methods of non-generic classes/enums are skipped by brace matching; `FuncDecl::isBodySkipped`, so test `hasBody()`, not `getBody() != nullptr`) and the typechecker leaves such bodies unchecked (`ImportedModuleAnalysis::functionBodiesSkipped`). Generic code is still parsed and checked, since the program instantiates it. If a module must be compiled from source after all (an edited stdlib), `compileModule` throws `StdlibFunctionBodiesNeeded` and the program is compiled again with every body.
   - **The JIT links only what is referenced.** `Codegen::prepareJit` adds each object with an interface of just the symbols some object references (plus `main`), and `JitUnreferencedSymbolPruner` makes the rest local before JITLink prunes, so a program links the few stdlib functions it reaches, not the whole prelude object. The shipped objects are not split across threads (`ModuleJob::split`): every object costs the JIT a link of its own.
   - **Classes outside any hierarchy carry no vtable.** Only calls on a receiver with a superclass or subclass dispatch virtually, so `emitInitClassVtablePointer` stores null for other classes; otherwise their vtable (`str`'s held every `str` method) kept every method alive through GlobalDCE and the JIT. A virtual call that finds a null vtable (an object built in a module where its class had no subclass) uses the static type's.
   - A JIT run does not destroy its Codegen at exit (`Driver::finishedProgram`), and `normalizeResolvedFilesystemPath` memoizes absolute paths (each is a `realpath`).
7. **Objects** (`Backend/CodegenObjects.cpp`, `Codegen::buildObjects`) — Each module's IR plus compiler build, target and `-O` level is hashed into a key for the **object cache** (`$LESMA_CACHE_DIR`, default `~/.lesma/cache`; `LESMA_NO_CACHE=1` disables it, `-d ir` bypasses it). Misses are verified, optimized with LLVM's standard per-module pipeline and code-generated: one module in place, several in parallel on worker threads (each with its own `LLVMContext`, fed bitcode); a module of more than ~1,600 instructions is also code-generated on several threads, one object each (`planCodegenPartitions` / `codegenPartitions`): its local symbols become hidden externals with a module-unique prefix, every function is assigned a partition (largest first, to the lightest one), the module is written to bitcode once (in a debug build the same bitcode that is hashed for the cache key) and each worker reads it lazily, so it only parses the bodies of its own functions (`readCodegenPartition`); variables live in the first partition and local `unnamed_addr` constants (string literals) are copied into each partition that uses them. `llvm::SplitModule` is not used: it clones the whole module once per partition on the calling thread, which was 73 of the 93 ms of code generation for a 145k-instruction program. `lesma run` adds the objects to ORC (`LLJIT::addObjectFile`); `lesma compile` writes and links them with dead-stripping (`-dead_strip` / `--gc-sections`). Debug builds (`LESMA_VERIFY_IR`) reject invalid IR; release builds compile such a module in place, unsplit.
8. **Linking** — LLD runs in-process (`lld::lldMain`), statically linked from the pinned toolchain. macOS executables link only libSystem, so no SDK is needed: each link writes a text stub (`Codegen::darwinSystemStub`, a TBD with install name `/usr/lib/libSystem.B.dylib`) exporting exactly the symbols the objects leave undefined, which dyld binds two-level in libSystem and its re-exports (a missing one fails at launch, as under `lesma run`). The minimum macOS (`-platform_version`, and the OS version of the target triple, so objects agree) is `$MACOSX_DEPLOYMENT_TARGET`, else `LESMA_MACOS_DEPLOYMENT_TARGET`. Linux executables need neither the C development files (libc6-dev) nor GCC (`Codegen::elfStartupLinkArgs`): they link the runtime `libc.so.6`/`libm.so.6` the compiler itself has loaded (found with `dlopen`/`dlinfo`, so the symbol versions recorded are that glibc's, as with a C compiler on the same machine), the compiler's own program interpreter, compiler-rt's builtins shipped in `lesma-runtime/` (`lib/lesma/runtime/` installed) instead of libgcc, and a startup object generated per link (`Codegen::elfStartObject`: `_start` for x86_64/AArch64 and an initializer that runs `.init_array` on glibc before 2.34). Static musl was measured and not adopted: executables started 2x faster but strings.les ran +61% slower (musl's malloc), and with mimalloc results were uneven (list_ops +21..79%) for +300 KB per executable. Only with a system LLD that exists as dylibs (Homebrew's, which pull in a second `libLLVM.dylib`) is it built into a separate module (`liblesma_lld`, `Backend/LldShim.cpp`) that `lesma compile` `dlopen`s next to the executable (or `../lib`).

### Standard library location

`Common/Stdlib.h` is the one place that knows where the stdlib is and which files belong to it. The compiler carries its own copy of `src/stdlib` (generated into the binary by `cmake/EmbedStdlib.cmake`, regenerated whenever a stdlib file changes), so a lone `lesma` executable works; a stdlib on disk takes precedence. `Stdlib::root()` resolves once per process:

1. **`$LESMA_STDLIB`** — a directory, or `embedded` to force the built-in copy.
2. **Beside the compiler** — `<prefix>/stdlib` or `<prefix>/share/lesma/stdlib` for `<prefix>/bin/lesma` (release archives, `cmake --install`, `get-lesma.sh`).
3. **The source tree it was built from** — baked in by CMake, so a compiler run from `build/<preset>/` reads this checkout's `src/stdlib` in place: stdlib edits apply without a rebuild, and worktrees never share a stdlib.
4. **The built-in copy** — its files have paths under the virtual root `/<lesma-stdlib>/` (diagnostics show those) and are read from memory.

Read source files through `Stdlib::openFile` (it serves the built-in copy), build stdlib paths with `Stdlib::modulePath` / `Stdlib::preludePath`, and ask `Stdlib::isPrelude(path)` / `Stdlib::contains(path)` (the typechecker memoizes both for its unit as `mainFileIsPrelude()` / `mainFileIsStdlib()`) instead of comparing hand-built paths. The LSP calls `Stdlib::useOnDiskCopy()` at startup: editors need real files for go-to-definition, so the built-in copy is written once to `~/.lesma/cache/stdlib-<hash>/`. `ctest` runs the suite against the built-in copy too (`test_lesma_sources_embedded_stdlib`), and `StdlibTests` checks it matches `src/stdlib`.

Nothing is copied into `~/.lesma` at build time; the object cache lives in `~/.lesma/cache`, and the stdlib's objects beside the compiler (pipeline step 6).

When reporting errors, the Driver and Codegen use `showInline()` in `Common/Utils.cpp` with a **buffer ID**: the main file’s ID is the value returned by `AddNewSourceBuffer()` (stored in Driver as `mainBufferId`). For imported modules, Codegen uses the `fileId` returned when that module’s buffer was added. Using the wrong ID (e.g. 0 when IDs are 1-based) triggers LLVM’s `isValidBufferID` assertion in `getMemoryBuffer()`. `showInline()` re-derives the buffer (and the displayed path) from the span when the span lies in another buffer of the same `SourceMgr`, so errors inside imported files point at that file.

Parsing does not attach comments/blank-line trivia (only the formatter needs it): use `Parser::parseWithTrivia()` for formatting.

Visitors return what they produce: `ASTVisitor::visit` and `AST::accept` return `std::unique_ptr<Value>` (null for statements), so lower or check an expression with `auto v = expr->accept(*this);`. There is no shared `result` member: inside a `visit`, `result` is a local, and a helper that builds or reads a visit's result takes it as its leading `std::unique_ptr<lesma::Value>& result` parameter.

AST nodes use LLVM-style RTTI: each class reports its `ASTKind` (`getKind()`) and has a `classof`, so use `llvm::isa` / `llvm::dyn_cast_if_present` / `llvm::unique_dyn_cast_or_null` instead of `dynamic_cast`. A new node class needs an `ASTKind` enumerator in the right range (statements, then expressions). Node classes derive from `Node<Derived, Base, ASTKind::X>`, which supplies `getKind`/`classof`/`accept`, and child lists are returned as non-allocating `NodeList<T>` views. Only `Typechecker` and `Codegen` implement `ASTVisitor`; the formatter and the parser's trivia attacher `switch` on `ASTKind`, `AnalysisIndex` walks with `dyn_cast` chains, and the LSP walks children through `forEachAstChild` (`src/lsp/LspAstWalk.h`): a new statement or expression node must be added to each of them, or it is silently skipped (the formatter aborts on an unknown statement).

### C libraries, program arguments, generic methods

- **`func extern "lib" name(...)`** names the C library that defines a function. Codegen records it and the functions declared from it (`CodegenProgramState::externLibraries` / `externLibrarySymbols`), and a library is only used if the program calls into it: a JIT run loads it on the first lookup of one of its functions (`Codegen::ExternLibraryGenerator`), and `lesma compile` links it as a generated `.tbd` stub on macOS (`darwinLibraryStub`, installed at the path dyld loads it from, since there is no SDK; a link whose executable imports nothing from it is redone without it, `darwinUnusedLibraryStubs`) and as the file `Codegen::findExternLibrary` finds on Linux (`lib<name>.so` or its soname, so no `-dev` package is needed), under `--as-needed`. `src/stdlib/requests.les` uses it for libcurl.
- **Projects (`les.json`):** `Driver/ProjectManifest.{h,cpp}` reads a project's manifest: JSON with comments and trailing commas (`toPlainJson` blanks them, keeping line/column, then `llvm::json` parses) with `name` and `version` (required), `description` and `entry` (default `main.les`, relative to the manifest); unknown fields are a warning. The CLI (`src/cli/main.cpp`) asks `ProjectManifest::forInput` what the positional names: none is the nearest `les.json` at or above the current directory, a directory or a `les.json` is that project, anything else a source file (no manifest is consulted). A project only supplies the entry file and the default `-o` (`build/<name>` beside the manifest, `defaultExecutablePath`; the CLI creates the directory); the Driver still gets one source file. `scripts/test_project.sh` (ctest `test_lesma_project`, fixture `tests/lesma/projects/hello`) covers the CLI side, `ProjectManifestTest` the parsing.
- **Program arguments:** the main module's `main` is `main(i32 argc, ptr argv)` and defines `__lesma_argc()` / `__lesma_argv()` / `__lesma_arg(i)` (kept external by `internalizeModule`); the prelude's `args()` reads them. `lesma run app.les a b` passes everything after the `.les` file to the program (split off before CLI11 parses); a project run names no file, so there the arguments follow `--` (`lesma run -- a b`), and a `--` right after the `.les` file is that same separator, not an argument.
- **Generic class methods are compiled for every specialization.** A method whose body does not compile for some type arguments (`list<T>.contains` needs `==`) becomes a stub that prints a runtime error (`defineSpecializedMethodOrStub`); the compile error is reported only if a module calls it (`reportUsedUncompilableSpecializations`, program-wide through `CodegenProgramState::uncompilableMethods`, pruning unused callers such as `sorted` → `sort`).
- **Lists are `Display` when their elements are** (as Swift's Array): `classDeclaresTrait` answers "Display" for a `list<T>` whose element type string interpolation accepts, and the prelude's `list<T>.str()` writes `[1, 2]` (strings quoted through `__display_element`). Interpolation accepts a generic `T` in generic code; codegen substitutes the specialization's binding (`specializeInterpolatedType`) and a specialization without text becomes a stub, reported only if called.
- **Free generic functions called from a method** are not methods: `specializationTakesSelf` gives a specialization a `self` only when the template is not one of `genericFunctions` (`twice(self.v)` inside `Box<T>`).
- **A specialization calls the exact overload for its types:** a call that the template's check resolved to a generic overload calls a non-generic overload taking exactly the specialization's argument types instead (`findExactNonGenericOverload`, in the current scope or the template's module), in generic functions as in generic class methods: `bracket(value)` with `value: str` calls `bracket(text: str)`. `list<T>.str()` quotes strings this way.
- **Literal arguments take the parameter's type** when no overload matches them as written (`retypeLiteralArgsForCandidates`): list and dict literals (`f([0, 255])` for `list<uint8>`) and integer literals that fit (`f(5)` for `uint8`; one that does not fit the only candidate reports the range error), for plain, method and module-qualified calls.
- **Users never need `cstr`:** prelude and stdlib APIs take `str`; `cstr` and `.cstr()` belong in `func extern` declarations and the stdlib's own code. An `import` of a module that does not exist is an error at the import (`Stdlib::fileExists`).
- **Specializations know their template:** `Type::getSpecializationTemplate()` / `getSpecializationArgs()` (set by `TypeUtils::recordSpecialization` wherever the typechecker or codegen registers one) let `SymbolTable::matchGenericParameter` unify `list<T>` with `list<int>` for generic calls. Substituting into a specialization uses its own arguments; only the template itself takes an env by parameter name (else `dict<K, int>` inside `class L<K, V>` picks up L's V).
- **`async` / `await`** are stackless coroutines (LLVM's) scheduled on a pool of worker threads, as in Swift, Rust or Kotlin; the scheduler is Lesma code in `src/stdlib/thread.les`. The parser lowers the syntax (`Parser::lowerAsyncBody`, `parseUnary`, `parseReturn`), so the typechecker sees ordinary code: `async func f(a: A) -> R { body }` becomes `func f(a: A) -> __async.Task<R> { let __task = __async.Task<R>(); __coro_begin(__task); body }` with `FuncDecl::isCoroutine`, each `return x` in it `return __task.__set(x)`, and a unit that uses `async` or `await` gets `import thread as __async` prepended (`Parser::ASYNC_MODULE_ALIAS`). `await e` is `__coro_await(e)` inside an async function and the blocking `e.join()` at the top level; anywhere else (a plain function, a lambda) the parser rejects it. Those calls carry `FuncCall::isFromAsyncSyntax` (the intrinsics are otherwise stdlib-only; the typechecker uses the flag for the "`await` needs a task" and return-type errors). `Parser::parseWithTrivia` (the formatter) keeps the source's syntax instead: `FuncDecl::isAsync` and a `UnaryOp` with `TokenType::AWAIT`. Codegen (`Backend/CodegenConcurrency.cpp`): `emitCoroutineBegin` makes the function a `presplitcoroutine` with a heap frame, takes the caller's reference to the task, hands the coroutine handle to `Task.__start` (which queues it) and suspends, which returns the task; parameters are retained for the coroutine's lifetime (`ownCoroutineParameter`); `emitCoroutineAwait` saves, calls `__addWaiter(handle)` and suspends unless the task is already done, then reads `__result()`; a `return` runs the function's cleanups, calls `__wake()` (which returns holding the scheduler's lock), drops the last task reference, unlocks and frees the frame (`emitCoroutineReturn`), so whatever waited sees the function's references gone. LLVM splits coroutines in its pipeline: debug builds, which otherwise run no passes, run the `O0` pipeline for modules that use `llvm.coro.*` (`runOptimizationPipeline`). An async function without a result returns `Task<void>`: a type parameter cannot be `void`, so that spelling resolves to the module's `VoidTask` class in the typechecker (`TypecheckTypes`), in codegen (`threadModuleVoidTask`) and in `Type::toString`.
- **The scheduler** (`thread.les`, class `Scheduler`): one lock guards the run queue (coroutine handles, plus closures from `spawn`) and every task's state; workers start on demand up to one per processor that is not blocked. A thread that waits (`join()`, `Condition.wait`, `thread.blocking`) counts as blocked, so another worker takes its place and waiting never starves runnable tasks; the stdlib's `fs` module is async functions over `thread.blocking`, as other runtimes do file I/O. The rest of the module (`spawn`, `parallelMap`, `Mutex`, `Condition`, `AtomicInt`, `Channel<T>`) sits on pthreads through stdlib-only intrinsics (`__thread_spawn/detach`, `__atomic_*`, `__cpu_count`, `__coro_resume`). Refcounts are plain until the first worker starts: `__thread_spawn` sets `__lesma_threads_active`, and every retain/release branches on it to an atomic update (`emitArcRetainInline`). The flag is one global the program's main module defines (`defineArcThreadsActiveFlag`, kept external by `internalizeModule`); every other module, the shipped stdlib objects included, declares it. A program that does not import `thread` (`programMayStartThreads`) defines it `constant`, so its own retains and releases fold back to plain ones. Any class may declare `func deinit()` (see below; `Mutex` frees its pthread storage with it). A lambda copies the locals, loop variables and `self` it uses (module globals are shared). Static fields of a raw pointer type are stored truncated (a compiler bug): the scheduler keeps its pthread handles as `int`.
- **`deinit`:** a class's `func deinit()` runs from its destroy function (`__lesma_arc_destroy_<type>`, the function the allocation stores in the ARC header) before the fields are released: `emitClassDeinitCalls` calls each class's own deinit in the chain, most-derived first, non-virtually (it has no vtable slot; `mergeClassVtableOrder` skips it and `checkDeinitDeclaration` rejects parameters, a result, `static`, type parameters and `overload`). A specialization's deinit is its own function, recorded by `emitClassMonomorph` in `specializedClassDeinits` (the template's `FuncDecl` resolves only to the template; `classDeinitSymbol`). The count is set back to 1 for the calls, so `self` can be retained and released inside; afterwards `emitDeinitEscapeCheck` stops the program if the count is not 1 again (the deinit stored `self`). It runs on the thread whose release reached zero: the atomic release is followed by an acquire fence, so it sees every other thread's writes. `x.deinit()` / `super.deinit()` are rejected (`rejectExplicitDeinitCall`), as is a deinit on an enum.
- **`platform` is known while compiling:** `os`, `arch` and `isUnix` (`src/stdlib/platform.les`) are never loaded: `Codegen::targetPlatformValue` gives the target's value as a constant wherever one is read (`materializeSymbolValue`, a module member read in `visit(DotOp)`) and for the module's own globals (`visit(VarDecl)`), whatever the source's initializers say. Payload-free enum variants are constants too (`enumVariantConstant`), so `platform.os == OS.Linux` folds while the IR is built, and `visit(If)` and an enum `match` emit only the branch a constant condition takes (in debug builds too): a branch may call a C function only its platform has. Every branch is still typechecked; a condition through a variable, a function or `and`/`or` is not constant.
- **Raw pointers:** `as` converts between raw pointers (`cstr`, `*int8`, `*int`, …) and to/from 64-bit ints (`Typechecker::isRawPointerCast`); `&x` on a plain-data variable is its storage (`Codegen::addressOfScalarVariable`).
- **Equality:** `Codegen::emitValuesEqual` is what `==` means for a value of a given type (numbers and pointers by value, a class through its `==` operator when it has one, so `str` by content, else identity; enums through `emitEnumEquality`: same variant and equal payloads, expanded inline per variant). `==`/`!=` on enums and value patterns in `match` (string literal arms included) go through it.
- **C callbacks:** a call to a `func extern` passes a function argument as its code pointer (`Codegen::passFunctionPointersToC`; Lesma functions take a pointer to the closure pair instead). A closure that captures variables cannot be called by C: passing one stops the program with a message. An extern is recognised by its unmangled name (every Lesma function's mangled name has a `:`).
- **Definite assignment** (`Typecheck/DefiniteAssignment.{h,cpp}`, run at the end of `Typechecker::run`): `var x: T` may have no value and be assigned later; reading it on a path where it has none is an error, for every type (no zero default for numbers either). A syntactic walk carrying the set of assigned variables: `if`/`match` intersect the branches that fall through, loop bodies assign nothing for the code after them, a lambda sees the state where it is written, and a named function may not use an enclosing variable declared without a value (it can be called from anywhere); `exit(...)`, `return`, `break` and `continue` end a path. Constructors follow the same rule for fields without a default (`self.f = ...` on every path, before any read; `self.new(...)` assigns them all) and a static field needs its value where it is declared. Raw pointers (`*T`, `cstr`) are exempt: they start null. It is another AST walker with `dyn_cast` chains: a new statement or expression node must be added to it. An enum is stored inline and may not hold itself directly (`Typechecker::typeStoresInline`): recursion goes through `list<Self>` or a class.
- **`export` is the module's interface** for functions and classes as well as variables: `m.f()`, `m.C()` and `from m import f` on a name declared without it are errors (`handleDotOpTyImportReceiver`, `visit(const Import*)`). A template's calls into its own module's private functions are unaffected (they are unqualified).
- **Runtime errors in the prelude** (`runtimeError` in `base.les`: a missing dict key, a `str` index out of range) print to stderr and exit 1, as the compiler-emitted list bounds check does.
- **`-d`/`--debug`** is parsed by hand in `src/cli/main.cpp` before CLI11 (it takes values only while they are `lexer`/`ast`/`ir`/`all`; as a CLI11 option with any number of values it swallowed the source file).
- `and` / `or` short-circuit (`Codegen::emitShortCircuitLogical`). `if`/`while` bodies share their function's scope (lambdas declared in them are looked up there). The typechecker hides the `let`/`var` names a body declares when it ends (`Typechecker::visitBlockInOwnScope`; they are visible again once the unit is checked, since codegen looks them up by name), so a later block may declare the same name with another type; codegen rebinds per block the same way (`Codegen::blockRebindings`).
- **Across modules:** each importer holds its own copy of an imported class's `Type` (`Typechecker::materializeImportedType`), so per-class facts must reach every copy (`markClassHasDerivedClass`). A class's static fields are one hidden external global named after its module (`emitClassStaticFieldGlobals`); other modules use a declaration of it. `m.Item(...)` looks the class up in module `m`'s scope (`Codegen::moduleQualifiedCallScope`), and `lookupClassStructSymbol` only returns the class whose declaration matches, so a module may declare a class with an imported class's name.
- Mangled names keep signedness (`print(int)` and `print(uint64)` are different symbols).

### Known limitations of async and tasks

Open work, for us rather than for users (the guide in `tools/docs` does not list these). Each was found while building `async` / `await`; the first three are compiler bugs the feature only works around.

- **An overloaded function called from a generic function resolves wrongly when the argument is a lambda returning a type parameter.** `thread.spawn(func() -> U { ... })` inside `func f<U>` picks the `spawn(func())` overload (a `Task<void>`), so the code fails to compile ("Return type does not match ... actual void"); with both overloads in the calling module the typechecker reports "Function not found". Explicit type arguments on a module-qualified call (`thread.spawn<U>(...)`) do not help; inside the module they do, which is how `parallelMap` calls `spawn<list<U>>`. Top-level and non-generic callers are fine.
- **A free function whose first parameter is a specialized generic class is emitted as that class's method** (`defineMethodPrototype`; uncompilable-method errors name it `list<str>.joinWords`), so the class's bindings leak into it: calling a generic function whose parameter is also named `T` binds `T` to the list's element type ("Unsupported Cast between int and *str"). Not checked against the commit before this branch. `tests/lesma/success/async_await.les` puts the `str` parameter first to avoid it.
- **Static fields of a raw pointer type are stored truncated** (`static var p: *int8` stores an `i8`). `Scheduler` keeps its pthread handles as `int` and casts.
- **Assigning to a captured local inside a lambda emits invalid IR** (`total += 1` in a lambda in a function); mutating a captured object works. Shared state between tasks goes through objects, `AtomicInt`, `Mutex` or `Channel`.
- **`Task<void>` is an alias, not a generic instantiation.** A type parameter cannot be bound to `void` (`Box<void>` asserts in codegen), so the spelling maps to `VoidTask` in three places (see above). Generic code over `Task<T>` therefore does not accept a `Task<void>`, and `Task<void>` cannot be written inside `thread.les` itself. Real `void` type arguments would remove the alias and the `spawn` overload pair.
- **One global lock** guards the run queue and every task's state, and the queue is a single FIFO: no per-worker queues or work stealing. Correct, and the first thing to show under heavy task churn (a release run of 8,191 tasks spent most of its time in the kernel). Workers never exit unless they were standing in for a blocked one.
- **Blocking is opt-in.** Only `join()`, `Condition.wait` and `thread.blocking` tell the scheduler a worker is waiting. A plain `sleep`, `input()`, `file(...).text()` or a long `Mutex.lock()` inside an async function holds its worker; enough of them stall the pool. There are no timers and no socket readiness (kqueue/epoll): `fs` runs each call under `thread.blocking`, one stand-in thread per waiting call.
- **`join()` and top-level `await` hold their thread.** Calling `join()` inside an async function works (the worker is replaced) but costs a thread; `await` there does not.
- **Not supported yet:** async lambdas, async trait requirements, constructors, operators and `extern` functions; cancelling a task; a result or error for a task that never finishes. The program exits when top-level code ends, without waiting for running tasks.
- **Tooling shows the lowering.** Hover and some errors name the task type `__async.Task<int>` (the hidden import alias), and an async function's locals include `__task`.

### Generic code from other modules

Generic classes and functions are instantiated in the module that uses them, with that module's scopes. Names the template's own module declares (but the importer did not import) are found through `specializationHomeScopes` and the imported scopes (`lookupClassStructSymbol`, `findGenericClassAstForTemplateType`); functions defined in another LLVM module are called through a local declaration (`localizeFunctionValue`). A template may call its module's non-exported functions: the typechecker marks every non-exported function named by a call in generic code (all overloads, since a specialization may pick another one; `markPrivateFunctionsCalledFromGenericCode`, `Value::isCalledFromGenericCode`), and codegen gives those external linkage with hidden visibility, so the program's other modules link to them while importers still do not see the names. Every importer of a module gets its generic functions and methods through `ImportedSpecializationState`, also an importer that reuses a module the program already compiled.

---

## How to compile the project

- **Prerequisites:** A **C++23** compiler (Clang from the same LLVM generation as the libraries is recommended), **CMake 3.24+**, **Ninja**, and the pinned **LLVM and LLD** (`tools/llvm/toolchain.env`): `scripts/build-llvm.sh` builds them once as static libraries (AArch64, X86 and WebAssembly only, no zlib/zstd/z3/libxml2/libedit) into `~/.lesma/toolchain/llvm-<version>-r<revision>-<os>-<arch>` (~5 min on a 15-core Mac), and `CMakeLists.txt` uses that prefix automatically, also setting the macOS deployment target (`LESMA_MACOS_DEPLOYMENT_TARGET`, which `cmake/triplets` gives vcpkg's packages too). The resulting `lesma` depends only on libSystem and libc++. Change a build option in the script together with `LESMA_LLVM_REVISION`, so the new build gets a new prefix (and CI cache key). A system LLVM 23 + LLD still works (`LLVM_DIR` / `LLD_DIR`, e.g. Homebrew's `llvm@23` / `lld@23`), but the compiler then depends on its libraries. Lesma vendors **vcpkg** under `vcpkg/`; clone with submodules and run `./bootstrap-vcpkg.sh` inside `vcpkg` once so CMake can use `vcpkg.json` (fmt, nameof, CLI11, libgit2 for LSP, etc.). **LLVM and LLD** are not supplied by that manifest (vcpkg's `llvm` port is older than 23).
- **Configure (example):** From the repo root, prefer **`cmake --preset Debug`** (uses the in-tree vcpkg toolchain). Alternatively, pass the toolchain explicitly:
  ```bash
  cmake -B build -S . \
    -DCMAKE_TOOLCHAIN_FILE="$(pwd)/vcpkg/scripts/buildsystems/vcpkg.cmake" \
    -DCMAKE_BUILD_TYPE=Debug \
    -DLESMA_BUILD_CLI=ON \
    -DLESMA_BUILD_TESTS=ON
  ```
  If the project already uses a multi-config generator, the binary may live under `build/Debug/lesma` (or similar); use whatever path your tree uses.
- **Build:**
  ```bash
  cmake --build build
  ```
  Or build only the CLI: `cmake --build build --target lesma` (adjust if your build dir is `build/Debug`).
- The **compiler binary** is the `lesma` executable (e.g. `build/lesma` or `build/Debug/lesma`). The script `scripts/run_tests.sh` takes the path to this binary as its first argument.

---

## Always run tests after making changes

After any change to the compiler or tests, **rebuild first**, then run the Lesma test suite so that success cases still pass and failure cases are still rejected. Before finishing a feature, once tests are passing, run the Lesma formatter on the touched `.les` directory or directories and then run the tests again so formatting changes are validated too.

- **Commands (from repo root):** Build with the Debug preset, then run tests:
  ```bash
  cmake --build --preset Debug && ./scripts/run_tests.sh
  ```
  You must compile before running tests; otherwise the test script may run an outdated binary and results will be misleading.
- **Fast inner loop:** `cmake --build build/Debug --target lesmac` rebuilds only the CLI (skips the LSP and gtest targets), and `LESMA_TEST_FILTER=<name> ./scripts/run_tests.sh` runs just the relevant tests. Run the full (JIT) suite before finishing; CI covers the AOT, ASan and Release runs.
- **Formatting pass before signoff:** If the change touches Lesma source files or `.les` tests, run `./build/Debug/lesma fmt <dir-or-file>` on the affected directory or file after the first green test run, then rerun `./scripts/run_tests.sh` (or the relevant test command) to verify the formatted result still passes.
- The script auto-detects the compiler: it looks for `build/Debug/lesma` then `build/lesma`. You can still pass the path explicitly: `./scripts/run_tests.sh build/Debug/lesma`.
- **What it does:** For each `.les` file in `tests/lesma/success/` it runs `lesma run` and expects exit code 0; for each file in `tests/lesma/failure/` it expects `lesma run` to fail (non-zero exit). With `LESMA_TEST_COMPILE=1` it also builds every success test with `lesma compile -o <tmp>` and runs the executable (covers object emission, LLD linking and imported-module initializers, which the JIT does not exercise; ~4x slower). That thorough mode is **off by default for fast local iteration** and **on in ctest and CI**; run it locally only for changes to compiling, linking or imported-module initialization. Compiled executables get their own timeout (`LESMA_TEST_AOT_TIMEOUT`, default 20s) because macOS assesses every freshly linked binary on first launch, which takes seconds when many start at once. `lesma run` and `lesma compile` build in debug unless given `--release`; `LESMA_TEST_RELEASE=1` passes `--release` to every run and compile (ctest runs the debug suite, and the release suite with `LESMA_TEST_COMPILE=1`). `LESMA_TEST_FILTER=<substring>` runs only matching test files (e.g. `LESMA_TEST_FILTER=closure`); `LESMA_TEST_TIMEOUT=<s>` sets the per-invocation timeout (default 2); `LESMA_TEST_JOBS=<n>` sets parallelism.
- **Success criterion:** The script should report **0 failures**; every success and failure case is counted (352 at the time of the LLVM 23 migration). Any failing test should be fixed before considering the change complete.

---

## Stdlib performance notes

The user-facing docs (`tools/docs/content`) describe behaviour only: no performance sections, timings or compiler flags (there are two build profiles, debug and `--release`). Measurements and implementation notes about the stdlib live here, to review and improve later.

- **`hash`:** the compression functions work on `uint32`/`uint64` words in local variables. In a `--release` build, SHA-256 of a 1 MB string took about 2.5 ms on an Apple-silicon laptop (about 400 MB/s) and SHA-512 about 1.7 ms (64-bit words: often faster than SHA-256 on 64-bit CPUs). That is several times slower than OpenSSL, which uses the CPU's SHA instructions.
- **`regex`:** a pattern is compiled once into a small program and matching works on byte offsets, so no string is allocated per character. The backtracking matcher remembers every (branch, position) pair that failed and never retries it, so patterns that are exponential in Python and JavaScript (`(a*)*b`, `(a|aa)+$` on a long run of `a`) finish in linear time; the side effect is that an iteration matching the empty string ends the repetition (documented in the guide).
- **`requests`:** a `Session` reuses its libcurl handle, so repeated calls to one host keep their connections.
- **Bytes** are `list<uint8>`, stored packed (one byte per element); `list<int>` would spend 8 bytes per byte.

## Allocator and container experiments

Where the time goes (Time Profiler over the debug suite, 12.6k samples of `lesma`, Dec 2026): LLVM code generation ~27%, process startup ~19% (dyld fixups for the 72 MB binary; `lesma --version` alone takes ~9 ms), malloc/free ~11% (half from LLVM), typechecking ~11% (9.6% of all samples is typechecking the prelude and imports, redone every run), parsing ~3%, lexing ~1.5%. In `--release` builds, LLVM's optimizer and code generator are >95% of a run. Profile with `DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer xcrun xctrace record --template 'Time Profiler' --all-processes ...` on a RelWithDebInfo build. Inside one compile, `lesma run|compile --time-passes` prints LLVM's per-pass report (optimizer and code generator) to stderr, and `--time-trace <file>` writes a Chrome trace (Lesma's phases, every LLVM pass, each worker thread; open it in ui.perfetto.dev).

- **Allocator — mimalloc, on both platforms.** `LESMA_USE_MIMALLOC` links [mimalloc](https://github.com/microsoft/mimalloc) (vcpkg feature `mimalloc`, override mode) into `lesma`, replacing malloc for the whole process, LLVM included; on by default except with `LESMA_SANITIZE_ADDRESS`. With the pinned static LLVM (Dec 2026, interleaved over the suite): Linux release -8.3% / debug -0.6% vs glibc malloc; macOS release -6.6% / debug -8.2% vs the system allocator (with Homebrew's LLVM it had been within noise on macOS). gperftools' tcmalloc (minimal, vcpkg 2.17.2) was tried and not adopted: Linux release -0.5% / debug +8.7%, macOS -2.3% / -2.9%. Google's newer tcmalloc builds only with Bazel and only on Linux.
- **Hash maps — `std::unordered_map` stays.** `absl::flat_hash_map` and `ankerl::unordered_dense` were swapped in for every `std::unordered_map`/`unordered_set` behind one alias and compared interleaved: typecheck + IR build (`CodegenBenchmark/Initialize`) was 1.5% / 2.2% slower, and the debug suite +7.5% (absl, every round) / within noise (ankerl). Hash-table code is only ~4% of samples and the maps are small. Folly's F14 was not tried: Folly brings 25 vcpkg dependencies (Boost, glog, OpenSSL, ...) for the same SwissTable design as Abseil's. absl also seeds its hash per process, which would make any map-ordered IR emission (and so object-cache keys) nondeterministic.
- **Small vectors, arenas, SIMD lexing — not worth it yet.** Vector growth is ~1.6% of samples (mostly LLVM's) and `Type::getFields` 0.3%, so `llvm::SmallVector` / `absl::InlinedVector` / `folly::small_vector` cannot move the suite measurably; Lesma's own allocations are ~5%, spread over `Value`s owned by `unique_ptr`, so a `BumpPtrAllocator` would mean an ownership rewrite for at most a few percent. Lexing is ~1.5% (mostly token allocation), so simdjson-style scanning, simdutf or Highway cannot help until the larger costs above are gone.

The large remaining costs are structural: caching the typechecked prelude across runs, and process startup.

## JIT design and experiments

How `lesma run` compares with the JITs of Swift and Rust (Dec 2026):

- **Swift's immediate mode** (`swift file.swift`, `lib/Immediate`) is an ORC `LLJIT` over JITLink, as here. The standard library is not compiled or linked by the JIT: `libswiftCore.dylib` is loaded. It can compile lazily (`SwiftMaterializationUnit`: every function is a lazy reexport, whose body is lowered from SIL on its first call).
- **Rust** has no LLVM JIT; `rustc_codegen_cranelift` has a JIT mode that needs every dependency as a dylib (std included) and an experimental lazy mode that compiles a function on its first call.
- **Lesma** already has the parts of those designs that pay: the stdlib's code ships prebuilt (objects instead of a dylib, so `lesma compile` links the very same code statically), objects are linked on demand and only for the symbols a program references, and unchanged programs come from the object cache. `lesma run` and `lesma compile` share everything up to the objects, so they cannot drift: crashes, `exit`, SIGPIPE, unresolved C symbols and stack overflow were checked to behave the same in both.

A cold `lesma run` of a one-line program takes ~10 ms: ~3 ms process spawn, ~2.5 ms compiler startup, ~2 ms front end (mostly the prelude), ~1 ms LLVM code generation, ~0.4 ms JIT (creating it 0.1, linking 0.3). The JIT itself is not where the time is. Measured and not adopted:

- **Lazy per-function compilation** (Swift, cg_clif): a debug build already drops everything `main` cannot reach before code generation (internalize + GlobalDCE) and the JIT prunes the stdlib's objects, so only code that is reachable but never executed would be saved, at the price of a stub on every call and objects that differ from `lesma compile`'s.
- **A dylib for the stdlib** (Swift, Rust): at most the ~0.2 ms link of the prelude object, and JIT and AOT would no longer run the same code (weak definitions, type infos and static fields would resolve differently).
- **A slab JITLink allocator** (`MapperJITLinkMemoryManager`): no change (0.31 vs 0.31 ms, 1.42 vs 1.43 ms for 7 objects); linking is graph construction, not `mmap`.
- **Concurrent linking** (`LLJITBuilder::setNumCompileThreads`): 6.2 → 3.6 ms for 15 objects, but 0.42 → 0.50 ms for the usual 2.
- **Warming up the backend on a second thread** while the front end runs (LLVM's first compile in a process costs ~0.7 ms more than its second): -0.5 ms inside the compiler for a one-line program, within noise end to end, and wasted work whenever the object cache hits.
- **FastISel instead of GlobalISel at `-O0`** (AArch64): no measurable difference. **`_Exit` after a JIT run**: none either.

What did pay was code generation on several threads, which was mostly serial (see step 7 of the pipeline).

## WebAssembly: programs, and the compiler in the browser

Two separate things, both built on LLVM's WebAssembly backend and LLD's wasm linker (in the pinned toolchain since revision 2):

**1. `lesma compile --target wasm app.les`** writes `app.wasm`, a standalone module with a 64-bit memory (`wasm64-unknown-emscripten`; Chrome 133+, Firefox 134+, Node 24+, not Safari). `Codegen::useTargetPlatform` selects it before any Codegen exists (the triple is resolved once per process; `Driver::selectTarget`); everything up to the objects is shared with the native targets, object cache and shipped stdlib objects included (their names carry the target, and the build runs `lesma build-stdlib-objects --target wasm` into the same `stdlib-objects/`). `lesma run` cannot run such a program: `node tools/wasm/run.mjs app.wasm [args]` does.

- **Why 64-bit:** `int` is 64 bits and codegen assumes pointer-sized values are too (~180 `getInt64Ty` uses); with a 64-bit memory (the `wasm64` architecture) the data layout is the native targets' LP64, so nothing in codegen is target-specific. The price is Safari.
- **C runtime:** Emscripten's libc, dlmalloc and compiler-rt builtins, in the "standalone" flavour whose only link to the host is WASI. `scripts/build-wasm-runtime.sh` installs the pinned Emscripten SDK (`EMSCRIPTEN_VERSION` in `tools/llvm/toolchain.env`) into `~/.lesma/toolchain/emsdk`, has it build those libraries and copies them to `~/.lesma/toolchain/wasm-runtime-<version>-r<revision>/wasm/`; CMake copies them to `lesma-runtime/wasm/` beside the compiler (`lib/lesma/runtime/wasm` installed), so using the compiler needs no Emscripten. `Codegen::linkWasmExecutable` (`Backend/CodegenWasm.cpp`) links as `emcc -sSTANDALONE_WASM` does: `crt1.o`, the program, `lesma-syscalls.o`, the libraries; 8 MB stack below the data (`--stack-first`, so overflow traps), growable memory. wasi-libc was not an option: it has no wasm build.
- **Signatures:** WebAssembly checks a call's signature against the callee's, and Lesma declares C functions with its 64-bit `int` where C has a 32-bit one (`func extern rand() -> int`, `exit(code: int)`); natively that works by ABI luck, here it would not link. `Codegen::adaptExternsToWasmLibraries` (run on every module at the start of `prepareProgramModules`) reads each called C function's real signature from the runtime archives (`wasmLibrarySignature`) and, where only widths differ, routes calls through a `__lesma_c.<name>` wrapper that converts arguments and result (variadic functions: at each call site). Anything else that does not match is a link error (`--fatal-warnings`). `main` gets a `__main_argc_argv` wrapper returning `i32`, which is what the C runtime calls.
- **Threads:** there are none. `__cpu_count()` is 0 on wasm, which puts the `thread` module's scheduler in cooperative mode (`Scheduler.cooperative`): queued tasks run on the one thread whenever something waits (`join()`, top-level `await`, `Condition.wait`, `isDone()`), and waiting for something no queued task can do is a "deadlock" panic instead of a hang. `async`/`await`, `spawn`, `Channel`, `Mutex` and `parallelMap` all work; nothing runs in parallel. Atomics lower to plain operations (no `atomics` feature).
- **Files:** Emscripten's standalone libc only knows the standard streams. `tools/wasm/syscalls.c` (compiled into the runtime as `lesma-syscalls.o`) defines the path syscalls over four imports of a `lesma` module (`file_open`, `file_remove`, `file_rename`, `file_exists`); reads, writes and seeks then use WASI's `fd_*` like stdout does.
- **Host:** `tools/wasm/runtime.mjs` (`runProgram`) implements those imports for browsers and Node: WASI with 64-bit pointers (BigInt), stdin/stdout/stderr callbacks, files in memory (`MemoryFiles`) or whatever store the host passes (`run.mjs` uses the real disk). A trap (stack overflow, bad pointer) is reported as exit code 134 with a reason.
- **Tests:** `LESMA_TEST_WASM=1 ./scripts/run_tests.sh` compiles every test with `--target wasm` and runs it in Node; ctest's `test_lesma_sources_wasm` when the runtime and Node 24+ are there. All success and failure tests pass (`tests/lesma/wasm-skip.txt` lists exceptions; empty). `func extern "lib"` libraries do not exist for wasm: calling into one is an undefined symbol at link time.

**2. The compiler in the browser** (`scripts/build-web.sh`, output in `build/Web/dist`, `--install` copies it to `tools/docs/public/lesma` for the playground): the same CLI built by Emscripten as `lesma.js` + `lesma.wasm` (wasm32, so it runs everywhere, although the programs it produces need memory64).

- The script builds LLVM + LLD for Emscripten once (`~/.lesma/toolchain/llvm-<version>-r<revision>-Emscripten-wasm32`: WebAssembly backend only, `MinSizeRel`, no threads, `-fwasm-exceptions` because Lesma throws and LLD's crash recovery uses `setjmp`, which must be compiled the same way), then the compiler with vcpkg's `wasm32-emscripten` triplet (`-DLLVM_DIR`/`-DLLD_DIR` point at that LLVM; no mimalloc, LSP or tests).
- Under `__EMSCRIPTEN__` the only target is `Wasm`, there is no JIT (`lesma run` reports it), the directories normally found beside the executable are under `/lesma` on the virtual disk (`Codegen::directoryBesideCompiler`), and the compiler build identity is a constant.
- `tools/wasm/build-sysroot.mjs` makes that virtual disk (`lesma-sysroot.bin` + `.json`): the wasm C runtime, and the stdlib's objects compiled by running the just-built web compiler in Node, so they are the ones it would build.
- `tools/wasm/compiler.mjs` (`loadCompiler`, `Compiler.compile/format/run`) drives it: the module is compiled once and **every call gets a fresh instance** (the CLI exits with `_Exit` and keeps process-wide state; a new instance costs milliseconds and cannot leak). `LESMA_NO_CACHE=1`: nothing outlives an instance. `tools/wasm/lesma-web.mjs` is the same thing as a command line over the real disk (NODEFS), which is how the suite tests it: `LESMA_TEST_WASM=1 ./scripts/run_tests.sh tools/wasm/lesma-web.mjs`.
- **Playground:** `tools/wasm/playground-worker.mjs` is a module worker (compile, then run, streaming output in batches); `tools/docs/app/playground/services/api/local.ts` talks to it (`LocalClient`, the playground's only way to run a program) and stops a program that runs over 30 s by terminating the worker. There is no server fallback: a browser without memory64 (Safari) or a site built without `public/lesma` gets an error message on Run. The LSP (hover, diagnostics while typing) still needs the server.

## Docs site (`tools/docs`)

Fumadocs (Vite + React Router, prerendered SPA). Content is MDX under `content/docs` in four sections whose order is each directory's `meta.json`: `getting-started`, `language`, `guides` (shown as "Standard Library") and `tooling`.

- **Every ```` ```les ```` block is a complete program.** `lib/rehype-runnable-examples.ts` wraps each in `<RunnableExample>` (`app/components/runnable-example.tsx`), which adds a Run button that compiles and runs it in the page through the playground's `LocalClient`. A block that cannot run alone (one file of a multi-file example, a program that reads input, code that is wrong on purpose) is ```` ```les nocheck ````: plain code, no button.
- **`bun run examples:check`** (`scripts/check-examples.py`, `LESMA=<compiler>`; default `build/Debug/lesma`) runs every such block with `lesma run` and fails if one does not exit 0. Run it after changing the language, the stdlib or a page: stale examples were a quarter of the old site.
- The home page (`app/routes/home.tsx`) shows the programs in `content/home/*.mdx` (a second collection, one code block per file), so they are highlighted, runnable and checked like the docs'.
- Colors are Fumadocs' variables overridden in `app/app.css`: the logo's teal as the only accent.
- Writing: plain second person, short pages that lead with what the reader learns, small examples with their real output in a ```` ```text ```` block, tables for reference material, no `category` frontmatter. Users never see `cstr` outside the FFI page.

## Testing on Linux from macOS

CI only builds on macOS, so check Linux-specific changes (linking, the LLD shim, libc differences) locally with Apple's `container` (Apple silicon, macOS 26+):

```bash
brew install container && container system start   # once; the first start installs a kernel
scripts/linux.sh image                              # once, and after editing tools/linux/Containerfile
scripts/linux.sh toolchain                          # once: the pinned static LLVM/LLD (+ compiler-rt builtins) for Linux
scripts/linux.sh test                               # build in the container, run the suite (JIT)
LESMA_TEST_FILTER=closure scripts/linux.sh test     # the usual test env vars pass through
scripts/linux.sh test asan                          # ASan/LSan build; also: release
scripts/linux.sh unit                               # gtest binary; scripts/linux.sh shell for a shell
```

The image (`tools/linux/Containerfile`: Debian bookworm, LLVM/LLD from apt.llvm.org) holds only the toolchain; once `toolchain` has built the pinned LLVM into the `lesma-linux-toolchain` volume, builds use it instead of apt's (as on macOS), and the Linux compiler links libstdc++/libgcc statically, so it needs only glibc; the repository is mounted at `/src`, so runs always see the working tree. It works from a git worktree too: the vcpkg submodule's commit and git directory are resolved on the host and mounted, since a worktree's `vcpkg/.git` points outside the checkout. Build trees (`/build/<config>`) and a Linux vcpkg checkout with its binary cache live in the `lesma-linux-build` and `lesma-linux-vcpkg` volumes, so rebuilds are incremental. `LESMA_LINUX_CPUS` / `LESMA_LINUX_MEMORY` (default: half the Mac's RAM, at most 32G) size the VM, and `LESMA_LINUX_JOBS` the build parallelism (default: one job per 1.5G, since the VM has no swap).

## Memory and leak checking

The project uses **AddressSanitizer (ASan)** and **LeakSanitizer (LSan)** for memory error and leak detection. These work on **macOS (including Apple Silicon)** and Linux with Clang; no Valgrind is required on macOS.

- **Recommended on all platforms (including Apple Silicon):** Build with the **Debug_Asan** preset and run the test suite. Any leak or use-after-free will be reported when the process exits or when it occurs.
  ```bash
  cmake --preset Debug_Asan
  cmake --build --preset Debug_Asan
  ASAN_OPTIONS=detect_container_overflow=0 ./scripts/run_tests.sh build/Debug_Asan/lesma
  ```
  (On macOS with system LLVM, `ASAN_OPTIONS=detect_container_overflow=0` avoids a false positive in LLVM’s static initializers. CI sets this automatically.) Or with ctest (when `LESMA_BUILD_TESTS` is ON): `ctest --test-dir build/Debug_Asan --output-on-failure`.

- **When ASan points at a crash or bad stack frame:** Use **`lldb`** to get a precise backtrace, inspect the crashing instruction, and check the live values/types that reached codegen or runtime. A typical flow is:
  ```bash
  lldb -- build/Debug_Asan/lesma run tests/lesma/success/list_methods_alias_copy.les
  ```
  Then use `run`, `bt`, `frame variable`, and `up` / `down`. This is usually worth doing after sanitizer output narrows the failing path, especially for recursive specialization bugs, invalid LLVM values, or crashes that happen before ASan can explain ownership clearly.

- **Option without presets:** Configure with `-DLESMA_SANITIZE_ADDRESS=ON` and `-DCMAKE_BUILD_TYPE=Debug`, then build and run the same tests.

- **macOS only — quick leak check:** You can run Apple’s `leaks` tool on any built binary (no recompile needed):
  ```bash
  leaks --atExit -- build/Debug/lesma run tests/lesma/success/hello.les
  ```

- **Valgrind:** Valgrind does **not** support Apple Silicon reliably (experimental builds can crash). On **Linux** you can optionally run the test suite under Valgrind for extra coverage:
  ```bash
  valgrind --leak-check=full --error-exitcode=1 ./scripts/run_tests.sh build/Debug/lesma
  ```
  CI runs a **Memory (ASan)** job on both `ubuntu-latest` and `macos-latest` using the Debug_Asan preset; fix any sanitizer failures before merging.

---

## IDE / clangd (VS Code, Cursor, etc.)

CMake sets `CMAKE_EXPORT_COMPILE_COMMANDS ON`, but the database is written under your **build directory** (e.g. `build/Debug/compile_commands.json`), not the repo root. **clangd** only auto-discovers it if you symlink it to the root or configure a path.

- The repo includes **`.clangd`** pointing at `build/Debug` for the default CMake preset. After `cmake --preset Debug` (and at least one build so targets exist), **reload the window** or restart clangd so it picks up flags (LLVM, vcpkg, lsp-framework includes).
- If you use another build folder, edit `.clangd`’s `CompilationDatabase` or run:  
  `ln -sf build/Debug/compile_commands.json compile_commands.json`  
  (root `compile_commands.json` is gitignored.)
- Spurious **`module_odr_violation_*`** diagnostics in system headers on macOS are suppressed in `.clangd`; they are a known libc++/clangd interaction, not Lesma bugs.
- **Namespace note:** Lesma’s document store lives in `lesma::lsp_srv` so it does not nest a `lsp` namespace beside the global **`::lsp`** types from lsp-framework.

---

## C++ style

The codebase follows consistent C++ style. Respect it when editing.

- **Consult the source of truth first:** Before writing or editing any C++ code, read the repo-root **`.clang-format`** and **`.clang-tidy`** and follow those files as the authoritative style/lint configuration for the current change. Do not rely on memory or generic LLVM/C++ habits when the project config says otherwise.
- **Formatting and lint:** `.clang-format` and `.clang-tidy` define formatting and many clang-tidy checks (e.g. `modernize-*`, `readability-*`, `cppcoreguidelines-*`). Naming: `camelBack` for variables/functions/parameters/members, `CamelCase` for classes/enums, `UPPER_CASE` for global constants. Integer literal suffixes are uppercase (e.g. `0U`).
- **No anonymous namespaces:** Do not add helpers in anonymous namespaces. They are easy to add without checking how similar logic is already organized on the relevant class, and they drift from project conventions. Put file-local helpers on the owning class as **private** members (use `static` when the helper does not need `this`). Before adding any helper, search the codebase for an existing place to extend.
- **Helpers in classes:** Prefer **private methods** on the class over free functions at namespace scope. When a helper is only used by one class, add it as a private member so the style stays consistent and the API is clearer.
- **Includes:** Include order and grouping follow `.clang-format` (e.g. standard library, then LLVM, then project `liblesma/`).

---

## Summary

- **Pipeline:** Source → Lexer → Parser → Typecheck (each import once) → Codegen (imports linked into one module; the stdlib's objects ship with the compiler) → object cache / parallel codegen → ORC JIT or LLD.
- **Object cache:** `~/.lesma/cache` (`LESMA_CACHE_DIR`); set `LESMA_NO_CACHE=1` when timing cold compiles (the stdlib's objects shipped beside the compiler are still used).
- **Build profiles:** debug by default for `run` and `compile`, and `--release` for optimized builds (as Cargo); there are no `-O` flags. The benchmark suite passes `--release`.
- **Buffer IDs:** LLVM `SourceMgr` uses 1-based buffer IDs; use `getNumBuffers()` as the ID for the last-added buffer; store `AddNewSourceBuffer()`’s return value for the main file in error reporting.
- **Build:** CMake (presets use the in-tree vcpkg toolchain); build the `lesma` target.
- **LLVM 23 API notes:** `BasicBlock::getTerminator()` now asserts on unterminated blocks; use `hasTerminator()` for checks or `getTerminatorOrNull()` when a nullable pointer is needed. `TargetRegistry::lookupTarget` takes an `llvm::Triple`, not a string.
- **Validation:** Always run `scripts/run_tests.sh <path-to-lesma>` and ensure 0 failures.
- **Wall-clock benchmark:** With `LESMA_BUILD_BENCHMARKS`, `./build/Debug/benchmark suite … --json-out` / `--vega-lite-out`; timings in JSON are **milliseconds**; SVG via `npx -p vega-lite vl2svg suite.vl.json > chart.svg`.
- **Memory:** Use the **Debug_Asan** preset (AddressSanitizer + LeakSanitizer) on macOS and Linux; Valgrind is Linux-only and not supported on Apple Silicon.
- **C++ style:** Follow `.clang-format` and `.clang-tidy`; no anonymous namespaces—use private (static) class members instead of anonymous-namespace helpers.
