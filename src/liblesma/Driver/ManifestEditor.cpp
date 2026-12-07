#include "liblesma/Driver/ManifestEditor.h"

#include <algorithm>
#include <cctype>

#include "fmt/format.h"

#include "liblesma/Driver/ProjectManifest.h"

using namespace lesma;

constexpr std::size_t NPOS = std::string_view::npos;

auto ManifestEditor::Scanner::fail(std::size_t pos, std::string_view what) -> void {
  std::size_t line = 1;
  std::size_t column = 1;
  for (std::size_t i = 0; i < pos && i < text.size(); ++i) {
    if (text[i] == '\n') {
      ++line;
      column = 1;
    } else {
      ++column;
    }
  }
  throw ProjectManifestError(fmt::format("{}:{}: expected {}", line, column, what));
}

auto ManifestEditor::Scanner::skipSpace(std::size_t pos) -> std::size_t {
  if (pos == 0 && text.starts_with("\xEF\xBB\xBF")) {
    pos = 3;
  }
  while (pos < text.size()) {
    char const c = text[pos];
    if (std::isspace(static_cast<unsigned char>(c)) != 0) {
      ++pos;
    } else if (c == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
      pos = text.find('\n', pos);
      if (pos == NPOS) {
        return text.size();
      }
    } else if (c == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
      std::size_t const end = text.find("*/", pos + 2);
      if (end == NPOS) {
        fail(pos, "the end of a /* comment */");
      }
      pos = end + 2;
    } else {
      break;
    }
  }
  return pos;
}

auto ManifestEditor::Scanner::skipString(std::size_t pos) -> std::size_t {
  for (++pos; pos < text.size() && text[pos] != '"'; ++pos) {
    if (text[pos] == '\\') {
      ++pos;
    }
  }
  if (pos >= text.size()) {
    fail(pos, "the end of a string");
  }
  return pos + 1;
}

auto ManifestEditor::Scanner::skipValue(std::size_t pos) -> std::size_t {
  if (pos >= text.size()) {
    fail(pos, "a value");
  }
  switch (text[pos]) {
  case '"':
    return skipString(pos);
  case '{':
    return object(pos).close + 1;
  case '[': {
    pos = skipSpace(pos + 1);
    while (pos < text.size() && text[pos] != ']') {
      pos = skipSpace(skipValue(pos));
      if (pos < text.size() && text[pos] == ',') {
        pos = skipSpace(pos + 1);
      } else if (pos >= text.size() || text[pos] != ']') {
        fail(pos, "',' or ']'");
      }
    }
    if (pos >= text.size()) {
      fail(pos, "']'");
    }
    return pos + 1;
  }
  default: {
    std::size_t const start = pos;
    while (pos < text.size() && std::string_view(",}] \t\r\n/").find(text[pos]) == NPOS) {
      ++pos;
    }
    if (pos == start) {
      fail(pos, "a value");
    }
    return pos;
  }
  }
}

auto ManifestEditor::Scanner::object(std::size_t pos) -> Object {
  pos = skipSpace(pos);
  if (pos >= text.size() || text[pos] != '{') {
    fail(pos, "'{'");
  }
  Object result{.open = pos, .close = 0, .members = {}};
  pos = skipSpace(pos + 1);
  while (pos < text.size() && text[pos] != '}') {
    if (text[pos] != '"') {
      fail(pos, "a quoted key");
    }
    Member member;
    member.keyStart = pos;
    std::size_t const keyEnd = skipString(pos);
    member.key = std::string(text.substr(pos + 1, keyEnd - pos - 2));
    pos = skipSpace(keyEnd);
    if (pos >= text.size() || text[pos] != ':') {
      fail(pos, "':'");
    }
    member.valueStart = skipSpace(pos + 1);
    member.valueEnd = skipValue(member.valueStart);
    pos = skipSpace(member.valueEnd);
    if (pos < text.size() && text[pos] == ',') {
      member.comma = pos;
      pos = skipSpace(pos + 1);
    } else if (pos >= text.size() || text[pos] != '}') {
      fail(pos, "',' or '}'");
    }
    result.members.push_back(std::move(member));
  }
  if (pos >= text.size()) {
    fail(pos, "'}'");
  }
  result.close = pos;
  return result;
}

auto ManifestEditor::newlineOf(std::string_view text) -> std::string {
  return text.find("\r\n") != NPOS ? "\r\n" : "\n";
}

auto ManifestEditor::lineStart(std::string_view text, std::size_t pos) -> std::size_t {
  std::size_t const newline = pos == 0 ? NPOS : text.rfind('\n', pos - 1);
  return newline == NPOS ? 0 : newline + 1;
}

auto ManifestEditor::lineEnd(std::string_view text, std::size_t pos) -> std::size_t {
  std::size_t end = text.find('\n', pos);
  if (end == NPOS) {
    return text.size();
  }
  if (end > pos && text[end - 1] == '\r') {
    --end;
  }
  return end;
}

auto ManifestEditor::isBlank(std::string_view text, std::size_t from, std::size_t to) -> bool {
  return std::ranges::all_of(text.substr(from, to - from),
                             [](char c) -> bool { return c == ' ' || c == '\t'; });
}

auto ManifestEditor::isBlankOrComment(std::string_view text, std::size_t from, std::size_t to)
    -> bool {
  while (from < to && (text[from] == ' ' || text[from] == '\t')) {
    ++from;
  }
  return from == to || text.substr(from, 2) == "//";
}

auto ManifestEditor::indentOf(std::string_view text, std::size_t pos) -> std::string {
  std::size_t const start = lineStart(text, pos);
  std::size_t end = start;
  while (end < text.size() && (text[end] == ' ' || text[end] == '\t')) {
    ++end;
  }
  return std::string(text.substr(start, end - start));
}

auto ManifestEditor::quote(std::string_view text) -> std::string {
  std::string quoted = "\"";
  for (char const c : text) {
    if (c == '"' || c == '\\') {
      quoted += '\\';
    }
    quoted += c;
  }
  return quoted + "\"";
}

auto ManifestEditor::insertMember(std::string_view text, const Object& object,
                                  std::string_view key, std::string_view valueJson,
                                  const std::string& memberIndent, bool sortedPosition)
    -> std::string {
  std::string const newline = newlineOf(text);
  std::string const member = quote(key) + ": " + std::string(valueJson);
  std::string result(text);
  bool const multiLine = text.substr(object.open, object.close - object.open).contains('\n');

  if (object.members.empty()) {
    std::string const closeIndent = indentOf(text, object.open);
    if (isBlank(text, object.open + 1, object.close) ||
        text.substr(object.open + 1, object.close - object.open - 1)
                .find_first_not_of(" \t\r\n") == NPOS) {
      result.replace(object.open, object.close - object.open + 1,
                     "{" + newline + memberIndent + member + newline + closeIndent + "}");
    } else if (multiLine && isBlank(text, lineStart(text, object.close), object.close)) {
      // Only comments inside: the member goes after them.
      result.insert(lineStart(text, object.close), memberIndent + member + newline);
    } else {
      result.insert(object.close, " " + member + " ");
    }
    return result;
  }

  const Member& last = object.members.back();
  std::size_t const lastEnd = last.comma != NPOS ? last.comma + 1 : last.valueEnd;
  std::size_t const lastLineEnd = lineEnd(text, lastEnd);
  bool const ownLines = multiLine && isBlankOrComment(text, lastEnd, lastLineEnd) &&
                        std::ranges::all_of(object.members, [&](const Member& m) -> bool {
                          return isBlank(text, lineStart(text, m.keyStart), m.keyStart);
                        });
  if (!ownLines) {
    // `{ "a": 1 }`: on the same line.
    if (last.comma != NPOS) {
      result.insert(last.comma + 1, " " + member + ",");
    } else {
      result.insert(last.valueEnd, ", " + member);
    }
    return result;
  }

  // One member per line: in sorted position when the keys are sorted, else last.
  bool const sorted = sortedPosition && std::ranges::is_sorted(
      object.members, [](const Member& a, const Member& b) -> bool { return a.key < b.key; });
  auto next = std::ranges::find_if(
      object.members, [&key](const Member& m) -> bool { return m.key > key; });
  if (sorted && next != object.members.end()) {
    std::size_t at = lineStart(text, next->keyStart);
    // Above the comment lines that introduce the next member.
    while (at > 0) {
      std::size_t const previous = lineStart(text, at - 1);
      if (previous <= object.open || !isBlankOrComment(text, previous, lineEnd(text, previous)) ||
          isBlank(text, previous, lineEnd(text, previous))) {
        break;
      }
      at = previous;
    }
    result.insert(at, memberIndent + member + "," + newline);
    return result;
  }
  // After the last member, keeping its trailing comma if it has one.
  result.insert(lastLineEnd,
                newline + memberIndent + member + (last.comma != NPOS ? "," : std::string{}));
  if (last.comma == NPOS) {
    result.insert(last.valueEnd, ",");
  }
  return result;
}

auto ManifestEditor::setDependency(std::string_view text, std::string_view section,
                                   std::string_view key, std::string_view valueJson)
    -> std::string {
  Scanner scanner(text);
  Object const root = scanner.object(0);
  // The top-level fields' indentation, and one level of it.
  std::string rootIndent = "  ";
  if (!root.members.empty() &&
      isBlank(text, lineStart(text, root.members.front().keyStart), root.members.front().keyStart) &&
      lineStart(text, root.members.front().keyStart) > root.open) {
    rootIndent = indentOf(text, root.members.front().keyStart);
  }
  std::string const unit = rootIndent.empty() ? "  " : rootIndent;

  auto found = std::ranges::find_if(
      root.members, [&section](const Member& m) -> bool { return m.key == section; });
  if (found == root.members.end()) {
    std::string const value = "{" + newlineOf(text) + rootIndent + unit + quote(key) + ": " +
                              std::string(valueJson) + newlineOf(text) + rootIndent + "}";
    // A new section goes last, never in sorted position among the top-level fields.
    return insertMember(text, root, section, value, rootIndent, /*sortedPosition=*/false);
  }

  Object const dependencies = scanner.object(found->valueStart);
  auto existing = std::ranges::find_if(
      dependencies.members, [&key](const Member& m) -> bool { return m.key == key; });
  std::string result(text);
  if (existing != dependencies.members.end()) {
    result.replace(existing->valueStart, existing->valueEnd - existing->valueStart, valueJson);
    return result;
  }
  std::string const memberIndent = dependencies.members.empty()
                                       ? indentOf(text, found->keyStart) + unit
                                       : indentOf(text, dependencies.members.back().keyStart);
  return insertMember(text, dependencies, key, valueJson, memberIndent, /*sortedPosition=*/true);
}

auto ManifestEditor::removeDependency(std::string_view text, std::string_view section,
                                      std::string_view key) -> std::optional<std::string> {
  Scanner scanner(text);
  Object const root = scanner.object(0);
  auto found = std::ranges::find_if(
      root.members, [&section](const Member& m) -> bool { return m.key == section; });
  if (found == root.members.end() || found->valueStart >= text.size() ||
      text[found->valueStart] != '{') {
    return std::nullopt;
  }
  Object const dependencies = scanner.object(found->valueStart);
  auto it = std::ranges::find_if(dependencies.members,
                                 [&key](const Member& m) -> bool { return m.key == key; });
  if (it == dependencies.members.end()) {
    return std::nullopt;
  }
  std::string result(text);
  if (dependencies.members.size() == 1) {
    result.replace(dependencies.open, dependencies.close - dependencies.open + 1, "{}");
    return result;
  }
  const Member& member = *it;
  const Member* previous = it == dependencies.members.begin() ? nullptr : &*(it - 1);
  bool const isLast = it + 1 == dependencies.members.end();
  std::size_t const end = member.comma != NPOS ? member.comma + 1 : member.valueEnd;
  std::size_t const start = lineStart(text, member.keyStart);
  std::size_t const endOfLine = lineEnd(text, end);
  bool const ownLine = isBlank(text, start, member.keyStart) &&
                       isBlankOrComment(text, end, endOfLine) && start > dependencies.open &&
                       endOfLine < dependencies.close;
  if (ownLine) {
    std::size_t lineBreak = endOfLine;
    if (lineBreak < text.size() && text[lineBreak] == '\r') {
      ++lineBreak;
    }
    if (lineBreak < text.size() && text[lineBreak] == '\n') {
      ++lineBreak;
    }
    result.erase(start, lineBreak - start);
    // The new last member keeps no comma the old last one did not have.
    if (isLast && member.comma == NPOS && previous != nullptr && previous->comma != NPOS) {
      result.erase(previous->comma, 1);
    }
    return result;
  }
  if (member.comma != NPOS) {
    std::size_t after = member.comma + 1;
    while (after < text.size() && (text[after] == ' ' || text[after] == '\t')) {
      ++after;
    }
    result.erase(member.keyStart, after - member.keyStart);
  } else if (previous != nullptr && previous->comma != NPOS) {
    result.erase(previous->comma, member.valueEnd - previous->comma);
  } else {
    result.erase(member.keyStart, member.valueEnd - member.keyStart);
  }
  return result;
}
