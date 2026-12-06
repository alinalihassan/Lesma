#pragma once

#include <cstddef>
#include <string>

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/SourceMgr.h>

#include <lsp/types.h>

namespace lesma::lsp_srv {

/** With LSP UTF-8 position encoding: \p line is 0-based, \p characterUtf8 is 0-based UTF-8 code
 * units (bytes) from the start of that line. Returns a byte offset into \p utf8Text. */
[[nodiscard]] auto bufferByteOffsetFromLspUtf8Position(llvm::StringRef utf8Text, unsigned line,
                                                       unsigned characterUtf8) -> std::size_t;

/** The LSP position (UTF-8 code units) of byte \p offset in \p utf8Text. */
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
