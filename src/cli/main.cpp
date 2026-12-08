#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>

#include "CLI/CLI.hpp"

#include "liblesma/Common/LesmaVersion.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/Driver.h"
#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Driver/ProjectManifest.h"
#include "liblesma/Driver/TestRunner.h"
#include "liblesma/Package/PackageError.h"
#include "liblesma/Package/ProjectPackages.h"
#ifdef LESMA_HAS_LSP
#include "lsp/LspServer.h"
#include "lsp/WorkspaceLesFiles.h"
#endif

using namespace lesma;

namespace {

// `lesma compile src/app.les` -> `./app` (`./app.wasm` for WebAssembly). A source without an
// extension gets `.out` appended so the default can never overwrite the input file.
auto defaultExecutableName(const std::string& sourceFile, bool wasm) -> std::string {
  std::filesystem::path const source(sourceFile);
  std::string const stem = source.stem().string();
  if (wasm) {
    return (stem.empty() ? "a" : stem) + ".wasm";
  }
  if (stem.empty()) {
    return "a.out";
  }
  return source.has_extension() ? stem : stem + ".out";
}

// Leave without running static destructors: on Linux they double-free after LLVM's own teardown
// (`lesma --version` aborted with "double free detected"), and the Driver has already called
// llvm::llvm_shutdown().
[[noreturn]] auto exitNow(int exitCode) -> void {
  std::fflush(stdout);
  std::fflush(stderr);
  std::_Exit(exitCode);
}

// Progress of the package manager: stderr, so a program's own output stays clean.
auto printPackageNotice(const std::string& line) -> void {
  std::fflush(stdout);
  fmt::print(stderr, "{}\n", line);
  std::fflush(stderr);
}

auto parseDebugFlags(const std::vector<std::string>& debugOptions) -> Debug {
  Debug flags = Debug::NONE;
  for (const auto& opt : debugOptions) {
    if (opt == "lexer") {
      flags |= Debug::LEXER;
    } else if (opt == "ast") {
      flags |= Debug::AST;
    } else if (opt == "ir") {
      flags |= Debug::IR;
    } else if (opt == "all") {
      flags = Debug::ALL;
    }
  }
  return flags;
}

auto parseCli(int argc, char** argv) -> std::unique_ptr<CLIOptions> {
  // `lesma run app.les -v x`: everything after the source file belongs to the program, even
  // what looks like a compiler option, so it is split off before CLI11 sees it. A project
  // (`lesma run`, `lesma run <dir>`) names no source file, so there `--` starts the program's
  // arguments: `lesma run --release -- -v x`. A `--` right after the source file is that same
  // separator, not an argument (`lesma run app.les -- a` passes `a`).
  std::vector<std::string> programArgs;
  if (argc > 2 && std::string_view(argv[1]) == "run") {
    for (int i = 2; i < argc; ++i) {
      std::string_view const arg(argv[i]);
      if (arg.ends_with(".les") || arg == "--") {
        int const end = arg == "--" ? i : i + 1;
        int first = i + 1;
        if (arg != "--" && first < argc && std::string_view(argv[first]) == "--") {
          ++first;
        }
        programArgs.assign(argv + first, argv + argc);
        argc = end;
        break;
      }
    }
  }
  // `--color=auto|always|never` (or `--color X`) applies to every subcommand and to what is
  // printed before CLI11 runs, so it is taken here; the program's own arguments are already split
  // off.
  std::vector<char*> withoutColor(argv, argv + 1);
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (arg == "--") {
      withoutColor.insert(withoutColor.end(), argv + i, argv + argc);
      break;
    }
    if (arg != "--color" && !arg.starts_with("--color=")) {
      withoutColor.push_back(argv[i]);
      continue;
    }
    arg = arg == "--color" ? (i + 1 < argc ? std::string_view(argv[++i]) : "") : arg.substr(8);
    if (auto choice = TerminalColor::parseChoice(arg)) {
      TerminalColor::choose(*choice);
    } else {
      lesma::print(LogType::ERROR, "--color: {} is not one of auto, always, never\n", arg);
      exitNow(1);
    }
  }
  argc = static_cast<int>(withoutColor.size());
  argv = withoutColor.data();
  // `-d` takes any number of values, which made it swallow what followed (`lesma run -d ir
  // app.les` read the file as a value): its values are taken here, only as long as they are
  // debug options, and CLI11 sees a plain flag.
  std::vector<std::string> debug;
  bool debugRequested = false;
  std::vector<char*> arguments(argv, argv + argc);
  if (argc > 1 && (std::string_view(argv[1]) == "run" || std::string_view(argv[1]) == "compile")) {
    auto isDebugValue = [](std::string_view value) -> bool {
      return value == "lexer" || value == "ast" || value == "ir" || value == "all";
    };
    arguments.assign(argv, argv + 2);
    for (int i = 2; i < argc; ++i) {
      std::string_view const arg(argv[i]);
      if (arg == "--") {
        arguments.insert(arguments.end(), argv + i, argv + argc);
        break;
      }
      if (arg.starts_with("--debug=")) {
        debugRequested = true;
        size_t start = std::string_view("--debug=").size();
        while (start <= arg.size()) {
          size_t const comma = std::min(arg.find(',', start), arg.size());
          if (comma > start) {
            debug.emplace_back(arg.substr(start, comma - start));
          }
          start = comma + 1;
        }
        continue;
      }
      if (arg != "-d" && arg != "--debug") {
        arguments.push_back(argv[i]);
        continue;
      }
      debugRequested = true;
      while (i + 1 < argc && isDebugValue(argv[i + 1])) {
        debug.emplace_back(argv[++i]);
      }
    }
    for (const std::string& value : debug) {
      if (!isDebugValue(value)) {
        lesma::print(LogType::ERROR, "--debug: {} is not one of lexer, ast, ir, all\n", value);
        exitNow(1);
      }
    }
    argc = static_cast<int>(arguments.size());
    argv = arguments.data();
  }
  std::vector<std::filesystem::path> fmtPaths;
  bool timer = false;
  std::string output; // default: see defaultExecutableName()
  std::string file;
  int formatWidth = 100;
  // Two build profiles, as Cargo has: debug (unoptimized, fastest to compile; the default for
  // `run` and `compile`) and `--release` (fully optimized).
  bool release = false;
  bool emitDebugInfo = false;
  bool suppressWarnings = false;
  bool dependencyWarnings = false;
  bool arcDebug = false;
  bool arcTrace = false;
  bool timePasses = false;
  std::string timeTraceFile;
  std::string target;

  CLI::App app{"Lesma programming language", "lesma"};
  app.set_version_flag("-v,--version", LESMA_VERSION, "Print the Lesma version");
  app.set_help_all_flag("-s,--subcommands", "Expand help to show subcommand flags and options");
  std::string colorUnused; // --color is parsed above; declared for --help
  app.add_option("--color", colorUnused,
                 "Color the compiler's messages: auto (when the stream is a terminal and NO_COLOR "
                 "is unset; the default), always or never");

  CLI::App* run = app.add_subcommand("run", "Run source code");
  CLI::App* compile = app.add_subcommand("compile", "Compile source code");
  CLI::App* fmt = app.add_subcommand("fmt", "Format Lesma source files");
  CLI::App* test = app.add_subcommand("test", "Run the tests (@test functions) under a directory");
  std::vector<std::filesystem::path> testPaths;
  std::string testFilter;
  unsigned testJobs = 0;
  unsigned testTimeoutMs = 5000;
  test->add_option("paths", testPaths,
                   "Files and directories with tests (default: the current directory; files Git "
                   "ignores are left out)")
      ->expected(0, -1);
  test->add_option("-t,--filter", testFilter, "Run only the tests whose name contains this text");
  test->add_option("-j,--jobs", testJobs, "Test files run at once (default: one per processor)");
  test->add_option("--timeout", testTimeoutMs,
                   "Milliseconds a test may run before it is stopped and fails (0: no limit)")
      ->default_val(5000);
  // Editors start this one: the language server lives in the compiler, so the two always agree.
  CLI::App* lsp = app.add_subcommand("lsp", "Run the language server (LSP over stdin/stdout)");
  // Run by the build after linking the compiler (hidden: an empty group).
  CLI::App* stdlibObjects =
      app.add_subcommand("build-stdlib-objects", "Compile the stdlib's objects")->group("");
  std::string stdlibObjectDir;
  stdlibObjects->add_option("dir", stdlibObjectDir, "Output directory")->required();
  stdlibObjects->add_option("--target", target, "Target platform");
  // The package manager: each works on the project found as `lesma run` finds it (the nearest
  // les.jsonc at or above the current directory).
  constexpr const char* packagesGroup = "Packages";
  CLI::App* init =
      app.add_subcommand("init", "Create a project: les.jsonc and main.les")->group(packagesGroup);
  std::string initDir = ".";
  bool initLib = false;
  init->add_option("dir", initDir, "Directory (default: the current one)");
  CLI::App* add = app.add_subcommand("add", "Add a dependency: owner/repo[@X.Y.Z] from GitHub, "
                                            "or --path <dir>")
                      ->group(packagesGroup);
  std::string addSpec;
  std::string addPath;
  std::string addAs;
  bool addDev = false;
  add->add_option("package", addSpec,
                  "GitHub repository owner/repo, optionally @X.Y.Z (a minimum; default: the "
                  "newest release)");
  add->add_option("--path", addPath, "A package directory instead of a GitHub repository");
  add->add_option("--as", addAs,
                  "The name files import it by (default: the repository's name, with - and . "
                  "as _)");
  CLI::App* remove =
      app.add_subcommand("remove", "Remove a dependency from les.jsonc")->group(packagesGroup);
  std::string removeName;
  remove->add_option("name", removeName, "The dependency's name in les.jsonc")->required();
  CLI::App* update = app.add_subcommand("update", "Move dependencies to the newest version on "
                                                  "their compatibility line")
                         ->group(packagesGroup);
  std::vector<std::string> updateNames;
  update->add_option("names", updateNames, "Dependencies to update (default: all)");
  CLI::App* install = app.add_subcommand("install", "Download the packages les.lock names "
                                                    "(resolving first if it is out of date)")
                          ->group(packagesGroup);
  app.require_subcommand();

  // Without a source file, `run` and `compile` build the project of the current directory (the
  // nearest les.jsonc, as `cargo run` and `npm start`); see ProjectManifest::forInput.
  constexpr const char* INPUT_HELP =
      "Lesma source file, or a project: a directory with a les.jsonc, or the les.jsonc itself "
      "(default: the les.jsonc of the current directory or the nearest parent that has one)";
  run->add_option("file", file, INPUT_HELP);
  run->footer("Program arguments follow -- (lesma run -- a b, lesma run app.les -- a b); after a "
              "source file the -- is optional (lesma run app.les a b).");
  compile->add_option("file", file, INPUT_HELP);
  fmt->add_option("paths", fmtPaths, "Files or directories to format")->expected(0, -1);
  compile->add_option("-o,--output", output,
                      "Output executable (default: the source file name without its extension, in "
                      "the current directory; for a project, build/<name> beside its les.jsonc)");
  compile->add_option("--target", target,
                      "Build for another platform: wasm (a WebAssembly module with a 64-bit "
                      "memory that needs only WASI; run it with tools/wasm/run.mjs)");
  fmt->add_option("-w,--width", formatWidth, "Doc layout ribbon width")->check(CLI::PositiveNumber);
  // add_flag(bool&) uses lexical_cast on flag values; it fails with "--timer = true" on CLI11 2.6.
  auto addFlag = [](CLI::App* sub, const std::string& name, bool& target,
                    const std::string& description) -> void {
    sub->add_flag_callback(name, [&target]() -> void { target = true; }, description);
  };
  addFlag(init, "--lib", initLib, "A library: src/lib.les and \"lib\" instead of main.les");
  addFlag(add, "--dev", addDev, "Add to devDependencies");
  ProjectPackages::Options packageOptions;
  for (CLI::App* sub : {run, compile, add, remove, update, install}) {
    addFlag(sub, "--frozen", packageOptions.frozen,
            "Never change les.lock: an out-of-date lockfile is an error (for CI)");
    addFlag(sub, "--offline", packageOptions.offline,
            "Never use the network: use only packages already in the package store");
  }
  bool debugFlagUnused = false; // -d is parsed above; declared for --help
  bool testMode = false;
  // What `lesma test` runs each test file with (hidden: an empty group).
  run->add_flag_callback(
         "--test-mode", [&testMode]() -> void { testMode = true; },
         "Run the file's tests after its top-level code")
      ->group("");
  addFlag(test, "--release", release, "Run the tests in an optimized build");
  for (CLI::App* sub : {run, compile}) {
    addFlag(sub, "--release", release,
            "Optimized build (default: debug, unoptimized and fastest to compile)");
    addFlag(sub, "-g,--debug-info", emitDebugInfo,
            "Emit LLVM debug metadata (use with -d ir to print; compile also emits DWARF, best "
            "without --release)");
    addFlag(sub, "--no-warnings", suppressWarnings, "Do not print compiler warnings");
    addFlag(sub, "--dependency-warnings", dependencyWarnings,
            "Also print warnings in the files of the project's dependencies (path dependencies "
            "included; hidden by default)");
#ifndef NDEBUG
    addFlag(sub, "--arc-debug", arcDebug,
            "Emit debug-only ARC live-object diagnostics in generated code");
    sub->add_flag_callback(
        "--arc-trace",
        [&arcTrace, &arcDebug]() -> void {
          arcTrace = true;
          arcDebug = true;
        },
        "Emit verbose ARC retain/release/alloc/free trace lines in generated code");
#endif
    addFlag(sub, "--time-passes", timePasses, "Print how long each LLVM pass took (stderr)");
    sub->add_option("--time-trace", timeTraceFile,
                    "Write a Chrome trace of the compile (phases and LLVM passes, every thread) "
                    "to this file; open it in ui.perfetto.dev");
    addFlag(sub, "-d,--debug", debugFlagUnused,
            "Print compiler stages: any of lexer, ast, ir, all after it (default: all), e.g. "
            "-d ir or -d lexer ast");
    addFlag(sub, "-t,--timer", timer, "Enable compiler timer");
  }

  try {
    app.parse(argc, argv);
  } catch (const CLI::ParseError& e) {
    // Bare `lesma`: show the help instead of a parse error.
    // Help text contains `{...}` (e.g. option choices), so it must not be used as a format string.
    if (app.get_subcommands().empty() && argc == 1) {
      lesma::print("{}", app.help());
      exitNow(0);
    }
    exitNow(app.exit(e));
  }

  if (init->parsed() || add->parsed() || remove->parsed() || update->parsed() ||
      install->parsed()) {
    try {
      if (init->parsed()) {
        ProjectPackages::init(std::filesystem::absolute(initDir), initLib, printPackageNotice);
        exitNow(0);
      }
      std::optional<std::filesystem::path> const manifestPath =
          ProjectManifest::find(std::filesystem::current_path());
      if (!manifestPath) {
        throw ProjectManifestError(
            fmt::format("no {} in {} or its parent directories; create one with lesma init",
                        ProjectManifest::FILE_NAME, std::filesystem::current_path().string()));
      }
      ProjectPackages packages(*manifestPath, packageOptions, printPackageNotice);
      if (add->parsed()) {
        if (addPath.empty() == addSpec.empty()) {
          throw PackageError(PackageErrorKind::Invalid,
                             "lesma add takes a GitHub repository (owner/repo[@X.Y.Z]) or "
                             "--path <dir>, not both");
        }
        if (!addPath.empty()) {
          packages.addPath(std::filesystem::absolute(addPath), addAs, addDev);
        } else {
          packages.addGitHub(addSpec, addAs, addDev);
        }
      } else if (remove->parsed()) {
        packages.remove(removeName);
      } else if (update->parsed()) {
        packages.update(updateNames);
      } else {
        packages.install();
      }
    } catch (const ProjectManifestError& e) {
      lesma::print(LogType::ERROR, "{}\n", e.what());
      exitNow(1);
    } catch (const PackageError& e) {
      lesma::print(LogType::ERROR, "{}\n", e.what());
      exitNow(1);
    }
    exitNow(0);
  }

  // Default to "all" when -d is specified without arguments
  if (debugRequested && debug.empty()) {
    debug.emplace_back("all");
  }

  if (fmt->parsed() && fmtPaths.empty()) {
    fmtPaths.emplace_back(std::filesystem::current_path());
  }
  for (auto& path : fmtPaths) {
    path = std::filesystem::absolute(path);
  }

  // `run`/`compile` on a project: its les.jsonc names the entry file and the executable, and its
  // dependencies are what `import <name>` finds. A source file inside a project resolves its
  // imports through that project too.
  std::shared_ptr<const PackageGraph> packages;
  if (run->parsed() || compile->parsed()) {
    try {
      if (auto manifest = ProjectManifest::forInput(file, std::filesystem::current_path())) {
        packages =
            ProjectPackages::graphForBuild(manifest->path, packageOptions, printPackageNotice);
        file = manifest->entry.string();
        // A project's executable goes to its build directory, wherever the compiler is run.
        if (output.empty() && compile->parsed()) {
          std::filesystem::path executable = manifest->defaultExecutablePath();
          if (!target.empty()) {
            executable += ".wasm";
          }
          std::error_code ec;
          std::filesystem::create_directories(executable.parent_path(), ec);
          if (ec) {
            throw ProjectManifestError(fmt::format(
                "cannot create {}: {}", executable.parent_path().string(), ec.message()));
          }
          output = executable.string();
        }
      } else {
        // A source file inside a project resolves its imports through that project.
        std::optional<std::filesystem::path> const manifestPath =
            ProjectManifest::find(std::filesystem::absolute(file).parent_path());
        if (manifestPath) {
          packages =
              ProjectPackages::graphForBuild(*manifestPath, packageOptions, printPackageNotice);
        }
      }
      if (packages != nullptr && !suppressWarnings) {
        for (const auto& package : packages->allPackages()) {
          if (package.get() != &packages->root() && !dependencyWarnings) {
            continue; // a dependency's manifest is its author's business, like its code
          }
          for (const std::string& field : package->manifest.unknownFields) {
            lesma::print(LogType::WARNING, "{}: unknown field \"{}\" is ignored\n",
                         package->manifest.path.string(), field);
          }
        }
      }
    } catch (const PackageError& e) {
      lesma::print(LogType::ERROR, "{}\n", e.what());
      exitNow(1);
    } catch (const ProjectManifestError& e) {
      lesma::print(LogType::ERROR, "{}\n", e.what());
      if (file.empty() && !ProjectManifest::find(std::filesystem::current_path())) {
        lesma::print("Pass a source file (lesma {0} app.les) or create a les.jsonc; see lesma {0} "
                     "--help.\n",
                     run->parsed() ? "run" : "compile");
      }
      exitNow(1);
    }
  }

  return std::make_unique<CLIOptions>(CLIOptions{
      .command = fmt->parsed()             ? CliCommand::Fmt
                 : test->parsed()          ? CliCommand::Test
                 : lsp->parsed()           ? CliCommand::Lsp
                 : stdlibObjects->parsed() ? CliCommand::BuildStdlibObjects
                 : run->parsed()           ? CliCommand::Run
                                           : CliCommand::Compile,
      .file = file.empty() ? std::string{} : std::filesystem::absolute(file).string(),
      .output = stdlibObjects->parsed() ? std::filesystem::absolute(stdlibObjectDir).string()
                : output.empty()        ? defaultExecutableName(file, !target.empty())
                                        : output,
      .fmtPaths = std::move(fmtPaths),
      .debug = debug,
      .timer = timer,
      .jit = run->parsed(),
      .formatWidth = formatWidth,
      .release = release,
      .emitDebugInfo = emitDebugInfo,
      .suppressWarnings = suppressWarnings,
      .dependencyWarnings = dependencyWarnings,
      .arcDebug = arcDebug,
      .arcTrace = arcTrace,
      .timePasses = timePasses,
      .timeTraceFile = timeTraceFile,
      .programArgs = std::move(programArgs),
      .target = target,
      .testMode = testMode,
      .testPaths = std::move(testPaths),
      .testFilter = testFilter,
      .testJobs = testJobs,
      .testTimeoutMs = testTimeoutMs,
      .packages = std::move(packages),
  });
}

} // namespace

auto main(int argc, char** argv) -> int {
  // CLI Parsing
  auto options = parseCli(argc, argv);
  if (options->command == CliCommand::Fmt) {
    exitNow(Driver::formatPaths(options->fmtPaths, options->formatWidth));
  }
  if (options->command == CliCommand::Test) {
    TestOptions testOptions{
        .paths = options->testPaths,
        .filter = options->testFilter,
        .release = options->release,
        .jobs = options->testJobs,
        .timeoutMs = options->testTimeoutMs,
        .listGitFiles = nullptr,
    };
#ifdef LESMA_HAS_LSP
    testOptions.listGitFiles = [](const std::string& directory) {
      return lsp_srv::tryListLesFilesInGitWorkTree(directory);
    };
#endif
    exitNow(TestRunner(std::move(testOptions)).run());
  }
  if (options->command == CliCommand::Lsp) {
#ifdef LESMA_HAS_LSP
    int const exitCode = lsp_srv::runLanguageServer();
#else
    lesma::print(LogType::ERROR, "this lesma was built without the language server (configure "
                                 "with -DLESMA_BUILD_LSP=ON)\n");
    int const exitCode = 1;
#endif
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(exitCode);
  }
  if (options->command == CliCommand::BuildStdlibObjects) {
    exitNow(Driver::buildStdlibObjects(options->output, options->target));
  }

  auto debugFlags = parseDebugFlags(options->debug);
  auto driverOptions = std::make_unique<Options>(Options{
      .sourceType = SourceType::FILE,
      .source = options->file,
      .debug = debugFlags,
      .outputFilename = options->output,
      .timer = options->timer,
      .implicitFilePath = "",
      .profile = options->release ? BuildProfile::Release : BuildProfile::Debug,
      .emitDebugInfo = options->emitDebugInfo,
      .suppressWarnings = options->suppressWarnings,
      .dependencyWarnings = options->dependencyWarnings,
      .arcDebug = options->arcDebug,
      .arcTrace = options->arcTrace,
      .timePasses = options->timePasses,
      .timeTraceFile = options->timeTraceFile,
      .programArgs = options->programArgs,
      .target = options->target,
      .testMode = options->testMode,
      .packages = options->packages,
  });
  exitNow(options->jit ? Driver::run(std::move(driverOptions))
                       : Driver::compile(std::move(driverOptions)));
}