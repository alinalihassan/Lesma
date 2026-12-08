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

#include "liblesma/Common/Stdlib.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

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

auto ProjectManifest::isValidDependencyKey(std::string_view key) -> bool {
  if (key.empty() ||
      (std::isalpha(static_cast<unsigned char>(key.front())) == 0 && key.front() != '_')) {
    return false;
  }
  return std::ranges::all_of(
             key, [](unsigned char c) -> bool { return std::isalnum(c) != 0 || c == '_'; }) &&
         Token::getIdentifierType(std::string(key), nullptr) == TokenType::IDENTIFIER;
}

auto ProjectManifest::parseRequirement(std::string_view text) -> Requirement {
  constexpr std::string_view expectedForm =
      "expected \"owner/repo@X.Y.Z\", such as \"alin/http@1.4.0\"";
  size_t const at = text.find('@');
  size_t const slash = text.find('/');
  if (at == std::string_view::npos || slash == std::string_view::npos || slash > at) {
    throw ProjectManifestError(fmt::format("\"{}\": {}", text, expectedForm));
  }
  std::string_view const owner = text.substr(0, slash);
  std::string_view const repo = text.substr(slash + 1, at - slash - 1);
  std::string problem = PackageId::ownerProblem(owner);
  if (problem.empty()) {
    problem = PackageId::repoProblem(repo);
  }
  if (!problem.empty()) {
    throw ProjectManifestError(fmt::format("\"{}\": \"{}\" is not a GitHub repository ({}); {}",
                                           text, text.substr(0, at), problem, expectedForm));
  }
  std::string_view const version = text.substr(at + 1);
  std::optional<SemVer> minimum = SemVer::parse(version);
  if (!minimum) {
    bool const looksLikeRange = version.empty() ||
                                version.find_first_of("^~<>=*|xX ,") != std::string_view::npos ||
                                version.starts_with('v');
    throw ProjectManifestError(
        looksLikeRange
            ? fmt::format("\"{}\": a version is a minimum, written X.Y.Z: \"{}@1.4.0\" means "
                          "1.4.0 or any later 1.x version (\"@0.4.0\": any later 0.4.x); ranges "
                          "and operators such as \"^\", \"~\" or \">=\" are not supported",
                          text, text.substr(0, at))
            : fmt::format("\"{}\": invalid version \"{}\": expected X.Y.Z, such as \"1.4.0\"", text,
                          version));
  }
  return Requirement{.package = PackageId::make(owner, repo), .minimum = std::move(*minimum)};
}

auto DependencySpec::describe() const -> std::string {
  if (isPath()) {
    return path().directory.string();
  }
  return github().str();
}

auto ProjectManifest::entryExists() const -> bool {
  std::error_code ec;
  return fs::is_regular_file(entry, ec);
}

auto ProjectManifest::findDependency(std::string_view name, bool withDev) const
    -> const DependencySpec* {
  for (const DependencySpec& dependency : dependencies) {
    if (dependency.name == name && (withDev || !dependency.dev)) {
      return &dependency;
    }
  }
  return nullptr;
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
  if (!SemVer::parse(manifest.version)) {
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

  // A module path: relative to the les.jsonc, a `.les` file.
  auto modulePath = [&](const std::string& field, const std::string& text) -> fs::path {
    fs::path const relative(text);
    if (text.empty() || relative.is_absolute() || relative.extension() != ".les") {
      throw fail(
          fmt::format("{} must be the path of a .les file, relative to the les.jsonc", field));
    }
    return (manifestPath.parent_path() / relative).lexically_normal();
  };
  if (std::optional<std::string> lib = readString("lib", false)) {
    manifest.lib = modulePath("\"lib\"", *lib);
  }
  if (const llvm::json::Value* exports = root->get("exports")) {
    const llvm::json::Object* object = exports->getAsObject();
    if (object == nullptr) {
      throw fail("\"exports\" must be an object: { \"name\": \"path/to/module.les\" }");
    }
    for (const auto& [key, value] : *object) {
      std::string const name = key.str();
      if (!isValidDependencyKey(name)) {
        throw fail(fmt::format("invalid export name \"{}\": use an identifier (letters, digits "
                               "and '_', not starting with a digit)",
                               name));
      }
      std::optional<llvm::StringRef> const path = value.getAsString();
      if (!path) {
        throw fail(fmt::format("export \"{}\" must be a string: the path of a .les file", name));
      }
      manifest.exports[name] = modulePath(fmt::format("export \"{}\"", name), path->str());
    }
  }

  std::vector<DependencySpec> ordered;
  for (const auto& [field, dev] : {std::pair{"dependencies", false}, {"devDependencies", true}}) {
    const llvm::json::Value* value = root->get(field);
    if (value == nullptr) {
      continue;
    }
    const llvm::json::Object* object = value->getAsObject();
    if (object == nullptr) {
      throw fail(
          fmt::format("\"{}\" must be an object: {{ \"name\": \"owner/repo@1.0.0\" }}", field));
    }
    for (const auto& [key, spec] : *object) {
      std::string const name = key.str();
      auto failDependency = [&](const std::string& message) -> ProjectManifestError {
        return fail(fmt::format("dependency \"{}\": {}", name, message));
      };
      if (!isValidDependencyKey(name)) {
        throw failDependency("the name is what files import (`import name`), so it must be an "
                             "identifier: letters, digits and '_', not starting with a digit, "
                             "and not a keyword");
      }
      if (Stdlib::fileExists(Stdlib::modulePath(name + ".les"))) {
        throw failDependency(fmt::format("`{}` is a standard library module; give the dependency "
                                         "another name (the key is the name it is imported by)",
                                         name));
      }
      if (manifest.findDependency(name, true) != nullptr ||
          std::ranges::any_of(
              ordered, [&](const DependencySpec& other) -> bool { return other.name == name; })) {
        throw failDependency("declared in both \"dependencies\" and \"devDependencies\"");
      }
      DependencySpec dependency{.name = name, .dev = dev, .source = PathDependency{}};
      if (std::optional<llvm::StringRef> const text = spec.getAsString()) {
        try {
          dependency.source = parseRequirement(text->str());
        } catch (const ProjectManifestError& e) {
          throw failDependency(e.what());
        }
      } else if (const llvm::json::Object* object = spec.getAsObject();
                 object != nullptr && object->size() == 1 && object->get("path") != nullptr) {
        std::optional<llvm::StringRef> const path = object->getString("path");
        if (!path || path->empty()) {
          throw failDependency("\"path\" must be a directory, relative to the les.jsonc");
        }
        fs::path const directory(path->str());
        dependency.source = PathDependency{
            .directory = directory.is_absolute()
                             ? directory.lexically_normal()
                             : (manifestPath.parent_path() / directory).lexically_normal()};
        // `../utils/` and `../utils` are one directory.
        auto& normalized = std::get<PathDependency>(dependency.source).directory;
        if (!normalized.has_filename() && normalized.has_parent_path()) {
          normalized = normalized.parent_path();
        }
      } else {
        throw failDependency("expected \"owner/repo@X.Y.Z\" (a GitHub repository) or { \"path\": "
                             "\"../dir\" } (a package directory)");
      }
      ordered.push_back(std::move(dependency));
    }
  }
  // llvm::json::Object does not keep the order written: sort, so every run sees the same order.
  std::ranges::sort(ordered, [](const DependencySpec& a, const DependencySpec& b) -> bool {
    return a.dev != b.dev ? b.dev : a.name < b.name;
  });
  manifest.dependencies = std::move(ordered);

  for (const auto& field : *root) {
    llvm::StringRef const key = field.first;
    if (key != "name" && key != "version" && key != "description" && key != "entry" &&
        key != "lib" && key != "exports" && key != "dependencies" && key != "devDependencies") {
      manifest.unknownFields.push_back(key.str());
    }
  }
  std::ranges::sort(manifest.unknownFields);
  return manifest;
}

auto ProjectManifest::load(const fs::path& manifestPath) -> ProjectManifest {
  fs::path const absolutePath = fs::absolute(manifestPath).lexically_normal();
  std::ifstream file(absolutePath, std::ios::binary);
  if (!file) {
    throw ProjectManifestError(fmt::format("{}: cannot read the file", absolutePath.string()));
  }
  std::string const text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  ProjectManifest manifest = parse(text, absolutePath);
  std::error_code ec;
  if (manifest.lib && !fs::is_regular_file(*manifest.lib, ec)) {
    throw ProjectManifestError(fmt::format("{}: \"lib\" file not found: {}", absolutePath.string(),
                                           manifest.lib->string()));
  }
  for (const auto& [name, file] : manifest.exports) {
    if (!fs::is_regular_file(file, ec)) {
      throw ProjectManifestError(fmt::format("{}: export \"{}\": file not found: {}",
                                             absolutePath.string(), name, file.string()));
    }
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
    fs::path parent = dir.parent_path();
    if (parent.empty() || parent == dir) {
      return std::nullopt;
    }
    dir = std::move(parent);
  }
}

auto ProjectManifest::loadToRun(const fs::path& manifestPath) -> ProjectManifest {
  ProjectManifest manifest = load(manifestPath);
  if (!manifest.entryExists()) {
    throw ProjectManifestError(
        manifest.lib.has_value()
            ? fmt::format("{}: entry file not found: {} (a package with only \"lib\" is "
                          "imported by other projects, not run)",
                          manifest.path.string(), manifest.entry.string())
            : fmt::format("{}: entry file not found: {}", manifest.path.string(),
                          manifest.entry.string()));
  }
  return manifest;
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
    return loadToRun(*found);
  }
  std::error_code ec;
  fs::path const path = fs::path(input).is_absolute() ? fs::path(input) : cwd / input;
  if (fs::is_directory(path, ec)) {
    fs::path const manifestPath = path / FILE_NAME;
    if (!fs::is_regular_file(manifestPath, ec)) {
      throw ProjectManifestError(
          fmt::format("no {} in {}", FILE_NAME, path.lexically_normal().string()));
    }
    return loadToRun(manifestPath);
  }
  if (path.filename() == FILE_NAME) {
    return loadToRun(path);
  }
  return std::nullopt;
}
