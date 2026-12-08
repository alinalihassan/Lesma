#include "WorkspaceLesFiles.h"

#ifdef __EMSCRIPTEN__

// In a browser the workspace is the page's files: there is no Git work tree to ask (and no
// libgit2), so the caller walks the directory.
auto lesma::lsp_srv::tryListLesFilesViaGitRepository(std::string const& /*workspaceRoot*/)
    -> std::optional<std::vector<std::string>> {
  return std::nullopt;
}

auto lesma::lsp_srv::tryListLesFilesInGitWorkTree(std::string const& /*directory*/)
    -> std::optional<std::vector<std::string>> {
  return std::nullopt;
}

#else

#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>

#include <git2.h>

namespace lesma::lsp_srv {
namespace {

std::once_flag libgit2InitFlag;

void ensureLibgit2Initialized() {
  std::call_once(libgit2InitFlag, []() { static_cast<void>(git_libgit2_init()); });
}

auto normalizeAbsolutePathString(std::filesystem::path const& p) -> std::string {
  std::error_code ec;
  std::filesystem::path const abs = std::filesystem::absolute(p, ec);
  return (!ec ? abs : p).lexically_normal().string();
}

auto isLesRelativePath(char const* path) -> bool {
  return path != nullptr && std::string_view(path).ends_with(".les");
}

/** The path of a new or renamed file in a status entry: the work tree's, else the index's. */
auto pathFromStatusEntry(git_status_entry const* entry) -> char const* {
  for (git_diff_delta const* delta : {entry->index_to_workdir, entry->head_to_index}) {
    if (delta == nullptr) {
      continue;
    }
    for (char const* path : {delta->new_file.path, delta->old_file.path}) {
      if (path != nullptr && path[0] != '\0') {
        return path;
      }
    }
  }
  return nullptr;
}

} // namespace

auto tryListLesFilesViaGitRepository(std::string const& workspaceRoot)
    -> std::optional<std::vector<std::string>> {
  std::error_code ec;
  std::filesystem::path const rootPath = std::filesystem::absolute(workspaceRoot, ec);
  if (ec || rootPath.empty()) {
    return std::nullopt;
  }
  if (!std::filesystem::exists(rootPath / ".git", ec)) {
    return std::nullopt;
  }
  return tryListLesFilesInGitWorkTree(rootPath.string());
}

auto tryListLesFilesInGitWorkTree(std::string const& directory)
    -> std::optional<std::vector<std::string>> {
  std::error_code ec;
  std::filesystem::path const directoryPath = std::filesystem::absolute(directory, ec);
  if (ec || directoryPath.empty()) {
    return std::nullopt;
  }

  ensureLibgit2Initialized();

  // The work tree \p directory is in (it or a parent directory has the `.git`).
  git_repository* repoRaw = nullptr;
  if (git_repository_open_ext(&repoRaw, directoryPath.c_str(), 0, nullptr) != 0) {
    return std::nullopt;
  }
  std::unique_ptr<git_repository, decltype(&git_repository_free)> repo(repoRaw,
                                                                       git_repository_free);
  char const* workdir = git_repository_workdir(repo.get());
  if (workdir == nullptr) { // a bare repository
    return std::nullopt;
  }
  // Both through symbolic links (`/tmp` is `/private/tmp` on macOS), so one is under the other.
  std::string workdirStr = workdir;
  while (workdirStr.size() > 1U && workdirStr.back() == '/') {
    workdirStr.pop_back();
  }
  std::string const rootStr = std::filesystem::weakly_canonical(workdirStr, ec).string();
  std::string const directoryStr = std::filesystem::weakly_canonical(directoryPath, ec).string();
  // Only what is under the directory: `src/` of `src/a.les` (empty for the whole work tree).
  std::string prefix =
      std::filesystem::path(directoryStr).lexically_relative(rootStr).generic_string();
  if (prefix.empty() || prefix.starts_with("..")) {
    return std::nullopt;
  }
  prefix = prefix == "." ? std::string{} : prefix + "/";
  auto isUnderDirectory = [&prefix](char const* rel) -> bool {
    return std::string_view(rel).starts_with(prefix);
  };

  std::unordered_set<std::string> relPaths;
  auto addRel = [&](char const* rel) -> void {
    if (isLesRelativePath(rel) && isUnderDirectory(rel)) {
      relPaths.emplace(rel);
    }
  };
  auto removeRel = [&](char const* rel) -> void {
    if (isLesRelativePath(rel)) {
      relPaths.erase(rel);
    }
  };

  git_index* idxRaw = nullptr;
  if (git_repository_index(&idxRaw, repo.get()) != 0) {
    return std::nullopt;
  }
  std::unique_ptr<git_index, decltype(&git_index_free)> idx(idxRaw, git_index_free);
  if (git_index_read(idx.get(), 0) != 0) {
    return std::nullopt;
  }

  size_t const indexCount = git_index_entrycount(idx.get());
  for (size_t i = 0; i < indexCount; ++i) {
    git_index_entry const* e = git_index_get_byindex(idx.get(), i);
    if (e != nullptr && e->mode != GIT_FILEMODE_COMMIT) { // not a submodule
      addRel(e->path);
    }
  }

  git_status_list* stRaw = nullptr;
  git_status_options opts{};
  opts.version = GIT_STATUS_OPTIONS_VERSION;
  opts.show = GIT_STATUS_SHOW_INDEX_AND_WORKDIR;
  opts.flags = GIT_STATUS_OPT_INCLUDE_UNTRACKED | GIT_STATUS_OPT_RECURSE_UNTRACKED_DIRS |
               GIT_STATUS_OPT_EXCLUDE_SUBMODULES;

  // Status walks only the directory: a work tree around it may be much larger (a home directory
  // kept in Git).
  std::string pathspecText = prefix.empty() ? std::string{} : prefix + "**";
  char* pathspecEntry = pathspecText.data();
  if (!prefix.empty()) {
    opts.pathspec.strings = &pathspecEntry;
    opts.pathspec.count = 1U;
  }
  if (git_status_list_new(&stRaw, repo.get(), &opts) != 0) {
    return std::nullopt;
  }
  std::unique_ptr<git_status_list, decltype(&git_status_list_free)> stList(stRaw,
                                                                           git_status_list_free);

  size_t const stCount = git_status_list_entrycount(stList.get());
  for (size_t i = 0; i < stCount; ++i) {
    git_status_entry const* entry = git_status_byindex(stList.get(), i);
    if (entry == nullptr) {
      continue;
    }
    unsigned int const st = entry->status;
    if ((st & GIT_STATUS_IGNORED) != 0) {
      continue;
    }
    if ((st & (GIT_STATUS_INDEX_DELETED | GIT_STATUS_INDEX_RENAMED)) != 0U &&
        entry->head_to_index != nullptr) {
      removeRel(entry->head_to_index->old_file.path);
    }
    if ((st & (GIT_STATUS_WT_DELETED | GIT_STATUS_WT_RENAMED)) != 0U &&
        entry->index_to_workdir != nullptr) {
      removeRel(entry->index_to_workdir->old_file.path);
    }
    if ((st & GIT_STATUS_WT_NEW) != 0U) {
      addRel(pathFromStatusEntry(entry));
    }
    if ((st & GIT_STATUS_INDEX_RENAMED) != 0U && entry->head_to_index != nullptr) {
      addRel(entry->head_to_index->new_file.path);
    }
    if ((st & GIT_STATUS_WT_RENAMED) != 0U && entry->index_to_workdir != nullptr) {
      addRel(entry->index_to_workdir->new_file.path);
    }
  }

  std::vector<std::string> out;
  out.reserve(relPaths.size());
  for (std::string const& rel : relPaths) {
    // Under the directory as it was given (relPaths are all under it).
    std::filesystem::path const full = directoryPath / rel.substr(prefix.size());
    std::error_code existsEc;
    if (!std::filesystem::exists(full, existsEc)) {
      continue;
    }
    out.push_back(normalizeAbsolutePathString(full));
  }
  return out;
}

} // namespace lesma::lsp_srv

#endif // __EMSCRIPTEN__
