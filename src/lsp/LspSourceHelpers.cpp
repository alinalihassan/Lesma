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

auto bufferByteOffsetFromLspUtf8Position(llvm::StringRef utf8Text, unsigned line,
                                         unsigned characterUtf8) -> std::size_t {
  std::size_t lineStart = 0U;
  for (unsigned i = 0U; i < line; ++i) {
    std::size_t const newline = utf8Text.find('\n', lineStart);
    if (newline == llvm::StringRef::npos) {
      return utf8Text.size();
    }
    lineStart = newline + 1U;
  }
  // A character past the end of the line means its end.
  return std::min(lineStart + characterUtf8,
                  std::min(utf8Text.find('\n', lineStart), utf8Text.size()));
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
      .character = static_cast<unsigned>(before.size() - lineStart),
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
