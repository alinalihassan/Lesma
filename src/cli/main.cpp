#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "CLI/CLI.hpp"

#include "liblesma/Common/LesmaVersion.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/Driver.h"
#include "liblesma/Driver/ProjectManifest.h"

using namespace lesma;

namespace {

// `lesma compile src/app.les` -> `./app`. A source without an extension gets `.out` appended so
// the default can never overwrite the input file.
auto defaultExecutableName(const std::string& sourceFile) -> std::string {
  std::filesystem::path const source(sourceFile);
  std::string const stem = source.stem().string();
  if (stem.empty()) {
    return "a.out";
  }
  return source.has_extension() ? stem : stem + ".out";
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
  std::vector<std::string> debug;
  std::vector<std::filesystem::path> fmtPaths;
  bool runTimer = false;
  bool compileTimer = false;
  std::string output; // default: see defaultExecutableName()
  std::string file;
  int formatWidth = 100;
  // Two build profiles, as Cargo has: debug (unoptimized, fastest to compile; the default for
  // `run` and `compile`) and `--release` (fully optimized).
  bool release = false;
  bool emitDebugInfo = false;
  bool suppressWarnings = false;
  bool arcDebug = false;
  bool arcTrace = false;
  bool timePasses = false;
  std::string timeTraceFile;

  CLI::App app{"Lesma programming language", "lesma"};
  app.set_version_flag("-v,--version", LESMA_VERSION, "Print the Lesma version");
  app.set_help_all_flag("-s,--subcommands", "Expand help to show subcommand flags and options");

  CLI::App* run = app.add_subcommand("run", "Run source code");
  CLI::App* compile = app.add_subcommand("compile", "Compile source code");
  CLI::App* fmt = app.add_subcommand("fmt", "Format Lesma source files");
  // Run by the build after linking the compiler (hidden: an empty group).
  CLI::App* stdlibObjects =
      app.add_subcommand("build-stdlib-objects", "Compile the stdlib's objects")->group("");
  std::string stdlibObjectDir;
  stdlibObjects->add_option("dir", stdlibObjectDir, "Output directory")->required();
  app.require_subcommand();

  auto addDebugOption = [&](CLI::App* sub) -> CLI::Option* {
    return sub->add_option("-d,--debug", debug, "Debug options: lexer, ast, ir, all (default: all)")
        ->expected(0, -1)
        ->check(CLI::IsMember({"lexer", "ast", "ir", "all"}));
  };
  // Without a source file, `run` and `compile` build the project of the current directory (the
  // nearest les.json, as `cargo run` and `npm start`); see ProjectManifest::forInput.
  constexpr const char* INPUT_HELP =
      "Lesma source file, or a project: a directory with a les.json, or the les.json itself "
      "(default: the les.json of the current directory or the nearest parent that has one)";
  run->add_option("file", file, INPUT_HELP);
  run->footer("Program arguments follow -- (lesma run -- a b, lesma run app.les -- a b); after a "
              "source file the -- is optional (lesma run app.les a b).");
  compile->add_option("file", file, INPUT_HELP);
  fmt->add_option("paths", fmtPaths, "Files or directories to format")->expected(0, -1);
  compile->add_option("-o,--output", output,
                      "Output executable (default: the source file name without its extension, in "
                      "the current directory; for a project, build/<name> beside its les.json)");
  fmt->add_option("-w,--width", formatWidth, "Doc layout ribbon width")->check(CLI::PositiveNumber);
  for (CLI::App* sub : {run, compile}) {
    sub->add_flag_callback(
        "--release", [&release]() -> void { release = true; },
        "Optimized build (default: debug, unoptimized and fastest to compile)");
  }
  auto addDebugInfoFlag = [&](CLI::App* sub) -> void {
    sub->add_flag_callback(
        "-g,--debug-info", [&emitDebugInfo]() -> void { emitDebugInfo = true; },
        "Emit LLVM debug metadata (use with -d ir to print; compile also emits DWARF, best "
        "without --release)");
  };
  addDebugInfoFlag(compile);
  addDebugInfoFlag(run);
  auto addNoWarningsFlag = [&](CLI::App* sub) -> void {
    sub->add_flag_callback(
        "--no-warnings", [&suppressWarnings]() -> void { suppressWarnings = true; },
        "Do not print compiler warnings to stderr");
  };
  auto addArcDebugFlags = [&](CLI::App* sub) -> void {
    sub->add_flag_callback(
        "--arc-debug", [&arcDebug]() -> void { arcDebug = true; },
        "Emit debug-only ARC live-object diagnostics in generated code");
    sub->add_flag_callback(
        "--arc-trace",
        [&arcTrace, &arcDebug]() -> void {
          arcTrace = true;
          arcDebug = true;
        },
        "Emit verbose ARC retain/release/alloc/free trace lines in generated code");
  };
  addNoWarningsFlag(run);
  addNoWarningsFlag(compile);
#ifndef NDEBUG
  addArcDebugFlags(run);
  addArcDebugFlags(compile);
#endif
  auto addProfilingFlags = [&](CLI::App* sub) -> void {
    sub->add_flag_callback(
        "--time-passes", [&timePasses]() -> void { timePasses = true; },
        "Print how long each LLVM pass took (stderr)");
    sub->add_option("--time-trace", timeTraceFile,
                    "Write a Chrome trace of the compile (phases and LLVM passes, every thread) "
                    "to this file; open it in ui.perfetto.dev");
  };
  addProfilingFlags(run);
  addProfilingFlags(compile);
  CLI::Option* const runDebugOpt = addDebugOption(run);
  // add_flag(bool&) uses lexical_cast on flag values; it fails with "--timer = true" on CLI11 2.6.
  run->add_flag_callback(
      "-t,--timer", [&runTimer]() -> void { runTimer = true; }, "Enable compiler timer");
  CLI::Option* const compileDebugOpt = addDebugOption(compile);
  compile->add_flag_callback(
      "-t,--timer", [&compileTimer]() -> void { compileTimer = true; }, "Enable compiler timer");

  try {
    app.parse(argc, argv);
  } catch (const CLI::ParseError& e) {
    // Bare `lesma`: show the help instead of a parse error.
    // Help text contains `{...}` (e.g. option choices), so it must not be used as a format string.
    // Leave without running static destructors, as main() does: on Linux they double-free after
    // LLVM's own teardown (`lesma --version` aborted with "double free detected").
    int exitCode = 0;
    if (app.get_subcommands().empty() && argc == 1) {
      lesma::print("{}", app.help());
    } else {
      exitCode = app.exit(e);
    }
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(exitCode);
  }

  // Default to "all" when -d is specified without arguments
  if ((runDebugOpt->count() > 0 || compileDebugOpt->count() > 0) && debug.empty()) {
    debug.emplace_back("all");
  }

  if (fmt->parsed() && fmtPaths.empty()) {
    fmtPaths.emplace_back(std::filesystem::current_path());
  }
  for (auto& path : fmtPaths) {
    path = std::filesystem::absolute(path);
  }

  // `run`/`compile` on a project: its les.json names the entry file and the executable.
  if (run->parsed() || compile->parsed()) {
    try {
      if (auto manifest = ProjectManifest::forInput(file, std::filesystem::current_path())) {
        if (!suppressWarnings) {
          for (const std::string& field : manifest->unknownFields) {
            lesma::print(LogType::WARNING, "{}: unknown field \"{}\" is ignored\n",
                         manifest->path.string(), field);
          }
        }
        file = manifest->entry.string();
        // A project's executable goes to its build directory, wherever the compiler is run.
        if (output.empty() && compile->parsed()) {
          std::filesystem::path const executable = manifest->defaultExecutablePath();
          std::error_code ec;
          std::filesystem::create_directories(executable.parent_path(), ec);
          if (ec) {
            throw ProjectManifestError(fmt::format(
                "cannot create {}: {}", executable.parent_path().string(), ec.message()));
          }
          output = executable.string();
        }
      }
    } catch (const ProjectManifestError& e) {
      lesma::print(LogType::ERROR, "{}\n", e.what());
      if (file.empty() && !ProjectManifest::find(std::filesystem::current_path())) {
        lesma::print("Pass a source file (lesma {0} app.les) or create a les.json; see lesma {0} "
                     "--help.\n",
                     run->parsed() ? "run" : "compile");
      }
      std::fflush(stdout);
      std::fflush(stderr);
      std::_Exit(1);
    }
  }

  bool const timer = runTimer || compileTimer;
  return std::make_unique<CLIOptions>(CLIOptions{
      .command = fmt->parsed()             ? CliCommand::Fmt
                 : stdlibObjects->parsed() ? CliCommand::BuildStdlibObjects
                 : run->parsed()           ? CliCommand::Run
                                           : CliCommand::Compile,
      .file = file.empty() ? std::string{} : std::filesystem::absolute(file).string(),
      .output = stdlibObjects->parsed() ? std::filesystem::absolute(stdlibObjectDir).string()
                : output.empty()        ? defaultExecutableName(file)
                                        : output,
      .fmtPaths = std::move(fmtPaths),
      .debug = debug,
      .timer = timer,
      .jit = run->parsed(),
      .formatWidth = formatWidth,
      .release = release,
      .emitDebugInfo = emitDebugInfo,
      .suppressWarnings = suppressWarnings,
      .arcDebug = arcDebug,
      .arcTrace = arcTrace,
      .timePasses = timePasses,
      .timeTraceFile = timeTraceFile,
      .programArgs = std::move(programArgs),
  });
}

} // namespace

auto main(int argc, char** argv) -> int {
  // CLI Parsing
  auto options = parseCli(argc, argv);
  if (options->command == CliCommand::Fmt) {
    int const exitCode = Driver::formatPaths(options->fmtPaths, options->formatWidth);
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(exitCode);
  }
  if (options->command == CliCommand::BuildStdlibObjects) {
    int const exitCode = Driver::buildStdlibObjects(options->output);
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(exitCode);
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
      .arcDebug = options->arcDebug,
      .arcTrace = options->arcTrace,
      .timePasses = options->timePasses,
      .timeTraceFile = options->timeTraceFile,
      .programArgs = options->programArgs,
  });
  int const exitCode = options->jit ? Driver::run(std::move(driverOptions))
                                    : Driver::compile(std::move(driverOptions));
  // Driver calls llvm::llvm_shutdown() before returning. A normal return from main would still
  // run libc/loader finalization for libLLVM.so; on Linux that can double-free after llvm_shutdown.
  std::fflush(stdout);
  std::fflush(stderr);
  std::_Exit(exitCode);
}