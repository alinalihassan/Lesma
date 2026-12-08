#pragma once

#include <cstddef>
#include <cstdint>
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
        bufStart(curBuffer->getBufferStart()), bufEnd(curBuffer->getBufferEnd()), ptr(bufStart),
        tokenStart(bufStart), lineStart(bufStart), srcMgr(srcMgr),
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

  /** When true, line and block comments are skipped without creating comment tokens. */
  auto setSkipComments(bool skip) noexcept -> void { skipComments = skip; }

  auto scanAll() -> void;
  [[nodiscard]] auto getTokens() -> std::vector<Token*>;
  [[nodiscard]] auto tokensView() const noexcept -> const std::vector<Token>& { return tokens; }

private:
  auto scanStringChunk(bool inTemplate) -> void;
  auto scanHexByteEscape(const char* backslashPtr, std::string& acc) -> void;
  auto scanUnicodeEscape(const char* backslashPtr, std::string& acc) -> void;
  static auto hexDigitValue(char c) noexcept -> unsigned;
  static auto appendUtf8(uint32_t codePoint, std::string& out) -> void;
  static constexpr int MAX_UNICODE_ESCAPE_DIGITS = 6;
  static constexpr uint32_t SURROGATE_FIRST = 0xD800U;
  static constexpr uint32_t SURROGATE_LAST = 0xDFFFU;
  static constexpr uint32_t MAX_UNICODE_SCALAR = 0x10FFFFU;

  auto scanLineComment() -> void;
  auto scanBlockComment() -> void;

  static auto isDigit(char c) noexcept -> bool { return c >= '0' && c <= '9'; }

  static auto isHexDigit(char c) noexcept -> bool {
    return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  }

  static auto isOctalDigit(char c) noexcept -> bool { return c >= '0' && c <= '7'; }

  static auto isAlpha(char c) noexcept -> bool {
    const unsigned char u = static_cast<unsigned char>(c);
    return ((u | 0x20U) >= 'a' && (u | 0x20U) <= 'z') || c == '_';
  }

  auto scanNumber() -> void;
  auto scanRadixLiteral(std::string_view name, char prefix, bool (*isRadixDigit)(char)) -> void;
  auto skipDigits(bool (*isRadixDigit)(char), bool& sawUnderscore, bool afterDigit = false) -> bool;
  auto consumeFraction(bool& sawUnderscore) -> bool;
  auto consumeExponent(bool& sawUnderscore) -> bool;

  [[nodiscard]] static auto makeSpan(const char* start, const char* end) noexcept -> llvm::SMRange {
    return llvm::SMRange{llvm::SMLoc::getFromPointer(start), llvm::SMLoc::getFromPointer(end)};
  }
  [[nodiscard]] auto currentSpan() const noexcept -> llvm::SMRange {
    return makeSpan(tokenStart, ptr);
  }

  auto emitToken(TokenType type) -> void {
    tokens.emplace_back(type, std::string_view(tokenStart, static_cast<size_t>(ptr - tokenStart)),
                        makeSpan(tokenStart, ptr));
    hadCommentSinceLastToken = false;
  }
  auto emitToken(TokenType type, std::string_view lexeme) -> void {
    tokens.emplace_back(type, lexeme, makeSpan(tokenStart, ptr));
    hadCommentSinceLastToken = false;
  }
  auto emitOwnedToken(TokenType type, std::string&& value) -> void {
    ownedLexemes.push_back(std::move(value));
    tokens.emplace_back(type, std::string_view(ownedLexemes.back()), makeSpan(tokenStart, ptr));
    hadCommentSinceLastToken = false;
  }
  auto emitNumberToken(TokenType type, bool sawUnderscore) -> void;

  auto lexError(llvm::SMRange span, const std::string& msg) -> void;
  auto skipRestOfPhysicalLine() -> void;
  auto handleIndentation(bool continuation) -> void;

  const llvm::MemoryBuffer* curBuffer;
  const char* bufStart;
  const char* bufEnd;
  const char* ptr;
  const char* tokenStart;
  const char* lineStart;

  std::vector<Token> tokens;
  std::deque<std::string> ownedLexemes;
  std::shared_ptr<llvm::SourceMgr> srcMgr;
  std::vector<AnalysisDiagnostic>* diagnosticSink = nullptr;
  std::string diagnosticFilePath;

  std::optional<char> firstIndentChar;
  int level = 0;
  int templateInterpolationDepth = 0;
  bool skipComments = false;
  bool hadCommentSinceLastToken = false;
};
} // namespace lesma
