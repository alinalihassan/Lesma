#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/SourceMgr.h>

#include <sysexits.h>

#include "liblesma/Common/LesmaError.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {
class LexerError : public LesmaErrorWithExitCode<EX_DATAERR> {
  using LesmaErrorWithExitCode<EX_DATAERR>::LesmaErrorWithExitCode;
};

class Lexer {
public:
  explicit Lexer(const std::shared_ptr<llvm::SourceMgr>& srcMgr,
                 std::vector<AnalysisDiagnostic>* diagnosticSink = nullptr,
                 std::string diagnosticFilePath = {})
      : curBuffer(srcMgr->getMemoryBuffer(srcMgr->getNumBuffers())),
        beginLoc(llvm::SMLoc::getFromPointer(curBuffer->getBufferStart())),
        loc(llvm::SMLoc::getFromPointer(curBuffer->getBufferStart())), srcMgr(srcMgr),
        diagnosticSink(diagnosticSink), diagnosticFilePath(std::move(diagnosticFilePath)) {}
  ~Lexer() = default;

  Lexer(const Lexer&) = delete;
  auto operator=(const Lexer&) -> Lexer& = delete;
  Lexer(Lexer&&) = default;
  auto operator=(Lexer&&) -> Lexer& = default;

  /** String escapes: the letter after the backslash and the character it stands for. */
  static constexpr std::pair<char, char> STRING_ESCAPES[] = {
      {'n', '\n'}, {'r', '\r'},   {'t', '\t'},  {'b', '\b'},  {'0', '\0'},
      {'"', '"'},  {'e', '\x1B'}, {'\'', '\''}, {'\\', '\\'}, {'$', '$'}};

  auto scanAll() -> void;
  [[nodiscard]] auto getTokens() -> std::vector<Token*>;

private:
  auto scanOne(bool continuation = false) -> std::unique_ptr<Token>;

  auto scanStringChunk(bool inTemplate) -> std::unique_ptr<Token>;
  enum class StringScanStep { Continue, ClosedQuote, StartInterpolation };
  auto scanStringContentUnit(std::string& acc) -> StringScanStep;
  auto scanHexByteEscape(llvm::SMLoc backslashLoc, std::string& acc) -> void;
  auto scanUnicodeEscape(llvm::SMLoc backslashLoc, std::string& acc) -> void;
  static auto hexDigitValue(char c) -> unsigned;
  static auto appendUtf8(uint32_t codePoint, std::string& out) -> void;
  static constexpr int MAX_UNICODE_ESCAPE_DIGITS = 6;
  static constexpr uint32_t SURROGATE_FIRST = 0xD800U;
  static constexpr uint32_t SURROGATE_LAST = 0xDFFFU;
  static constexpr uint32_t MAX_UNICODE_SCALAR = 0x10FFFFU;
  auto scanLineComment() -> std::unique_ptr<Token>;
  auto scanBlockComment() -> std::unique_ptr<Token>;
  auto advanceWithNewlineTracking() -> char;

  auto matchAndAdvance(char expected) -> bool;

  auto peek(int offset = 0) -> char;

  static auto isDigit(char c) -> bool { return c >= '0' && c <= '9'; }

  static auto isHexDigit(char c) -> bool {
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  }

  static auto isOctalDigit(char c) -> bool { return c >= '0' && c <= '7'; }

  static auto isAlpha(char c) -> bool {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  }

  static auto isAlphaNumeric(char c) -> bool { return isAlpha(c) || isDigit(c); }

  auto addNumToken() -> std::unique_ptr<Token>;
  /** The rest of a `0b` / `0o` / `0x` literal (the `0` is consumed); \p name is "binary", ... */
  auto scanRadixLiteral(std::string_view name, char prefix, bool (*isRadixDigit)(char))
      -> std::unique_ptr<Token>;
  /** Consumes digits of the radix and the `_` separators between them (reporting misplaced ones);
   * true if it consumed a digit (or \p afterDigit: the one before was a digit). */
  auto skipDigits(bool (*isRadixDigit)(char), bool afterDigit = false) -> bool;
  /** Consumes `.digits` if it follows; true if it did. */
  auto consumeFraction() -> bool;
  /** Consumes a float exponent (`e`/`E`, optional sign, digits) if one follows; true if it did. */
  auto consumeExponent() -> bool;

  auto makeToken(TokenType type) -> std::unique_ptr<Token>;
  auto makeToken(TokenType type, const std::string& value) -> std::unique_ptr<Token>;
  /** A numeric literal token: its value is the text without `_` separators. */
  auto makeNumberToken(TokenType type) -> std::unique_ptr<Token>;

  [[nodiscard]] auto currentSpan() const -> llvm::SMRange { return llvm::SMRange{beginLoc, loc}; }

  auto lexError(llvm::SMRange span, const std::string& msg) -> void;

  /** Consume until after the next `\n`, or EOF. Updates col. */
  auto skipRestOfPhysicalLine() -> void;

  auto isAtEnd() -> bool { return curPos >= curBuffer->getBufferSize(); }

  // Helper to get pointer at current position for SMLoc (isolates pointer
  // arithmetic)
  [[nodiscard]] auto getLocPointer() const -> const char* {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    return curBuffer->getBufferStart() + curPos;
  }

  // Helper to get character at specific position (isolates array subscript)
  [[nodiscard]] auto getCharAt(size_t pos) const -> char {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    return curBuffer->getBufferStart()[pos];
  }

  auto lastChar() -> char;

  auto advance() -> char;

  auto getLastToken() -> Token*;
  auto addIdentifierToken() -> std::unique_ptr<Token>;

  /** Returns false if the caller should immediately `return scanOne(continuation)`. */
  auto handleWhitespace(char c) -> bool;
  auto handleIndentation(bool continuation) -> void;
  auto fallback() -> void;

  const llvm::MemoryBuffer* curBuffer;
  size_t curPos = 0;
  unsigned int col = 1;
  llvm::SMLoc beginLoc;
  llvm::SMLoc loc;
  std::vector<std::unique_ptr<Token>> tokens;
  std::shared_ptr<llvm::SourceMgr> srcMgr;
  std::vector<AnalysisDiagnostic>* diagnosticSink = nullptr;
  std::string diagnosticFilePath;

  std::optional<char> firstIndentChar;
  int level = 0;

  std::deque<std::unique_ptr<Token>> pendingTokens;
  /** Nested `${ ... }`; incremented on `${`, decremented on closing `}`. */
  int templateInterpolationDepth = 0;
  bool resumeTemplateStringChunk = false;

  auto resetTokenBeg() -> void;
};
} // namespace lesma
