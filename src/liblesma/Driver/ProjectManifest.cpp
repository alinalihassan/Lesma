#include "liblesma/Driver/ProjectManifest.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/JSON.h>

#include "fmt/format.h"

namespace fs = std::filesystem;

using namespace lesma;

auto ProjectManifest::toPlainJson(std::string_view text) -> std::string {
  std::string plain(text);
  constexpr size_t NONE = std::string::npos;
  size_t pendingComma = NONE; // a comma that is trailing if `}` or `]` comes next
  size_t i = 0;
  // A UTF-8 byte order mark is not JSON.
  if (text.starts_with("\xEF\xBB\xBF")) {
    plain.replace(0, 3, 3, ' ');
    i = 3;
  }
  while (i < text.size()) {
    char const c = text[i];
    if (c == '"') {
      pendingComma = NONE;
      for (++i; i < text.size() && text[i] != '"'; ++i) {
        if (text[i] == '\\') {
          ++i;
        }
      }
      ++i;
    } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
      for (; i < text.size() && text[i] != '\n'; ++i) {
        plain[i] = ' ';
      }
    } else if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
      size_t const end = text.find("*/", i + 2);
      if (end == NONE) {
        throw ProjectManifestError("unterminated /* comment");
      }
      for (; i < end + 2; ++i) {
        if (text[i] != '\n' && text[i] != '\r') {
          plain[i] = ' ';
        }
      }
    } else {
      if (c == ',') {
        pendingComma = i;
      } else if (std::isspace(static_cast<unsigned char>(c)) == 0) {
        if ((c == '}' || c == ']') && pendingComma != NONE) {
          plain[pendingComma] = ' ';
        }
        pendingComma = NONE;
      }
      ++i;
    }
  }
  return plain;
}

auto ProjectManifest::isValidName(std::string_view name) -> bool {
  if (name.empty() || std::isalnum(static_cast<unsigned char>(name.front())) == 0) {
    return false;
  }
  return std::ranges::all_of(
      name, [](unsigned char c) -> bool { return std::isalnum(c) != 0 || c == '-' || c == '_'; });
}

auto ProjectManifest::isDotSeparatedIdentifiers(std::string_view text) -> bool {
  bool atStart = true;
  for (unsigned char const c : text) {
    if (c == '.') {
      if (atStart) {
        return false;
      }
      atStart = true;
    } else if (std::isalnum(c) != 0 || c == '-') {
      atStart = false;
    } else {
      return false;
    }
  }
  return !atStart;
}

auto ProjectManifest::isValidVersion(std::string_view version) -> bool {
  // MAJOR.MINOR.PATCH, then an optional -prerelease and an optional +build.
  size_t const coreEnd = std::min(version.find_first_of("-+"), version.size());
  std::string_view core = version.substr(0, coreEnd);
  for (int part = 0; part < 3; ++part) {
    size_t const digits = std::min(core.find('.'), core.size());
    bool const isLast = part == 2;
    if (digits == 0 || (digits == core.size()) != isLast ||
        !std::ranges::all_of(core.substr(0, digits),
                             [](unsigned char c) -> bool { return std::isdigit(c) != 0; }) ||
        (digits > 1 && core.front() == '0')) {
      return false;
    }
    core.remove_prefix(isLast ? digits : digits + 1);
  }
  std::string_view rest = version.substr(coreEnd);
  if (rest.starts_with('-')) {
    size_t const end = std::min(rest.find('+'), rest.size());
    if (!isDotSeparatedIdentifiers(rest.substr(1, end - 1))) {
      return false;
    }
    rest.remove_prefix(end);
  }
  return rest.empty() || isDotSeparatedIdentifiers(rest.substr(1));
}

auto ProjectManifest::parse(std::string_view text, const fs::path& manifestPath)
    -> ProjectManifest {
  auto fail = [&manifestPath](const std::string& message) -> ProjectManifestError {
    return ProjectManifestError(fmt::format("{}: {}", manifestPath.string(), message));
  };

  std::string plain;
  try {
    plain = toPlainJson(text);
  } catch (const ProjectManifestError& e) {
    throw fail(e.what());
  }
  llvm::Expected<llvm::json::Value> parsed = llvm::json::parse(plain);
  if (!parsed) {
    // LLVM words it "[line:column, byte=N]: message"; show "path:line:column: message".
    std::string const error = llvm::toString(parsed.takeError());
    unsigned line = 0;
    unsigned column = 0;
    int prefix = 0;
    // NOLINTNEXTLINE(cert-err34-c,cppcoreguidelines-pro-type-vararg)
    if (std::sscanf(error.c_str(), "[%u:%u, byte=%*u]: %n", &line, &column, &prefix) == 2 &&
        prefix > 0) {
      throw ProjectManifestError(fmt::format("{}:{}:{}: {}", manifestPath.string(), line, column,
                                             error.substr(static_cast<size_t>(prefix))));
    }
    throw fail(error);
  }
  const llvm::json::Object* root = parsed->getAsObject();
  if (root == nullptr) {
    throw fail("expected an object: { \"name\": ..., \"version\": ... }");
  }

  ProjectManifest manifest;
  manifest.path = manifestPath;
  auto readString = [&](llvm::StringRef key, bool required) -> std::optional<std::string> {
    const llvm::json::Value* value = root->get(key);
    if (value == nullptr) {
      if (required) {
        throw fail(fmt::format("missing required field \"{}\"", key.str()));
      }
      return std::nullopt;
    }
    std::optional<llvm::StringRef> const str = value->getAsString();
    if (!str) {
      throw fail(fmt::format("\"{}\" must be a string", key.str()));
    }
    return str->str();
  };

  manifest.name = *readString("name", true);
  if (!isValidName(manifest.name)) {
    throw fail(fmt::format("invalid \"name\" \"{}\": use letters, digits, '-' and '_', starting "
                           "with a letter or digit",
                           manifest.name));
  }
  manifest.version = *readString("version", true);
  if (!isValidVersion(manifest.version)) {
    throw fail(fmt::format("invalid \"version\" \"{}\": expected MAJOR.MINOR.PATCH, such as "
                           "\"0.1.0\"",
                           manifest.version));
  }
  manifest.description = readString("description", false).value_or("");
  fs::path const entry = readString("entry", false).value_or(std::string(DEFAULT_ENTRY));
  if (entry.empty() || entry.is_absolute()) {
    throw fail("\"entry\" must be a path relative to the les.jsonc");
  }
  manifest.entry = (manifestPath.parent_path() / entry).lexically_normal();

  for (const auto& field : *root) {
    llvm::StringRef const key = field.first;
    if (key != "name" && key != "version" && key != "description" && key != "entry") {
      manifest.unknownFields.push_back(key.str());
    }
  }
  return manifest;
}

auto ProjectManifest::load(const fs::path& manifestPath) -> ProjectManifest {
  fs::path const absolutePath = fs::absolute(manifestPath).lexically_normal();
  if (absolutePath.filename() == LEGACY_FILE_NAME) {
    throw legacyFileError(absolutePath);
  }
  std::ifstream file(absolutePath, std::ios::binary);
  if (!file) {
    throw ProjectManifestError(fmt::format("{}: cannot read the file", absolutePath.string()));
  }
  std::string const text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  ProjectManifest manifest = parse(text, absolutePath);
  std::error_code ec;
  if (!fs::is_regular_file(manifest.entry, ec)) {
    throw ProjectManifestError(fmt::format("{}: entry file not found: {}", absolutePath.string(),
                                           manifest.entry.string()));
  }
  return manifest;
}

auto ProjectManifest::find(const fs::path& startDir) -> std::optional<fs::path> {
  std::error_code ec;
  fs::path dir = fs::absolute(startDir).lexically_normal();
  while (true) {
    fs::path candidate = dir / FILE_NAME;
    if (fs::is_regular_file(candidate, ec)) {
      return candidate;
    }
    if (fs::is_regular_file(dir / LEGACY_FILE_NAME, ec)) {
      return dir / LEGACY_FILE_NAME;
    }
    fs::path parent = dir.parent_path();
    if (parent.empty() || parent == dir) {
      return std::nullopt;
    }
    dir = std::move(parent);
  }
}

auto ProjectManifest::forInput(const std::string& input, const fs::path& cwd)
    -> std::optional<ProjectManifest> {
  if (input.empty()) {
    std::optional<fs::path> const found = find(cwd);
    if (!found) {
      throw ProjectManifestError(
          fmt::format("no source file given, and no {} in {} or its parent directories", FILE_NAME,
                      cwd.string()));
    }
    return load(*found);
  }
  std::error_code ec;
  fs::path const path = fs::path(input).is_absolute() ? fs::path(input) : cwd / input;
  if (fs::is_directory(path, ec)) {
    fs::path const manifestPath = path / FILE_NAME;
    if (!fs::is_regular_file(manifestPath, ec)) {
      if (fs::is_regular_file(path / LEGACY_FILE_NAME, ec)) {
        return load(path / LEGACY_FILE_NAME);
      }
      throw ProjectManifestError(
          fmt::format("no {} in {}", FILE_NAME, path.lexically_normal().string()));
    }
    return load(manifestPath);
  }
  if (path.filename() == FILE_NAME || path.filename() == LEGACY_FILE_NAME) {
    return load(path);
  }
  return std::nullopt;
}

auto ProjectManifest::legacyFileError(const fs::path& legacyPath) -> ProjectManifestError {
  return ProjectManifestError(fmt::format("{}: the project file is now named {}; rename it",
                                          legacyPath.lexically_normal().string(), FILE_NAME));
}
