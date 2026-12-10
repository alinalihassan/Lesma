#include "LspSourceHelpers.h"

#include <algorithm>
#include <vector>

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>

namespace lesma::lsp_srv {

namespace {

/** The lines above the one containing \p offset, top first, without the blank lines just above
 * it. */
[[nodiscard]] auto linesAboveDeclaration(llvm::StringRef buffer, std::size_t offset)
    -> llvm::SmallVector<llvm::StringRef> {
  llvm::SmallVector<llvm::StringRef> lines;
  if (buffer.empty() || offset > buffer.size()) {
    return lines;
  }
  buffer.take_front(offset).split(lines, '\n');
  lines.pop_back(); // the declaration's own line
  while (!lines.empty() && lines.back().trim().empty()) {
    lines.pop_back();
  }
  return lines;
}

[[nodiscard]] auto normalizeBlockCommentLine(llvm::StringRef line, bool isFirst, bool isLast)
    -> std::string {
  llvm::StringRef t = line.ltrim(" \t\r");
  if (isFirst) {
    size_t const start = t.find("/*");
    if (start != llvm::StringRef::npos) {
      t = t.drop_front(start + 2);
    }
  }
  if (isLast) {
    size_t const end = t.rfind("*/");
    if (end != llvm::StringRef::npos) {
      t = t.take_front(end);
    }
  }
  t = t.ltrim(" \t");
  if (t.starts_with("*")) {
    t = t.drop_front(1).ltrim(" \t");
  }
  return std::string(t);
}

[[nodiscard]] auto lineCommentBody(llvm::StringRef line) -> std::string {
  llvm::StringRef t = line.ltrim(" \t\r").drop_front(2); // a line comment
  if (t.starts_with(" ")) {
    t = t.drop_front(1);
  }
  return std::string(t);
}

[[nodiscard]] auto isLineCommentLine(llvm::StringRef line) -> bool {
  return line.ltrim(" \t\r").starts_with("//");
}

} // namespace

auto PositionEncoding::slot() -> ::lsp::PositionEncodingKind& {
  static ::lsp::PositionEncodingKind encoding = ::lsp::PositionEncodingKind::UTF16;
  return encoding;
}

auto PositionEncoding::negotiate(
    const ::lsp::Opt<::lsp::Array<::lsp::PositionEncodingKindEnum>>& offered)
    -> ::lsp::PositionEncodingKind {
  if (offered) {
    for (::lsp::PositionEncodingKindEnum const& encoding : *offered) {
      if (!encoding.hasCustomValue()) {
        return encoding.index();
      }
    }
  }
  return ::lsp::PositionEncodingKind::UTF16;
}

auto PositionEncoding::use(::lsp::PositionEncodingKind encoding) -> void { slot() = encoding; }

auto PositionEncoding::unitsIn(llvm::StringRef utf8) -> unsigned {
  if (slot() == ::lsp::PositionEncodingKind::UTF8) {
    return static_cast<unsigned>(utf8.size());
  }
  bool const utf16 = slot() == ::lsp::PositionEncodingKind::UTF16;
  unsigned units = 0U;
  for (char const c : utf8) {
    auto const byte = static_cast<unsigned char>(c);
    if ((byte & 0xC0U) != 0x80U) { // not a continuation byte: a code point starts here
      // Code points past the BMP (4-byte sequences) are a surrogate pair in UTF-16.
      units += utf16 && byte >= 0xF0U ? 2U : 1U;
    }
  }
  return units;
}

auto PositionEncoding::bytesForUnits(llvm::StringRef utf8Line, unsigned units) -> std::size_t {
  if (slot() == ::lsp::PositionEncodingKind::UTF8) {
    return std::min<std::size_t>(units, utf8Line.size());
  }
  bool const utf16 = slot() == ::lsp::PositionEncodingKind::UTF16;
  unsigned counted = 0U;
  std::size_t i = 0U;
  while (i < utf8Line.size()) {
    auto const byte = static_cast<unsigned char>(utf8Line[i]);
    unsigned const width = utf16 && byte >= 0xF0U ? 2U : 1U;
    // A position inside a surrogate pair means the code point's start.
    if (counted + width > units) {
      break;
    }
    counted += width;
    ++i;
    while (i < utf8Line.size() && (static_cast<unsigned char>(utf8Line[i]) & 0xC0U) == 0x80U) {
      ++i;
    }
  }
  return i;
}

auto bufferByteOffsetFromLspPosition(llvm::StringRef utf8Text, unsigned line, unsigned character)
    -> std::size_t {
  std::size_t lineStart = 0U;
  for (unsigned i = 0U; i < line; ++i) {
    std::size_t const newline = utf8Text.find('\n', lineStart);
    if (newline == llvm::StringRef::npos) {
      return utf8Text.size();
    }
    lineStart = newline + 1U;
  }
  // A character past the end of the line means its end.
  std::size_t const lineEnd = std::min(utf8Text.find('\n', lineStart), utf8Text.size());
  return lineStart + PositionEncoding::bytesForUnits(utf8Text.slice(lineStart, lineEnd), character);
}

auto getOffsetFromSMLoc(llvm::SourceMgr* srcMgr, unsigned bufferId, llvm::SMLoc loc) -> unsigned {
  if (srcMgr == nullptr || !loc.isValid()) {
    return 0U;
  }
  if (srcMgr->FindBufferContainingLoc(loc) != bufferId) {
    return 0U;
  }
  auto const* buf = srcMgr->getMemoryBuffer(bufferId);
  if (buf == nullptr) {
    return 0U;
  }
  return static_cast<unsigned>(loc.getPointer() - buf->getBufferStart());
}

auto smRangesEqual(llvm::SourceMgr* srcMgr, unsigned bufferId, llvm::SMRange lhs, llvm::SMRange rhs)
    -> bool {
  if (!lhs.Start.isValid() || !lhs.End.isValid() || !rhs.Start.isValid() || !rhs.End.isValid()) {
    return false;
  }
  // Within one buffer, equal offsets are equal pointers.
  auto const inBuffer = [&](llvm::SMLoc loc) -> bool {
    return srcMgr == nullptr || srcMgr->FindBufferContainingLoc(loc) == bufferId;
  };
  return inBuffer(lhs.Start) && inBuffer(lhs.End) && inBuffer(rhs.Start) && inBuffer(rhs.End) &&
         lhs.Start == rhs.Start && lhs.End == rhs.End;
}

auto lspPositionAtBufferOffset(llvm::StringRef utf8Text, std::size_t offset) -> ::lsp::Position {
  llvm::StringRef const before = utf8Text.take_front(offset);
  std::size_t const lineStart = before.rfind('\n') + 1U; // npos + 1 == 0: the first line
  return ::lsp::Position{
      .line = static_cast<unsigned>(before.count('\n')),
      .character = PositionEncoding::unitsIn(before.drop_front(lineStart)),
  };
}

auto extractBlockCommentDocumentationAboveDecl(llvm::StringRef buffer,
                                               std::size_t declarationByteOffset) -> std::string {
  llvm::SmallVector<llvm::StringRef> const lines =
      linesAboveDeclaration(buffer, declarationByteOffset);
  if (lines.empty() || !lines.back().ltrim(" \t\r").contains("*/")) {
    return {};
  }
  // Up to the line that opens the doc block (to the top of the file if none does).
  size_t const last = lines.size() - 1U;
  size_t first = 0U;
  size_t startLine = last;
  for (size_t c = last + 1U; c-- > 0U;) {
    llvm::StringRef const trimmed = lines[c].ltrim(" \t\r");
    if (trimmed.contains("/**")) {
      first = startLine = c;
      break;
    }
    if (trimmed.contains("/*")) {
      return {};
    }
  }
  std::vector<std::string> body;
  for (size_t i = first; i <= last; ++i) {
    body.push_back(normalizeBlockCommentLine(lines[i], i == first, startLine + i - first == last));
  }
  return llvm::join(body, "  \n"); // Markdown hard breaks
}

auto extractLineCommentDocumentationAboveDecl(llvm::StringRef buffer,
                                              std::size_t declarationByteOffset) -> std::string {
  llvm::SmallVector<llvm::StringRef> const lines =
      linesAboveDeclaration(buffer, declarationByteOffset);
  size_t first = lines.size();
  while (first > 0U && isLineCommentLine(lines[first - 1U])) {
    --first;
  }
  std::vector<std::string> body;
  for (size_t i = first; i < lines.size(); ++i) {
    body.push_back(lineCommentBody(lines[i]));
  }
  return llvm::join(body, "  \n"); // Markdown hard breaks
}

} // namespace lesma::lsp_srv
