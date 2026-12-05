#include "liblesma/Common/Stdlib.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Process.h>
#include <llvm/Support/xxhash.h>

#include <fmt/format.h>

#include "liblesma/Common/Utils.h"

namespace lesma {

auto Stdlib::state() -> State& {
  static State s = resolve();
  return s;
}

auto Stdlib::normalize(const std::string& path) -> std::string {
  return normalizeResolvedFilesystemPath(path);
}

auto Stdlib::resolve() -> State {
  auto onDisk = [](const std::filesystem::path& dir) -> State {
    std::string root = normalize(dir.string());
    if (root.empty() || root.back() != '/') {
      root += '/';
    }
    return State{.root = root, .embedded = false, .preludePath = normalize(root + "base.les")};
  };
  auto embedded = []() -> State {
    std::string const root(EMBEDDED_ROOT);
    return State{.root = root, .embedded = true, .preludePath = root + std::string(PRELUDE_FILE)};
  };

  // Like GOROOT or ZIG_LIB_DIR: an explicit override first, then the toolchain's own copy.
  if (const char* env = std::getenv("LESMA_STDLIB"); env != nullptr && *env != '\0') {
    if (std::string_view(env) == "embedded") {
      return embedded();
    }
    return onDisk(std::filesystem::absolute(env));
  }
  std::vector<std::filesystem::path> candidates;
  // Next to the compiler, as release archives and installs lay it out: <prefix>/bin/lesma with
  // <prefix>/stdlib (~/.lesma/bin/lesma and ~/.lesma/stdlib from get-lesma.sh).
  std::string const exe = llvm::sys::fs::getMainExecutable(
      nullptr, reinterpret_cast<void*>(&Stdlib::resolve)); // NOLINT(*-reinterpret-cast)
  if (!exe.empty()) {
    std::filesystem::path const prefix = std::filesystem::path(exe).parent_path().parent_path();
    candidates.push_back(prefix / "stdlib");
    candidates.push_back(prefix / "share" / "lesma" / "stdlib");
  }
#ifdef LESMA_SOURCE_STDLIB_DIR
  // A compiler run from its build tree reads the stdlib straight from the source tree it was
  // built from: edits apply without a rebuild, and each checkout uses its own stdlib.
  candidates.emplace_back(LESMA_SOURCE_STDLIB_DIR);
#endif
  std::error_code ec;
  for (const auto& dir : candidates) {
    if (std::filesystem::is_regular_file(dir / PRELUDE_FILE, ec)) {
      return onDisk(dir);
    }
  }
  return embedded();
}

auto Stdlib::root() -> const std::string& { return state().root; }

auto Stdlib::isEmbedded() -> bool { return state().embedded; }

auto Stdlib::modulePath(std::string_view fileName) -> std::string {
  return root() + std::string(fileName);
}

auto Stdlib::preludePath() -> const std::string& { return state().preludePath; }

auto Stdlib::isPrelude(const std::string& path) -> bool {
  return !path.empty() && normalize(path) == preludePath();
}

auto Stdlib::contains(const std::string& path) -> bool {
  if (path.empty()) {
    return false;
  }
  return normalize(path).starts_with(root());
}

auto Stdlib::portablePath(const std::string& path) -> std::string {
  std::string norm = normalize(path);
  if (norm.starts_with(root())) {
    return std::string(EMBEDDED_ROOT) + norm.substr(root().size());
  }
  return norm;
}

auto Stdlib::contentHash() -> const std::string& {
  // The same for the built-in copy and an identical copy on disk, so objects compiled from one
  // (Codegen::stdlibObjectPath) serve the other. Reading the few stdlib files takes microseconds.
  static std::string const hash = []() -> std::string {
    std::vector<std::pair<std::string, std::string>> files;
    if (isEmbedded()) {
      for (const EmbeddedFile& file : embeddedFiles()) {
        files.emplace_back(file.name, file.contents);
      }
    } else {
      std::error_code ec;
      for (const auto& entry : std::filesystem::directory_iterator(root(), ec)) {
        if (entry.path().extension() != ".les") {
          continue;
        }
        auto buffer = llvm::MemoryBuffer::getFile(entry.path().string());
        if (!buffer) {
          continue;
        }
        files.emplace_back(entry.path().filename().string(), (*buffer)->getBuffer().str());
      }
    }
    std::ranges::sort(files);
    std::string all;
    for (const auto& [name, contents] : files) {
      all += fmt::format("{}|{}|", name, contents.size());
      all += contents;
    }
    llvm::XXH128_hash_t const h =
        llvm::xxh3_128bits(reinterpret_cast<const uint8_t*>(all.data()), all.size());
    return fmt::format("{:016x}{:016x}", h.high64, h.low64);
  }();
  return hash;
}

auto Stdlib::findEmbedded(std::string_view fileName) -> const EmbeddedFile* {
  for (const EmbeddedFile& file : embeddedFiles()) {
    if (file.name == fileName) {
      return &file;
    }
  }
  return nullptr;
}

auto Stdlib::openFile(const std::string& path)
    -> llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> {
  if (path.starts_with(EMBEDDED_ROOT)) {
    const EmbeddedFile* file = findEmbedded(std::string_view(path).substr(EMBEDDED_ROOT.size()));
    if (file == nullptr) {
      return std::make_error_code(std::errc::no_such_file_or_directory);
    }
    // The generated arrays end in NUL, as the lexer expects of every buffer.
    return llvm::MemoryBuffer::getMemBuffer(file->contents, path, /*RequiresNullTerminator=*/true);
  }
  return llvm::MemoryBuffer::getFile(path);
}

auto Stdlib::useOnDiskCopy() -> std::string {
  State& s = state();
  if (!s.embedded) {
    return s.root;
  }
  std::filesystem::path const dir = std::filesystem::path(getHomeDir()) / ".lesma" / "cache" /
                                    ("stdlib-" + std::string(embeddedHash()));
  std::error_code ec;
  if (!std::filesystem::is_regular_file(dir / PRELUDE_FILE, ec)) {
    // Write to a private directory, then rename it into place: concurrent tools either see the
    // complete copy or write their own identical one.
    std::filesystem::path const tmp =
        dir.string() + ".tmp-" + std::to_string(llvm::sys::Process::getProcessId());
    std::filesystem::create_directories(tmp, ec);
    if (ec) {
      return {};
    }
    for (const EmbeddedFile& file : embeddedFiles()) {
      std::ofstream out(tmp / std::string(file.name), std::ios::binary);
      out.write(file.contents.data(), static_cast<std::streamsize>(file.contents.size()));
      if (!out) {
        std::filesystem::remove_all(tmp, ec);
        return {};
      }
    }
    std::filesystem::rename(tmp, dir, ec);
    if (ec) {
      std::filesystem::remove_all(tmp, ec);
      if (!std::filesystem::is_regular_file(dir / PRELUDE_FILE, ec)) {
        return {};
      }
    }
  }
  std::string root = normalize(dir.string()) + "/";
  s = State{.root = root, .embedded = false, .preludePath = normalize(root + "base.les")};
  return s.root;
}

} // namespace lesma
