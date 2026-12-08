#include "Lexer.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <llvm/Support/SMLoc.h>

#include <fmt/core.h>
#include <fmt/format.h>

#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Lexer::scanAll() -> void {
  while (tokens.empty() || tokens.back()->type != TokenType::EOF_TOKEN) {
    tokens.push_back(scanOne(false));
  }
}

auto Lexer::getTokens() -> std::vector<Token*> {
  std::vector<Token*> result;
  result.reserve(tokens.size());
  for (const auto& tok : tokens) {
    result.push_back(tok.get());
  }
  return result;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Lexer::scanOne(bool continuation) -> std::unique_ptr<Token> {
  if (!pendingTokens.empty()) {
    auto t = std::move(pendingTokens.front());
    pendingTokens.pop_front();
    return t;
  }
  if (resumeTemplateStringChunk) {
    resumeTemplateStringChunk = false;
    return scanStringChunk(true);
  }
  if (isAtEnd()) {
    return std::make_unique<Token>(TokenType::EOF_TOKEN, "EOF", llvm::SMRange{beginLoc, loc});
  }
  resetTokenBeg();
  char c = advance();

  switch (c) {
  case '(':
    level++;
    return makeToken(TokenType::LEFT_PAREN);
  case ')':
    level--;
    return makeToken(TokenType::RIGHT_PAREN);
  case '[':
    level++;
    return makeToken(TokenType::LEFT_SQUARE);
  case ']':
    level--;
    return makeToken(TokenType::RIGHT_SQUARE);
  case '{':
    level++;
    return makeToken(TokenType::LEFT_BRACE);
  case '}':
    if (templateInterpolationDepth > 0) {
      templateInterpolationDepth--;
      resumeTemplateStringChunk = true;
      return makeToken(TokenType::STRING_TEMPLATE_EXPR_END, "}");
    }
    level--;
    return makeToken(TokenType::RIGHT_BRACE);
  case ':':
    return makeToken(TokenType::COLON);
  case ',':
    return makeToken(TokenType::COMMA);
  case '|':
    return makeToken(matchAndAdvance('=') ? TokenType::PIPE_EQUAL : TokenType::PIPE);
  case '?':
    if (matchAndAdvance('?')) {
      return makeToken(matchAndAdvance('=') ? TokenType::NULL_COALESCE_EQUAL
                                            : TokenType::NULL_COALESCE);
    }
    return makeToken(TokenType::QUESTION);
  case '.':
    if (matchAndAdvance('.')) {
      return makeToken(matchAndAdvance('.') ? TokenType::ELLIPSIS : TokenType::RANGE);
    }
    return makeToken(TokenType::DOT);
  case '-':
    if (matchAndAdvance('>')) {
      return makeToken(TokenType::ARROW);
    }
    return makeToken(matchAndAdvance('=') ? TokenType::MINUS_EQUAL : TokenType::MINUS);
  case '+':
    return makeToken(matchAndAdvance('=') ? TokenType::PLUS_EQUAL : TokenType::PLUS);
  case ';':
    return makeToken(TokenType::SEMICOLON);
  case '*':
    if (matchAndAdvance('*')) {
      return makeToken(matchAndAdvance('=') ? TokenType::POWER_EQUAL : TokenType::POWER);
    }
    return makeToken(matchAndAdvance('=') ? TokenType::STAR_EQUAL : TokenType::STAR);
  case '&':
    return makeToken(matchAndAdvance('=') ? TokenType::AMPERSAND_EQUAL : TokenType::AMPERSAND);
  case '~':
    return makeToken(TokenType::TILDE);
  case '@':
    return makeToken(TokenType::AT);
  case '!':
    return makeToken(matchAndAdvance('=') ? TokenType::BANG_EQUAL : TokenType::BANG);
  case '=':
    if (matchAndAdvance('>')) {
      return makeToken(TokenType::FAT_ARROW);
    }
    return makeToken(matchAndAdvance('=') ? TokenType::EQUAL_EQUAL : TokenType::EQUAL);
  case '<':
    if (matchAndAdvance('<')) {
      return makeToken(matchAndAdvance('=') ? TokenType::SHIFT_LEFT_EQUAL : TokenType::SHIFT_LEFT);
    }
    return makeToken(matchAndAdvance('=') ? TokenType::LESS_EQUAL : TokenType::LESS);
  case '>':
    if (matchAndAdvance('>')) {
      return makeToken(matchAndAdvance('=') ? TokenType::SHIFT_RIGHT_EQUAL
                                            : TokenType::SHIFT_RIGHT);
    }
    return makeToken(matchAndAdvance('=') ? TokenType::GREATER_EQUAL : TokenType::GREATER);
  case '/':
    if (matchAndAdvance('/')) {
      return scanLineComment();
    }
    if (matchAndAdvance('*')) {
      return scanBlockComment();
    }
    return makeToken(matchAndAdvance('=') ? TokenType::SLASH_EQUAL : TokenType::SLASH);
  case '%':
    return makeToken(matchAndAdvance('=') ? TokenType::MOD_EQUAL : TokenType::MOD);
  case '^':
    return makeToken(matchAndAdvance('=') ? TokenType::XOR_EQUAL : TokenType::XOR);
  case '\\':
    c = advance();
    continuation = true;

    while (true) {
      if (c == ' ' || c == '\r' || c == '\t') {
        c = advance();
      } else if (c == '/' && peek() == '/') {
        while (peek() != '\n' && !isAtEnd()) {
          advance();
        }
        c = advance();
        break;
      } else {
        break;
      }
    }

    if (c != '\n') {
      lexError(currentSpan(), fmt::format("Newline expected after line continuation, found {}", c));
      skipRestOfPhysicalLine();
      return scanOne(false);
    }

    col = 1;
    return scanOne(continuation);
  case ' ':
  case '\r':
  case '\t':
    if (!handleWhitespace(c)) {
      return scanOne(continuation);
    }
    if (col == 2) {
      handleIndentation(false);
    }
    return scanOne(continuation);
  case '\n':
    col = 1;
    // Emit NEWLINE at every physical line break (including inside `{` … `}` blocks) so the
    // parser can separate statements. INDENT/DEDENT are no longer used at brace depth 0.
    if (!continuation) {
      tokens.push_back(
          std::make_unique<Token>(TokenType::NEWLINE, "NEWLINE", llvm::SMRange{beginLoc, loc}));
    }
    handleIndentation(continuation);
    return scanOne(false);
  case '"':
    return scanStringChunk(false);
  default:
    if (isDigit(c)) {
      return addNumToken();
    }
    if (isAlpha(c)) {
      return addIdentifierToken();
    }
    lexError(currentSpan(), fmt::format("Unexpected character: {}", c));
    return scanOne(continuation);
  }
}

auto Lexer::handleWhitespace(char c) -> bool {
  if (level != 0) {
    if (!firstIndentChar.has_value()) {
      firstIndentChar = c;
    }
    if (firstIndentChar != c) {
      lexError(currentSpan(), fmt::format("Mixed indentation, first indentation character is: {}",
                                          firstIndentChar.value()));
      skipRestOfPhysicalLine();
      firstIndentChar.reset();
      return false;
    }
  }
  if (c == '\t') {
    col += 7;
  }
  return true;
}

auto Lexer::handleIndentation(bool continuation) -> void {
  // Skip the line's leading spaces and tabs, stopping in front of the first other character.
  size_t const start = curPos;
  char c = 0;
  while (!isAtEnd()) {
    c = advance();
    if (c != ' ' && c != '\t') {
      break;
    }
  }
  if (curPos != start) {
    fallback();
  }

  if (continuation || level != 0 || c == '\n' || c == '\r') {
    // Collapse repeated blank lines at brace depth 0 only; inside `{` … `}` we keep every emitted
    // NEWLINE so statements stay separated.
    if (level == 0 && c == '\n' && !tokens.empty() && tokens.back()->type == TokenType::NEWLINE) {
      tokens.pop_back();
    }
    return;
  }

  // At brace depth 0, leading spaces/tabs are not significant; brace blocks use `{}`.
  firstIndentChar.reset();
}

auto Lexer::makeToken(TokenType type) -> std::unique_ptr<Token> {
  auto token = std::make_unique<Token>(type, std::string(beginLoc.getPointer(), loc.getPointer()),
                                       llvm::SMRange{beginLoc, loc});
  resetTokenBeg();
  return token;
}

auto Lexer::makeToken(TokenType type, const std::string& value) -> std::unique_ptr<Token> {
  auto token = std::make_unique<Token>(type, value, llvm::SMRange{beginLoc, loc});
  resetTokenBeg();
  return token;
}

auto Lexer::scanLineComment() -> std::unique_ptr<Token> {
  while (peek() != '\n' && !isAtEnd()) {
    advance();
  }
  return makeToken(TokenType::LINE_COMMENT);
}

auto Lexer::scanBlockComment() -> std::unique_ptr<Token> {
  while (!isAtEnd()) {
    char const c = advanceWithNewlineTracking();
    if (c == '*' && peek() == '/') {
      advance();
      return makeToken(TokenType::BLOCK_COMMENT);
    }
  }
  lexError(currentSpan(), "Unterminated block comment.");
  return makeToken(TokenType::BLOCK_COMMENT);
}

auto Lexer::resetTokenBeg() -> void { beginLoc = loc; }

auto Lexer::fallback() -> void {
  --curPos;
  loc = llvm::SMLoc::getFromPointer(getLocPointer());
  --col;
}

auto Lexer::advance() -> char {
  auto ret = lastChar();
  ++curPos;
  loc = llvm::SMLoc::getFromPointer(getLocPointer());
  ++col;
  return ret;
}

auto Lexer::advanceWithNewlineTracking() -> char {
  char const c = advance();
  if (c == '\n') {
    col = 1;
  }
  return c;
}

auto Lexer::matchAndAdvance(char expected) -> bool {
  if (isAtEnd() || lastChar() != expected) {
    return false;
  }
  advance();
  return true;
}

auto Lexer::peek(int offset) -> char {
  size_t const targetPos = curPos + static_cast<size_t>(offset);
  if (targetPos >= curBuffer->getBufferSize()) {
    return '\0';
  }
  return getCharAt(targetPos);
}

auto Lexer::scanStringContentUnit(std::string& acc) -> StringScanStep {
  if (isAtEnd()) {
    lexError(currentSpan(), "Unterminated string.");
    return StringScanStep::ClosedQuote;
  }
  if (peek() == '\n') {
    acc.push_back(advance());
    col = 1;
    return StringScanStep::Continue;
  }
  if (peek() == '"') {
    advance();
    return StringScanStep::ClosedQuote;
  }
  if (peek() == '$' && peek(1) == '{') {
    return StringScanStep::StartInterpolation;
  }
  if (peek() != '\\') {
    acc.push_back(advance());
    return StringScanStep::Continue;
  }

  llvm::SMLoc const backslashLoc = loc;
  advance();
  if (isAtEnd()) {
    lexError(currentSpan(), "Unterminated string.");
    return StringScanStep::ClosedQuote;
  }
  if (peek() == 'x') {
    scanHexByteEscape(backslashLoc, acc);
    return StringScanStep::Continue;
  }
  if (peek() == 'u') {
    scanUnicodeEscape(backslashLoc, acc);
    return StringScanStep::Continue;
  }

  // std::array's iterator is a pointer only in some standard libraries.
  // NOLINTNEXTLINE(readability-qualified-auto)
  const auto escape = std::ranges::find(STRING_ESCAPES, peek(), &std::pair<char, char>::first);
  if (escape == std::end(STRING_ESCAPES)) {
    std::string const written = peek() == '\n' ? std::string("a line break")
                                                : fmt::format("`\\{}`", peek());
    advance();
    lexError(llvm::SMRange{backslashLoc, loc},
             fmt::format("Unknown escape sequence {}: the escapes are \\n \\r \\t \\b \\0 \\e "
                         "\\\" \\' \\\\ \\$, \\xHH and \\u{{H...}}",
                         written));
    return StringScanStep::Continue;
  }
  acc.push_back(escape->second);
  advance();
  return StringScanStep::Continue;
}

// `\xHH`: exactly two hex digits, one byte. The lexer stands after the backslash.
auto Lexer::scanHexByteEscape(llvm::SMLoc backslashLoc, std::string& acc) -> void {
  advance();
  unsigned value = 0;
  int digits = 0;
  while (digits < 2 && isHexDigit(peek())) {
    value = (value * 16U) + hexDigitValue(advance());
    ++digits;
  }
  if (digits < 2) {
    lexError(llvm::SMRange{backslashLoc, loc},
             "Invalid escape sequence: `\\x` takes exactly two hex digits (`\\x1b`)");
    return;
  }
  acc.push_back(static_cast<char>(value));
}

// `\u{H...}`: 1 to 6 hex digits naming a Unicode scalar value, written as UTF-8. The lexer stands
// after the backslash.
auto Lexer::scanUnicodeEscape(llvm::SMLoc backslashLoc, std::string& acc) -> void {
  advance();
  if (peek() != '{') {
    lexError(llvm::SMRange{backslashLoc, loc},
             "Invalid escape sequence: `\\u` takes hex digits in braces (`\\u{1F600}`)");
    return;
  }
  advance();
  uint32_t value = 0;
  int digits = 0;
  while (isHexDigit(peek())) {
    if (digits < MAX_UNICODE_ESCAPE_DIGITS) {
      value = (value * 16U) + hexDigitValue(peek());
    }
    advance();
    ++digits;
  }
  if (peek() != '}') {
    lexError(llvm::SMRange{backslashLoc, loc},
             "Invalid escape sequence: `\\u{` must be followed by hex digits and `}`");
    return;
  }
  advance();
  llvm::SMRange const span{backslashLoc, loc};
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

auto Lexer::hexDigitValue(char c) -> unsigned {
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

// The text of a string up to its closing quote or the next `${`: a whole STRING (from the opening
// quote in \p beginLoc), or one chunk of an interpolated string (\p inTemplate: after a `}`).
auto Lexer::scanStringChunk(bool inTemplate) -> std::unique_ptr<Token> {
  llvm::SMLoc const openQuoteLoc = beginLoc;
  resetTokenBeg();
  std::string acc;
  StringScanStep step = StringScanStep::Continue;
  while (step == StringScanStep::Continue) {
    step = scanStringContentUnit(acc);
  }
  // A whole string, or the first chunk of an interpolated one, starts at its opening quote.
  if (!inTemplate) {
    beginLoc = openQuoteLoc;
  }
  if (step == StringScanStep::StartInterpolation) {
    llvm::SMLoc const exprStartSml = loc;
    advance();
    advance();
    pendingTokens.push_back(std::make_unique<Token>(TokenType::STRING_TEMPLATE_EXPR_START, "${",
                                                    llvm::SMRange{exprStartSml, loc}));
    templateInterpolationDepth++;
  } else if (!inTemplate) {
    return makeToken(TokenType::STRING, acc);
  }
  return makeToken(TokenType::STRING_TEMPLATE_CHUNK, acc);
}

auto Lexer::skipDigits(bool (*isRadixDigit)(char), bool afterDigit) -> bool {
  bool any = afterDigit;
  while (true) {
    if (isRadixDigit(peek())) {
      advance();
      any = true;
      continue;
    }
    if (peek() != '_') {
      return any;
    }
    // A digit separator (`1_000_000`, `0xFF_FF`) goes between two digits: not first, last or
    // doubled, and not beside the `.` or the exponent of a float.
    llvm::SMLoc const underscoreLoc = loc;
    advance();
    if (!any || !isRadixDigit(peek())) {
      lexError(llvm::SMRange{underscoreLoc, loc},
               "Invalid digit separator: `_` must be between two digits");
      while (peek() == '_') {
        advance();
      }
    }
  }
}

auto Lexer::consumeFraction() -> bool {
  if (peek() == '.' && peek(1) == '_' && isDigit(peek(2))) {
    llvm::SMLoc const underscoreLoc = llvm::SMLoc::getFromPointer(loc.getPointer() + 1);
    lexError(
        llvm::SMRange{underscoreLoc, llvm::SMLoc::getFromPointer(underscoreLoc.getPointer() + 1)},
        "Invalid digit separator: `_` must be between two digits");
    advance();
    advance();
    skipDigits(isDigit);
    return true;
  }
  if (peek() != '.' || !isDigit(peek(1))) {
    return false;
  }
  advance();
  skipDigits(isDigit);
  return true;
}

auto Lexer::makeNumberToken(TokenType type) -> std::unique_ptr<Token> {
  // The token's value has no digit separators; its span keeps the text as written (which is
  // what the formatter prints).
  std::string value(beginLoc.getPointer(), loc.getPointer());
  std::erase(value, '_');
  return makeToken(type, value);
}

auto Lexer::scanRadixLiteral(std::string_view name, char prefix, bool (*isRadixDigit)(char))
    -> std::unique_ptr<Token> {
  auto capitalized = [name] {
    return fmt::format("{}{}", static_cast<char>(std::toupper(name[0])), name.substr(1));
  };
  advance();
  bool const any = skipDigits(isRadixDigit);
  if (isDigit(peek())) {
    // A decimal digit the radix does not have (`0b12`, `0o8`).
    lexError(currentSpan(), fmt::format("Invalid digit in {} integer literal", name));
    skipDigits(isDigit);
  } else if (!any) {
    lexError(currentSpan(), fmt::format("{} integer literal requires at least one digit after 0{}",
                                        capitalized(), prefix));
  }
  if (peek() == '.' && isDigit(peek(1))) {
    lexError(currentSpan(),
             fmt::format("{} integer literal cannot have a fractional part", capitalized()));
    consumeFraction();
    return makeNumberToken(TokenType::DOUBLE);
  }
  return makeNumberToken(TokenType::INTEGER);
}

auto Lexer::addNumToken() -> std::unique_ptr<Token> {
  char const* const start = beginLoc.getPointer();
  if (*start == '0') {
    switch (peek()) {
    case 'b':
    case 'B':
      return scanRadixLiteral("binary", 'b', [](char c) { return c == '0' || c == '1'; });
    case 'o':
    case 'O':
      return scanRadixLiteral("octal", 'o', isOctalDigit);
    case 'x':
    case 'X':
      return scanRadixLiteral("hexadecimal", 'x', isHexDigit);
    default:
      break;
    }
  }

  skipDigits(isDigit, true); // the first digit is consumed

  char const radixProbe = peek();
  if ((radixProbe == 'b' || radixProbe == 'B' || radixProbe == 'o' || radixProbe == 'O' ||
       radixProbe == 'x' || radixProbe == 'X') &&
      *start == '0' && loc.getPointer() > start + 1) {
    lexError(currentSpan(),
             "Invalid numeric literal: use 0b, 0o, or 0x with a single leading 0 only");
  }

  // A fractional part, then an exponent: `e` or `E`, an optional sign, then at least one digit
  // (`1e5`, `2.5E-3`). Both are always consumed.
  bool const hasFraction = consumeFraction();
  bool const hasExponent = consumeExponent();
  return makeNumberToken(hasFraction || hasExponent ? TokenType::DOUBLE : TokenType::INTEGER);
}

auto Lexer::consumeExponent() -> bool {
  if (peek() != 'e' && peek() != 'E') {
    return false;
  }
  int const signWidth = (peek(1) == '+' || peek(1) == '-') ? 1 : 0;
  if (!isDigit(peek(1 + signWidth))) {
    return false;
  }
  advance();
  if (signWidth != 0) {
    advance();
  }
  skipDigits(isDigit);
  return true;
}

auto Lexer::getLastToken() -> Token* { return tokens.empty() ? nullptr : tokens.back().get(); }

auto Lexer::addIdentifierToken() -> std::unique_ptr<Token> {
  while (isAlphaNumeric(peek())) {
    advance();
  }

  TokenType const type = Token::getIdentifierType(
      std::string(beginLoc.getPointer(), loc.getPointer()), getLastToken());
  auto tok = makeToken(type);

  // If it's a multi-word keyword, remove the last token
  if (tok->type == TokenType::ELSE_IF || tok->type == TokenType::IS_NOT) {
    tokens.pop_back(); // unique_ptr automatically deletes
  }

  return tok;
}

auto Lexer::lastChar() -> char { return getCharAt(curPos); }

auto Lexer::lexError(llvm::SMRange span, const std::string& msg) -> void {
  if (diagnosticSink == nullptr) {
    throw LexerError(span, msg);
  }
  llvm::SMRange const useSpan = span.isValid() ? span : llvm::SMRange{beginLoc, loc};
  diagnosticSink->push_back(AnalysisDiagnostic{.message = msg,
                                               .span = useSpan,
                                               .severity = AnalysisDiagnosticSeverity::Error,
                                               .spanSourceMgr = srcMgr,
                                               .spanBufferId = srcMgr->getNumBuffers(),
                                               .spanDisplayPath = diagnosticFilePath});
}

auto Lexer::skipRestOfPhysicalLine() -> void {
  while (!isAtEnd()) {
    if (advance() == '\n') {
      col = 1;
      return;
    }
  }
}
