#include "liblesma/Backend/ObjectCache.h"

#include <cstdint>
#include <cstring>
#include <tuple>

#include <fmt/format.h>

#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/raw_ostream.h>

namespace lesma::backend {

auto ObjectCache::pathFor(llvm::StringRef bitcode, const llvm::TargetMachine& machine,
                          BuildProfile profile, bool arcDebug, bool arcTrace)
    -> std::optional<std::string> {
  std::optional<std::string> const dir = objectCacheDir();
  if (!dir.has_value()) {
    return std::nullopt;
  }
  // Everything beside the IR that decides the object's bytes.
  std::string const config =
      fmt::format("lesma-ir-objects-v1|{}|{}|{}|{}|{}|arc{}{}", compilerBuildIdentity(),
                  machine.getTargetTriple().str(), machine.getTargetCPU().str(),
                  machine.getTargetFeatureString().str(),
                  profile == BuildProfile::Release ? "release" : "debug", arcDebug ? 1 : 0,
                  arcTrace ? 1 : 0);
  return fmt::format("{}/{}{}.objs", *dir, hash128Hex(config), hash128Hex(bitcode));
}

auto ObjectCache::read(const std::string& path) -> std::optional<Objects> {
  auto file = llvm::MemoryBuffer::getFile(path, /*IsText=*/false,
                                          /*RequiresNullTerminator=*/false);
  if (!file) {
    return std::nullopt;
  }
  llvm::StringRef data = (*file)->getBuffer();
  auto readU64 = [&data](std::uint64_t& out) -> bool {
    if (data.size() < sizeof(std::uint64_t)) {
      return false;
    }
    std::memcpy(&out, data.data(), sizeof(std::uint64_t));
    data = data.drop_front(sizeof(std::uint64_t));
    return true;
  };
  std::uint64_t count = 0;
  if (!data.consume_front(llvm::StringRef(MAGIC, sizeof(MAGIC))) || !readU64(count) ||
      count == 0U || count > 4096U) {
    return std::nullopt;
  }
  std::vector<std::uint64_t> sizes(count);
  for (std::uint64_t& size : sizes) {
    if (!readU64(size)) {
      return std::nullopt;
    }
  }
  Objects objects;
  for (std::uint64_t const size : sizes) {
    if (data.size() < size) {
      return std::nullopt;
    }
    objects.push_back(llvm::MemoryBuffer::getMemBufferCopy(data.take_front(size), "lesma-object"));
    data = data.drop_front(size);
  }
  return data.empty() ? std::optional<Objects>(std::move(objects)) : std::nullopt;
}

auto ObjectCache::writeThroughTemporary(const std::string& path,
                                        llvm::function_ref<void(llvm::raw_ostream&)> fill)
    -> bool {
  std::string const dir = llvm::sys::path::parent_path(path).str();
  if (llvm::sys::fs::create_directories(dir)) {
    return false;
  }
  int fd = -1;
  llvm::SmallString<256> tempPath;
  if (llvm::sys::fs::createUniqueFile(dir + "/tmp-%%%%%%%%%%%%", fd, tempPath)) {
    return false;
  }
  {
    llvm::raw_fd_ostream out(fd, /*shouldClose=*/true);
    fill(out);
    if (out.has_error()) {
      out.clear_error();
      std::ignore = llvm::sys::fs::remove(tempPath);
      return false;
    }
  }
  if (llvm::sys::fs::rename(tempPath, path)) {
    std::ignore = llvm::sys::fs::remove(tempPath);
    return false;
  }
  return true;
}

auto ObjectCache::write(const std::string& path, const Objects& objects) -> bool {
  return writeThroughTemporary(path, [&objects](llvm::raw_ostream& out) {
    auto writeU64 = [&out](std::uint64_t value) -> void {
      out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    out.write(MAGIC, sizeof(MAGIC));
    writeU64(objects.size());
    for (const auto& object : objects) {
      writeU64(object->getBufferSize());
    }
    for (const auto& object : objects) {
      out << object->getBuffer();
    }
  });
}

auto ObjectCache::writeFile(const std::string& path, llvm::StringRef contents) -> bool {
  return writeThroughTemporary(path, [contents](llvm::raw_ostream& out) { out << contents; });
}

} // namespace lesma::backend
