#include "Lexer.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llvm/Support/SMLoc.h>

#include <fmt/core.h>
#include <fmt/format.h>

#include "liblesma/Frontend/SimdLexer.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Lexer::getTokens() -> std::vector<Token*> {
  std::vector<Token*> result;
  result.reserve(tokens.size());
  for (Token& tok : tokens) {
    result.push_back(&tok);
  }
  return result;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Lexer::scanAll() -> void {
  const size_t bufLen = static_cast<size_t>(bufEnd - bufStart);
  // Empirically Lesma source produces ~1 token per 4-5 bytes; reserving upfront eliminates
  // repeated vector reallocations during lexing.
  tokens.reserve(bufLen / 4U + 16U);

  auto matchNext = [this](char expected) noexcept -> bool {
    if (ptr < bufEnd && *ptr == expected) {
      ++ptr;
      return true;
    }
    return false;
  };

  bool continuation = false;
  bool resumeTemplate = false;

  while (true) {
    if (resumeTemplate) {
      resumeTemplate = false;
      tokenStart = ptr;
      scanStringChunk(true);
      continuation = false;
      continue;
    }
    if (ptr >= bufEnd) {
      tokens.emplace_back(TokenType::EOF_TOKEN, std::string_view("EOF"),
                          makeSpan(tokenStart, ptr));
      return;
    }

    tokenStart = ptr;
    const char c = *ptr++;

    // Fast path for the most common token classes: whitespace, identifiers, digits, punctuation.
    if (c == ' ') {
      if (level != 0) {
        if (!firstIndentChar.has_value()) {
          firstIndentChar = ' ';
        } else if (*firstIndentChar != ' ') {
          lexError(currentSpan(), fmt::format("Mixed indentation, first indentation character is: {}",
                                              *firstIndentChar));
          skipRestOfPhysicalLine();
          firstIndentChar.reset();
          continue;
        }
      }
      // Single space mid-line: 1-cycle fast path before SIMD run skip.
      const bool wasLineStart = (tokenStart == lineStart);
      if (!wasLineStart && (ptr >= bufEnd || *ptr != ' ')) {
        continue;
      }
      ptr = simd::skipSpaces(ptr, bufEnd);
      if (wasLineStart) {
        ptr = tokenStart; // rewind so handleIndentation sees full leading whitespace
        handleIndentation(false);
      }
      continue;
    }

    if (isAlpha(c)) {
      // Fast-path short 1-4 byte identifiers before entering 16-byte SIMD scan.
      auto isIdentChar = [](char ch) noexcept -> bool {
        const unsigned char u = static_cast<unsigned char>(ch);
        return ((u | 0x20U) >= 'a' && (u | 0x20U) <= 'z') || (u >= '0' && u <= '9') || u == '_';
      };
      if (ptr < bufEnd && isIdentChar(*ptr)) {
        ++ptr;
        if (ptr < bufEnd && isIdentChar(*ptr)) {
          ++ptr;
          if (ptr < bufEnd && isIdentChar(*ptr)) {
            ++ptr;
            if (ptr < bufEnd && isIdentChar(*ptr)) {
              ptr = simd::scanIdentRest(ptr + 1, bufEnd);
            }
          }
        }
      }
      const std::string_view id(tokenStart, static_cast<size_t>(ptr - tokenStart));
      const TokenType lastType =
          (!tokens.empty() && !hadCommentSinceLastToken) ? tokens.back().type : TokenType::NULL_TOKEN;
      const TokenType type = Token::getIdentifierType(id, lastType);
      if (type == TokenType::ELSE_IF || type == TokenType::IS_NOT) {
        tokens.back() = Token(type, id, makeSpan(tokenStart, ptr));
        hadCommentSinceLastToken = false;
      } else {
        emitToken(type, id);
      }
      continuation = false;
      continue;
    }

    if (isDigit(c)) {
      scanNumber();
      continuation = false;
      continue;
    }

    switch (c) {
    case '\n':
      lineStart = ptr;
      if (!continuation) {
        tokens.emplace_back(TokenType::NEWLINE, std::string_view("NEWLINE"),
                            makeSpan(tokenStart, ptr));
        hadCommentSinceLastToken = false;
      }
      handleIndentation(continuation);
      continuation = false;
      break;
    case '\t':
    case '\r':
      if (level != 0) {
        if (!firstIndentChar.has_value()) {
          firstIndentChar = c;
        } else if (*firstIndentChar != c) {
          lexError(currentSpan(), fmt::format("Mixed indentation, first indentation character is: {}",
                                              *firstIndentChar));
          skipRestOfPhysicalLine();
          firstIndentChar.reset();
          break;
        }
      }
      if (tokenStart == lineStart && c == '\r') {
        handleIndentation(false);
      }
      break;
    case '(':
      level++;
      emitToken(TokenType::LEFT_PAREN);
      continuation = false;
      break;
    case ')':
      level--;
      emitToken(TokenType::RIGHT_PAREN);
      continuation = false;
      break;
    case '[':
      level++;
      emitToken(TokenType::LEFT_SQUARE);
      continuation = false;
      break;
    case ']':
      level--;
      emitToken(TokenType::RIGHT_SQUARE);
      continuation = false;
      break;
    case '{':
      level++;
      emitToken(TokenType::LEFT_BRACE);
      continuation = false;
      break;
    case '}':
      if (templateInterpolationDepth > 0) {
        templateInterpolationDepth--;
        resumeTemplate = true;
        emitToken(TokenType::STRING_TEMPLATE_EXPR_END, "}");
      } else {
        level--;
        emitToken(TokenType::RIGHT_BRACE);
      }
      continuation = false;
      break;
    case ':':
      emitToken(TokenType::COLON);
      continuation = false;
      break;
    case ',':
      emitToken(TokenType::COMMA);
      continuation = false;
      break;
    case '.':
      if (matchNext('.')) {
        emitToken(matchNext('.') ? TokenType::ELLIPSIS : TokenType::RANGE);
      } else {
        emitToken(TokenType::DOT);
      }
      continuation = false;
      break;
    case '=':
      if (matchNext('>')) {
        emitToken(TokenType::FAT_ARROW);
      } else {
        emitToken(matchNext('=') ? TokenType::EQUAL_EQUAL : TokenType::EQUAL);
      }
      continuation = false;
      break;
    case '"':
      scanStringChunk(false);
      continuation = false;
      break;
    case '-':
      if (matchNext('>')) {
        emitToken(TokenType::ARROW);
      } else {
        emitToken(matchNext('=') ? TokenType::MINUS_EQUAL : TokenType::MINUS);
      }
      continuation = false;
      break;
    case '+':
      emitToken(matchNext('=') ? TokenType::PLUS_EQUAL : TokenType::PLUS);
      continuation = false;
      break;
    case '*':
      if (matchNext('*')) {
        emitToken(matchNext('=') ? TokenType::POWER_EQUAL : TokenType::POWER);
      } else {
        emitToken(matchNext('=') ? TokenType::STAR_EQUAL : TokenType::STAR);
      }
      continuation = false;
      break;
    case '/':
      if (matchNext('/')) {
        scanLineComment();
      } else if (matchNext('*')) {
        scanBlockComment();
      } else {
        emitToken(matchNext('=') ? TokenType::SLASH_EQUAL : TokenType::SLASH);
      }
      continuation = false;
      break;
    case '<':
      if (matchNext('<')) {
        emitToken(matchNext('=') ? TokenType::SHIFT_LEFT_EQUAL : TokenType::SHIFT_LEFT);
      } else {
        emitToken(matchNext('=') ? TokenType::LESS_EQUAL : TokenType::LESS);
      }
      continuation = false;
      break;
    case '>':
      if (matchNext('>')) {
        emitToken(matchNext('=') ? TokenType::SHIFT_RIGHT_EQUAL : TokenType::SHIFT_RIGHT);
      } else {
        emitToken(matchNext('=') ? TokenType::GREATER_EQUAL : TokenType::GREATER);
      }
      continuation = false;
      break;
    case '!':
      emitToken(matchNext('=') ? TokenType::BANG_EQUAL : TokenType::BANG);
      continuation = false;
      break;
    case '|':
      emitToken(matchNext('=') ? TokenType::PIPE_EQUAL : TokenType::PIPE);
      continuation = false;
      break;
    case '?':
      if (matchNext('?')) {
        emitToken(matchNext('=') ? TokenType::NULL_COALESCE_EQUAL : TokenType::NULL_COALESCE);
      } else {
        emitToken(TokenType::QUESTION);
      }
      continuation = false;
      break;
    case ';':
      emitToken(TokenType::SEMICOLON);
      continuation = false;
      break;
    case '&':
      emitToken(matchNext('=') ? TokenType::AMPERSAND_EQUAL : TokenType::AMPERSAND);
      continuation = false;
      break;
    case '~':
      emitToken(TokenType::TILDE);
      continuation = false;
      break;
    case '@':
      emitToken(TokenType::AT);
      continuation = false;
      break;
    case '%':
      emitToken(matchNext('=') ? TokenType::MOD_EQUAL : TokenType::MOD);
      continuation = false;
      break;
    case '^':
      emitToken(matchNext('=') ? TokenType::XOR_EQUAL : TokenType::XOR);
      continuation = false;
      break;
    case '\\': {
      continuation = true;
      char next = ptr < bufEnd ? *ptr++ : '\0';
      while (true) {
        if (next == ' ' || next == '\r' || next == '\t') {
          next = ptr < bufEnd ? *ptr++ : '\0';
        } else if (next == '/' && ptr < bufEnd && *ptr == '/') {
          ptr = simd::findByte(ptr, bufEnd, '\n');
          next = ptr < bufEnd ? *ptr++ : '\0';
          break;
        } else {
          break;
        }
      }
      if (next != '\n') {
        lexError(currentSpan(),
                 fmt::format("Newline expected after line continuation, found {}", next));
        skipRestOfPhysicalLine();
        continuation = false;
        break;
      }
      lineStart = ptr;
      break;
    }
    default:
      lexError(currentSpan(), fmt::format("Unexpected character: {}", c));
      break;
    }
  }
}

auto Lexer::handleIndentation(bool continuation) -> void {
  ptr = simd::skipSpacesAndTabs(ptr, bufEnd);
  const char next = ptr < bufEnd ? *ptr : '\0';

  if (continuation || level != 0 || next == '\n' || next == '\r') {
    if (level == 0 && next == '\n' && !tokens.empty() && tokens.back().type == TokenType::NEWLINE) {
      tokens.pop_back();
    }
    return;
  }
  firstIndentChar.reset();
}

auto Lexer::scanLineComment() -> void {
  ptr = simd::findByte(ptr, bufEnd, '\n');
  if (!skipComments) {
    emitToken(TokenType::LINE_COMMENT);
  } else {
    hadCommentSinceLastToken = true;
  }
}

auto Lexer::scanBlockComment() -> void {
  while (ptr < bufEnd) {
    ptr = simd::findStarOrNewline(ptr, bufEnd);
    if (ptr >= bufEnd) {
      break;
    }
    const char c = *ptr++;
    if (c == '\n') {
      lineStart = ptr;
    } else if (c == '*' && ptr < bufEnd && *ptr == '/') {
      ++ptr;
      if (!skipComments) {
        emitToken(TokenType::BLOCK_COMMENT);
      } else {
        hadCommentSinceLastToken = true;
      }
      return;
    }
  }
  lexError(currentSpan(), "Unterminated block comment.");
  if (!skipComments) {
    emitToken(TokenType::BLOCK_COMMENT);
  } else {
    hadCommentSinceLastToken = true;
  }
}

auto Lexer::hexDigitValue(char c) noexcept -> unsigned {
  if (isDigit(c)) {
    return static_cast<unsigned>(c - '0');
  }
  if (c >= 'a' && c <= 'f') {
    return static_cast<unsigned>(c - 'a') + 10U;
  }
  return static_cast<unsigned>(c - 'A') + 10U;
}

auto Lexer::appendUtf8(uint32_t codePoint, std::string& out) -> void {
  if (codePoint < 0x80U) {
    out.push_back(static_cast<char>(codePoint));
  } else if (codePoint < 0x800U) {
    out.push_back(static_cast<char>(0xC0U | (codePoint >> 6U)));
    out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
  } else if (codePoint < 0x10000U) {
    out.push_back(static_cast<char>(0xE0U | (codePoint >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((codePoint >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
  } else {
    out.push_back(static_cast<char>(0xF0U | (codePoint >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((codePoint >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((codePoint >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (codePoint & 0x3FU)));
  }
}

auto Lexer::scanHexByteEscape(const char* backslashPtr, std::string& acc) -> void {
  ++ptr; // consume 'x'
  unsigned value = 0;
  int digits = 0;
  while (digits < 2 && ptr < bufEnd && isHexDigit(*ptr)) {
    value = (value * 16U) + hexDigitValue(*ptr++);
    ++digits;
  }
  if (digits < 2) {
    lexError(makeSpan(backslashPtr, ptr),
             "Invalid escape sequence: `\\x` takes exactly two hex digits (`\\x1b`)");
    return;
  }
  acc.push_back(static_cast<char>(value));
}

auto Lexer::scanUnicodeEscape(const char* backslashPtr, std::string& acc) -> void {
  ++ptr; // consume 'u'
  if (ptr >= bufEnd || *ptr != '{') {
    lexError(makeSpan(backslashPtr, ptr),
             "Invalid escape sequence: `\\u` takes hex digits in braces (`\\u{1F600}`)");
    return;
  }
  ++ptr; // consume '{'
  uint32_t value = 0;
  int digits = 0;
  while (ptr < bufEnd && isHexDigit(*ptr)) {
    if (digits < MAX_UNICODE_ESCAPE_DIGITS) {
      value = (value * 16U) + hexDigitValue(*ptr);
    }
    ++ptr;
    ++digits;
  }
  if (ptr >= bufEnd || *ptr != '}') {
    lexError(makeSpan(backslashPtr, ptr),
             "Invalid escape sequence: `\\u{` must be followed by hex digits and `}`");
    return;
  }
  ++ptr; // consume '}'
  const llvm::SMRange span = makeSpan(backslashPtr, ptr);
  if (digits == 0 || digits > MAX_UNICODE_ESCAPE_DIGITS) {
    lexError(span, "Invalid escape sequence: `\\u{...}` takes 1 to 6 hex digits");
    return;
  }
  if (value >= SURROGATE_FIRST && value <= SURROGATE_LAST) {
    lexError(span, fmt::format("Invalid escape sequence: U+{:04X} is a surrogate, not a Unicode "
                               "scalar value",
                               value));
    return;
  }
  if (value > MAX_UNICODE_SCALAR) {
    lexError(span, fmt::format("Invalid escape sequence: U+{:X} is above U+10FFFF, the largest "
                               "Unicode code point",
                               value));
    return;
  }
  appendUtf8(value, acc);
}

auto Lexer::scanStringChunk(bool inTemplate) -> void {
  const char* const openQuotePtr = tokenStart;
  const char* const contentStart = ptr;

  // Fast SIMD zero-copy path: scan straight to the first '"', '\\', '$', or '\n'.
  const char* stop = simd::scanStringPlain(ptr, bufEnd);
  if (stop < bufEnd && *stop == '"') {
    // Pure plain string with no escapes, no interpolation, and no newlines: zero allocations!
    ptr = stop + 1;
    tokenStart = inTemplate ? contentStart : openQuotePtr;
    emitToken(inTemplate ? TokenType::STRING_TEMPLATE_CHUNK : TokenType::STRING,
              std::string_view(contentStart, static_cast<size_t>(stop - contentStart)));
    return;
  }

  // General path: accumulate into std::string using bulk SIMD runs between special bytes.
  std::string acc;
  if (stop > contentStart) {
    acc.append(contentStart, static_cast<size_t>(stop - contentStart));
  }
  ptr = stop;
  bool startInterpolation = false;

  while (true) {
    if (ptr >= bufEnd) {
      tokenStart = contentStart;
      lexError(currentSpan(), "Unterminated string.");
      break;
    }
    const char ch = *ptr;
    if (ch == '"') {
      ++ptr;
      break;
    }
    if (ch == '\n') {
      acc.push_back('\n');
      ++ptr;
      lineStart = ptr;
    } else if (ch == '$') {
      if (ptr + 1 < bufEnd && ptr[1] == '{') {
        startInterpolation = true;
        break;
      }
      acc.push_back('$');
      ++ptr;
    } else if (ch == '\\') {
      const char* const backslashPtr = ptr++;
      if (ptr >= bufEnd) {
        tokenStart = contentStart;
        lexError(currentSpan(), "Unterminated string.");
        break;
      }
      const char esc = *ptr;
      if (esc == 'x') {
        scanHexByteEscape(backslashPtr, acc);
      } else if (esc == 'u') {
        scanUnicodeEscape(backslashPtr, acc);
      } else {
        const auto found =
            std::ranges::find(STRING_ESCAPES, esc, &std::pair<char, char>::first);
        if (found == std::end(STRING_ESCAPES)) {
          const std::string written =
              esc == '\n' ? std::string("a line break") : fmt::format("`\\{}`", esc);
          ++ptr;
          lexError(makeSpan(backslashPtr, ptr),
                   fmt::format("Unknown escape sequence {}: the escapes are \\n \\r \\t \\b \\0 \\e "
                               "\\\" \\' \\\\ \\$, \\xHH and \\u{{H...}}",
                               written));
        } else {
          acc.push_back(found->second);
          ++ptr;
        }
      }
    }
    const char* const runStart = ptr;
    ptr = simd::scanStringPlain(ptr, bufEnd);
    if (ptr > runStart) {
      acc.append(runStart, static_cast<size_t>(ptr - runStart));
    }
  }

  tokenStart = inTemplate ? contentStart : openQuotePtr;
  if (startInterpolation) {
    const char* const exprStart = ptr;
    emitOwnedToken(TokenType::STRING_TEMPLATE_CHUNK, std::move(acc));
    ptr += 2; // consume "${"
    tokens.emplace_back(TokenType::STRING_TEMPLATE_EXPR_START, std::string_view("${"),
                        makeSpan(exprStart, ptr));
    hadCommentSinceLastToken = false;
    templateInterpolationDepth++;
  } else if (!inTemplate) {
    emitOwnedToken(TokenType::STRING, std::move(acc));
  } else {
    emitOwnedToken(TokenType::STRING_TEMPLATE_CHUNK, std::move(acc));
  }
}

auto Lexer::skipDigits(bool (*isRadixDigit)(char), bool& sawUnderscore, bool afterDigit) -> bool {
  bool any = afterDigit;
  while (ptr < bufEnd) {
    if (isRadixDigit == isDigit) {
      const char* const next = simd::scanDigits(ptr, bufEnd);
      if (next > ptr) {
        ptr = next;
        any = true;
      }
    } else if (isRadixDigit(*ptr)) {
      ++ptr;
      any = true;
      continue;
    }
    if (ptr >= bufEnd || *ptr != '_') {
      return any;
    }
    sawUnderscore = true;
    const char* const underscorePtr = ptr++;
    if (!any || ptr >= bufEnd || !isRadixDigit(*ptr)) {
      lexError(makeSpan(underscorePtr, ptr),
               "Invalid digit separator: `_` must be between two digits");
      while (ptr < bufEnd && *ptr == '_') {
        ++ptr;
      }
    }
  }
  return any;
}

auto Lexer::consumeFraction(bool& sawUnderscore) -> bool {
  if (ptr + 2 < bufEnd && *ptr == '.' && ptr[1] == '_' && isDigit(ptr[2])) {
    sawUnderscore = true;
    lexError(makeSpan(ptr + 1, ptr + 2),
             "Invalid digit separator: `_` must be between two digits");
    ptr += 2;
    skipDigits(isDigit, sawUnderscore);
    return true;
  }
  if (ptr + 1 >= bufEnd || *ptr != '.' || !isDigit(ptr[1])) {
    return false;
  }
  ++ptr;
  skipDigits(isDigit, sawUnderscore);
  return true;
}

auto Lexer::consumeExponent(bool& sawUnderscore) -> bool {
  if (ptr >= bufEnd || (*ptr != 'e' && *ptr != 'E')) {
    return false;
  }
  const int signWidth = (ptr + 1 < bufEnd && (ptr[1] == '+' || ptr[1] == '-')) ? 1 : 0;
  if (ptr + 1 + signWidth >= bufEnd || !isDigit(ptr[1 + signWidth])) {
    return false;
  }
  ptr += 1 + signWidth;
  skipDigits(isDigit, sawUnderscore);
  return true;
}

auto Lexer::emitNumberToken(TokenType type, bool sawUnderscore) -> void {
  if (!sawUnderscore) {
    emitToken(type);
    return;
  }
  std::string value(tokenStart, static_cast<size_t>(ptr - tokenStart));
  std::erase(value, '_');
  emitOwnedToken(type, std::move(value));
}

auto Lexer::scanRadixLiteral(std::string_view name, char prefix, bool (*isRadixDigit)(char))
    -> void {
  auto capitalized = [name] {
    return fmt::format("{}{}", static_cast<char>(std::toupper(name[0])), name.substr(1));
  };
  ++ptr; // consume radix letter
  bool sawUnderscore = false;
  const bool any = skipDigits(isRadixDigit, sawUnderscore);
  if (ptr < bufEnd && isDigit(*ptr)) {
    lexError(currentSpan(), fmt::format("Invalid digit in {} integer literal", name));
    skipDigits(isDigit, sawUnderscore);
  } else if (!any) {
    lexError(currentSpan(), fmt::format("{} integer literal requires at least one digit after 0{}",
                                        capitalized(), prefix));
  }
  if (ptr + 1 < bufEnd && *ptr == '.' && isDigit(ptr[1])) {
    lexError(currentSpan(),
             fmt::format("{} integer literal cannot have a fractional part", capitalized()));
    consumeFraction(sawUnderscore);
    emitNumberToken(TokenType::DOUBLE, sawUnderscore);
    return;
  }
  emitNumberToken(TokenType::INTEGER, sawUnderscore);
}

auto Lexer::scanNumber() -> void {
  if (*tokenStart == '0' && ptr < bufEnd) {
    switch (*ptr) {
    case 'b':
    case 'B':
      scanRadixLiteral("binary", 'b', [](char ch) noexcept { return ch == '0' || ch == '1'; });
      return;
    case 'o':
    case 'O':
      scanRadixLiteral("octal", 'o', isOctalDigit);
      return;
    case 'x':
    case 'X':
      scanRadixLiteral("hexadecimal", 'x', isHexDigit);
      return;
    default:
      break;
    }
  }

  // Ultra-fast path for plain decimal integers (99% of numbers in code).
  if (ptr < bufEnd && isDigit(*ptr)) {
    ++ptr;
    if (ptr < bufEnd && isDigit(*ptr)) {
      ++ptr;
      if (ptr < bufEnd && isDigit(*ptr)) {
        ptr = simd::scanDigits(ptr + 1, bufEnd);
      }
    }
  }
  if (ptr >= bufEnd) {
    emitToken(TokenType::INTEGER);
    return;
  }
  const char next = *ptr;
  if (next != '_' && next != '.' && next != 'e' && next != 'E' && next != 'b' && next != 'B' &&
      next != 'o' && next != 'O' && next != 'x' && next != 'X') {
    emitToken(TokenType::INTEGER);
    return;
  }

  bool sawUnderscore = false;
  skipDigits(isDigit, sawUnderscore, true);

  if (ptr < bufEnd && *tokenStart == '0' && ptr > tokenStart + 1) {
    const char probe = *ptr;
    if (probe == 'b' || probe == 'B' || probe == 'o' || probe == 'O' || probe == 'x' ||
        probe == 'X') {
      lexError(currentSpan(),
               "Invalid numeric literal: use 0b, 0o, or 0x with a single leading 0 only");
    }
  }

  const bool hasFraction = consumeFraction(sawUnderscore);
  const bool hasExponent = consumeExponent(sawUnderscore);
  emitNumberToken(hasFraction || hasExponent ? TokenType::DOUBLE : TokenType::INTEGER,
                  sawUnderscore);
}

auto Lexer::lexError(llvm::SMRange span, const std::string& msg) -> void {
  if (diagnosticSink == nullptr) {
    throw LexerError(span, msg);
  }
  const llvm::SMRange useSpan = span.isValid() ? span : currentSpan();
  diagnosticSink->push_back(AnalysisDiagnostic{.message = msg,
                                               .span = useSpan,
                                               .severity = AnalysisDiagnosticSeverity::Error,
                                               .spanSourceMgr = srcMgr,
                                               .spanBufferId = srcMgr->getNumBuffers(),
                                               .spanDisplayPath = diagnosticFilePath});
}

auto Lexer::skipRestOfPhysicalLine() -> void {
  ptr = simd::findByte(ptr, bufEnd, '\n');
  if (ptr < bufEnd) {
    ++ptr;
    lineStart = ptr;
  }
}
