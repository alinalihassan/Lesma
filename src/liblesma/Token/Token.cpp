#include "Token.h"

#include <cstring>
#include <memory>
#include <string>
#include <string_view>

#include <llvm/Support/SourceMgr.h>

#include "nameof.hpp"
#include <fmt/format.h>

#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Token::dump(const std::shared_ptr<llvm::SourceMgr>& srcMgr) const -> std::string {
  auto [startLine, startCol] = srcMgr->getLineAndColumn(span.Start);
  auto [endLine, endCol] = srcMgr->getLineAndColumn(span.End);

  return fmt::format("[Type: {}, Lexeme: {}, Line: {} - {}, Col: {} - {}]", NAMEOF_ENUM(type),
                     lexeme, startLine, endLine, startCol, endCol);
}

auto Token::getIdentifierType(std::string_view id, TokenType lastTokType) noexcept -> TokenType {
  // Fast length-switched keyword dispatch: zero hashing, zero heap allocation.
  const size_t len = id.size();
  const char* s = id.data();
  switch (len) {
  case 2:
    switch (s[0]) {
    case 'a':
      if (s[1] == 's') {
        return TokenType::AS;
      }
      return TokenType::IDENTIFIER;
    case 'i':
      if (s[1] == 'f') {
        return lastTokType == TokenType::ELSE ? TokenType::ELSE_IF : TokenType::IF;
      }
      if (s[1] == 'n') {
        return TokenType::IN;
      }
      if (s[1] == 's') {
        return TokenType::IS;
      }
      return TokenType::IDENTIFIER;
    case 'o':
      if (s[1] == 'r') {
        return TokenType::OR;
      }
      return TokenType::IDENTIFIER;
    default:
      return TokenType::IDENTIFIER;
    }
  case 3:
    switch (s[0]) {
    case 'a':
      if (id == "and") {
        return TokenType::AND;
      }
      if (id == "any") {
        return TokenType::ANY_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'f':
      if (id == "for") {
        return TokenType::FOR;
      }
      return TokenType::IDENTIFIER;
    case 'i':
      if (id == "int") {
        return TokenType::INT_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'l':
      if (id == "let") {
        return TokenType::LET;
      }
      return TokenType::IDENTIFIER;
    case 't':
      if (id == "try") {
        return TokenType::TRY;
      }
      return TokenType::IDENTIFIER;
    case 'n':
      if (id == "not") {
        return lastTokType == TokenType::IS ? TokenType::IS_NOT : TokenType::NOT;
      }
      return TokenType::IDENTIFIER;
    case 'v':
      if (id == "var") {
        return TokenType::VAR;
      }
      return TokenType::IDENTIFIER;
    default:
      return TokenType::IDENTIFIER;
    }
  case 4:
    switch (s[0]) {
    case 'b':
      if (id == "bool") {
        return TokenType::BOOL_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'c':
      if (id == "cstr") {
        return TokenType::STRING_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'e':
      if (id == "else") {
        return TokenType::ELSE;
      }
      if (id == "enum") {
        return TokenType::ENUM;
      }
      return TokenType::IDENTIFIER;
    case 'f':
      if (id == "func") {
        return TokenType::FUNC;
      }
      if (id == "from") {
        return TokenType::FROM;
      }
      return TokenType::IDENTIFIER;
    case 'i':
      if (id == "impl") {
        return TokenType::IMPL;
      }
      if (id == "int8") {
        return TokenType::INT8_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'n':
      if (id == "null") {
        return TokenType::NIL;
      }
      return TokenType::IDENTIFIER;
    case 't':
      if (id == "true") {
        return TokenType::TRUE_;
      }
      if (id == "type") {
        return TokenType::TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'u':
      if (id == "uint") {
        return TokenType::UINT_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'v':
      if (id == "void") {
        return TokenType::VOID_TYPE;
      }
      return TokenType::IDENTIFIER;
    default:
      return TokenType::IDENTIFIER;
    }
  case 5:
    switch (s[0]) {
    case 'a':
      if (id == "async") {
        return TokenType::ASYNC;
      }
      if (id == "await") {
        return TokenType::AWAIT;
      }
      return TokenType::IDENTIFIER;
    case 'b':
      if (id == "break") {
        return TokenType::BREAK;
      }
      return TokenType::IDENTIFIER;
    case 'c':
      if (id == "class") {
        return TokenType::CLASS;
      }
      if (id == "catch") {
        return TokenType::CATCH;
      }
      return TokenType::IDENTIFIER;
    case 'd':
      if (id == "defer") {
        return TokenType::DEFER;
      }
      return TokenType::IDENTIFIER;
    case 'f':
      if (id == "false") {
        return TokenType::FALSE_;
      }
      if (id == "float") {
        return TokenType::FLOAT_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'i':
      if (id == "int16") {
        return TokenType::INT16_TYPE;
      }
      if (id == "int32") {
        return TokenType::INT32_TYPE;
      }
      if (id == "int64") {
        return TokenType::INT_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'm':
      if (id == "match") {
        return TokenType::MATCH;
      }
      return TokenType::IDENTIFIER;
    case 's':
      if (id == "super") {
        return TokenType::SUPER;
      }
      return TokenType::IDENTIFIER;
    case 't':
      if (id == "throw") {
        return TokenType::THROW;
      }
      if (id == "trait") {
        return TokenType::TRAIT;
      }
      return TokenType::IDENTIFIER;
    case 'u':
      if (id == "uint8") {
        return TokenType::UINT8_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'w':
      if (id == "while") {
        return TokenType::WHILE;
      }
      return TokenType::IDENTIFIER;
    default:
      return TokenType::IDENTIFIER;
    }
  case 6:
    switch (s[0]) {
    case 'e':
      if (id == "extern") {
        return TokenType::EXTERN;
      }
      if (id == "export") {
        return TokenType::EXPORT;
      }
      return TokenType::IDENTIFIER;
    case 'i':
      if (id == "import") {
        return TokenType::IMPORT;
      }
      return TokenType::IDENTIFIER;
    case 'r':
      if (id == "return") {
        return TokenType::RETURN;
      }
      return TokenType::IDENTIFIER;
    case 's':
      if (id == "static") {
        return TokenType::STATIC;
      }
      return TokenType::IDENTIFIER;
    case 't':
      if (id == "throws") {
        return TokenType::THROWS;
      }
      return TokenType::IDENTIFIER;
    case 'u':
      if (id == "uint16") {
        return TokenType::UINT16_TYPE;
      }
      if (id == "uint32") {
        return TokenType::UINT32_TYPE;
      }
      if (id == "uint64") {
        return TokenType::UINT_TYPE;
      }
      if (id == "unsafe") {
        return TokenType::UNSAFE;
      }
      return TokenType::IDENTIFIER;
    default:
      return TokenType::IDENTIFIER;
    }
  case 7:
    switch (s[0]) {
    case 'f':
      if (id == "float32") {
        return TokenType::FLOAT32_TYPE;
      }
      if (id == "float64") {
        return TokenType::FLOAT_TYPE;
      }
      return TokenType::IDENTIFIER;
    case 'p':
      if (id == "private") {
        return TokenType::PRIVATE;
      }
      return TokenType::IDENTIFIER;
    default:
      return TokenType::IDENTIFIER;
    }
  case 8:
    switch (s[0]) {
    case 'c':
      if (id == "continue") {
        return TokenType::CONTINUE;
      }
      return TokenType::IDENTIFIER;
    case 'o':
      if (id == "operator") {
        return TokenType::OPERATOR;
      }
      if (id == "overload") {
        return TokenType::OVERLOAD;
      }
      return TokenType::IDENTIFIER;
    default:
      return TokenType::IDENTIFIER;
    }
  default:
    return TokenType::IDENTIFIER;
  }
}
