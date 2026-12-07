#pragma once

#include <cstddef>
#include <string>

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/SourceMgr.h>

#include <lsp/types.h>

namespace lesma::lsp_srv {

/** What an LSP position's `character` counts: the encoding `initialize` agreed on with the client.
 * Sources are UTF-8, so UTF-8 positions are byte columns; UTF-16 (the protocol's default, which
 * VS Code's Monaco, Zed and JetBrains use) and UTF-32 count the line's text up to the column.
 * One per process: a process serves one client. */
class PositionEncoding {
public:
  /** The client's first encoding, in its order of preference; UTF-16 if it names none. */
  [[nodiscard]] static auto
  negotiate(const ::lsp::Opt<::lsp::Array<::lsp::PositionEncodingKindEnum>>& offered)
      -> ::lsp::PositionEncodingKind;
  /** Positions use \p encoding from now on (UTF-16 until `initialize` chooses). */
  static auto use(::lsp::PositionEncodingKind encoding) -> void;
  /** How many code units of the current encoding the UTF-8 text \p utf8 is. */
  [[nodiscard]] static auto unitsIn(llvm::StringRef utf8) -> unsigned;
  /** Bytes of the longest prefix of \p utf8Line that is at most \p units code units (all of it if
   * it is shorter). */
  [[nodiscard]] static auto bytesForUnits(llvm::StringRef utf8Line, unsigned units) -> std::size_t;

private:
  static auto slot() -> ::lsp::PositionEncodingKind&;
};

/** \p line is 0-based, \p character 0-based code units of the negotiated encoding from the start
 * of that line. Returns a byte offset into \p utf8Text. */
[[nodiscard]] auto bufferByteOffsetFromLspPosition(llvm::StringRef utf8Text, unsigned line,
                                                   unsigned character) -> std::size_t;

/** The LSP position (in the negotiated encoding) of byte \p offset in \p utf8Text. */
[[nodiscard]] auto lspPositionAtBufferOffset(llvm::StringRef utf8Text, std::size_t offset)
    -> ::lsp::Position;

/** Byte offset of \p loc within \p bufferId (0 if \p loc is invalid, not in that buffer, or the
 * buffer is missing). */
[[nodiscard]] auto getOffsetFromSMLoc(llvm::SourceMgr* srcMgr, unsigned bufferId, llvm::SMLoc loc)
    -> unsigned;

/** True if both ranges are valid and refer to the same source extent in \p bufferId. */
[[nodiscard]] auto smRangesEqual(llvm::SourceMgr* srcMgr, unsigned bufferId, llvm::SMRange lhs,
                                 llvm::SMRange rhs) -> bool;

/** Extracts a slash-star-star doc comment immediately above the declaration line (blank lines
 * between the comment block and the declaration are skipped). Lines are normalized and joined
 * with Markdown hard breaks (`  \\n`) so each source line renders on its own line in LSP
 * Markdown (hover, completion docs). Plain non-doc block comments are ignored. */
[[nodiscard]] auto extractBlockCommentDocumentationAboveDecl(llvm::StringRef buffer,
                                                             std::size_t declarationByteOffset)
    -> std::string;

/** If there is no slash-star-star doc block, collects contiguous slash-slash line comments
 * immediately above the declaration (blank lines between those comments and the declaration are
 * skipped). Each line's comment prefix and one following space are stripped; lines are joined
 * with Markdown hard breaks. */
[[nodiscard]] auto extractLineCommentDocumentationAboveDecl(llvm::StringRef buffer,
                                                            std::size_t declarationByteOffset)
    -> std::string;

} // namespace lesma::lsp_srv
