#include "Parser.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/SMLoc.h>

#include "fmt/core.h"
#include "nameof.hpp"
#include <fmt/format.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Parser::lineOf(llvm::SourceMgr* srcMgr, llvm::SMLoc loc) -> unsigned {
  return srcMgr->getLineAndColumn(loc).first;
}

auto Parser::lineOf(llvm::SourceMgr* srcMgr, llvm::SMRange span, bool useEnd) -> unsigned {
  return lineOf(srcMgr, useEnd ? span.End : span.Start);
}

template <TokenType type, TokenType... remaining_types>
auto Parser::advanceIfMatchAny() -> bool {
  if (checkAny<type, remaining_types...>()) {
    advance();
    return true;
  }

  return false;
}

template <TokenType type, TokenType... remaining_types>
auto Parser::checkAny() -> bool {
  return checkAny<type, remaining_types...>(0);
}

template <TokenType type, TokenType... remaining_types>
auto Parser::checkAny(unsigned long pos) -> bool {
  if (!check(type, pos)) {
    if constexpr (sizeof...(remaining_types) > 0) {
      return checkAny<remaining_types...>(pos);
    } else {
      return false;
    }
  }
  return true;
}

template <typename ParseItem>
auto Parser::parseCommaList(TokenType close, ParseItem parseItem) -> void {
  while (!check(close)) {
    skipNewlines();
    if (check(close)) {
      break;
    }
    parseItem();
    skipNewlines();
    if (!check(close)) {
      consume(TokenType::COMMA);
    }
  }
}

auto Parser::checkBuiltinType(unsigned long pos) -> bool {
  return checkAny<TokenType::INT_TYPE, TokenType::FLOAT_TYPE, TokenType::STRING_TYPE,
                  TokenType::BOOL_TYPE, TokenType::INT8_TYPE, TokenType::INT16_TYPE,
                  TokenType::INT32_TYPE, TokenType::UINT_TYPE, TokenType::UINT8_TYPE,
                  TokenType::UINT16_TYPE, TokenType::UINT32_TYPE, TokenType::FLOAT32_TYPE,
                  TokenType::ANY_TYPE, TokenType::VOID_TYPE, TokenType::NIL>(pos);
}

auto Parser::checkAssignmentOperator(unsigned long pos) -> bool {
  return checkAny<TokenType::EQUAL, TokenType::PLUS_EQUAL, TokenType::MINUS_EQUAL,
                  TokenType::STAR_EQUAL, TokenType::SLASH_EQUAL, TokenType::MOD_EQUAL,
                  TokenType::POWER_EQUAL, TokenType::AMPERSAND_EQUAL, TokenType::PIPE_EQUAL,
                  TokenType::XOR_EQUAL, TokenType::SHIFT_LEFT_EQUAL, TokenType::SHIFT_RIGHT_EQUAL,
                  TokenType::NULL_COALESCE_EQUAL>(pos);
}

auto Parser::consume(TokenType type) -> const Token* {
  if (check(type)) {
    return advance();
  }
  // Built only for the error: consume runs for most tokens.
  error(peek(), std::string{"Expected: "} + std::string{NAMEOF_ENUM(type)} +
                    ", found: " + std::string{NAMEOF_ENUM(peek()->type)});
}

auto Parser::consume(TokenType type, llvm::StringRef errorMessage) -> const Token* {
  if (check(type)) {
    return advance();
  }
  error(peek(), errorMessage.str());
}

auto Parser::isTypeArgClose() -> bool { return isTypeArgClose(0, pendingTypeArgClosers); }

auto Parser::consumeTypeArgClose(llvm::StringRef errorMessage) -> void {
  unsigned long consumed = 0;
  if (!consumeTypeArgClose(consumed, pendingTypeArgClosers)) {
    error(peek(), errorMessage.str());
  }
  if (consumed > 0U) {
    advance();
  }
}

auto Parser::isTypeArgClose(unsigned long off, unsigned short pendingTypeArgClosers) -> bool {
  return pendingTypeArgClosers > 0U || check(TokenType::GREATER, off) ||
         check(TokenType::SHIFT_RIGHT, off);
}

// `>>` closes two lists: the second close is taken from \p pendingTypeArgClosers.
auto Parser::consumeTypeArgClose(unsigned long& off, unsigned short& pendingTypeArgClosers)
    -> bool {
  if (pendingTypeArgClosers > 0U) {
    pendingTypeArgClosers--;
    return true;
  }
  if (check(TokenType::SHIFT_RIGHT, off)) {
    pendingTypeArgClosers++;
  } else if (!check(TokenType::GREATER, off)) {
    return false;
  }
  off++;
  return true;
}

auto Parser::consumeNewline() -> const Token* {
  if (check(TokenType::NEWLINE) || peek()->type == TokenType::EOF_TOKEN) {
    return advance();
  }
  error(peek(), fmt::format("Expected: NEWLINE or EOF, found: {}", NAMEOF_ENUM(peek()->type)));
}

auto Parser::consumeNewlineOrBlockEnd() -> void {
  if (check(TokenType::NEWLINE) || peek()->type == TokenType::EOF_TOKEN) {
    advance();
    return;
  }
  if (check(TokenType::RIGHT_BRACE)) {
    return;
  }
  error(peek(), fmt::format("Expected: NEWLINE, EOF, or RIGHT_BRACE, found: {}",
                            NAMEOF_ENUM(peek()->type)));
}

auto Parser::consumeIndentedContinuationNewlines(llvm::SMLoc anchorLoc) -> void {
  // Columns cost a line-table search: most `return`s are followed by their value, not a newline.
  if (diagnosticSpanSrcMgr == nullptr || !check(TokenType::NEWLINE)) {
    return;
  }
  auto columnOf = [this](llvm::SMLoc loc) {
    return diagnosticSpanSrcMgr->getLineAndColumn(loc).second;
  };
  unsigned const anchorColumn = columnOf(anchorLoc);
  while (check(TokenType::NEWLINE)) {
    const Token* nextToken = peek(1);
    if (nextToken->type == TokenType::NEWLINE || nextToken->type == TokenType::RIGHT_BRACE ||
        nextToken->type == TokenType::EOF_TOKEN ||
        columnOf(nextToken->getStart()) <= anchorColumn) {
      break;
    }
    advance();
  }
}

auto Parser::skipNewlines() -> void {
  while (check(TokenType::NEWLINE)) {
    advance();
  }
}

auto Parser::error(const Token* token, const std::string& errorMessage) -> void {
  throw ParserError(token->span, "{}", errorMessage);
}

auto Parser::error(llvm::SMRange span, const std::string& errorMessage) -> void {
  throw ParserError(span, "{}", errorMessage);
}

auto Parser::synchronizeToNextLine() -> void {
  while (!isAtEnd() && !check(TokenType::RIGHT_BRACE)) {
    if (advance()->type == TokenType::NEWLINE) {
      while (checkAny<TokenType::NEWLINE, TokenType::SEMICOLON>()) {
        advance();
      }
      return;
    }
  }
}

auto Parser::pushParserDiagnostic(llvm::SMRange span, std::string message) -> void {
  if (diagnosticsOut == nullptr) {
    return;
  }
  diagnosticsOut->push_back(AnalysisDiagnostic{.message = std::move(message),
                                               .span = span,
                                               .severity = AnalysisDiagnosticSeverity::Error,
                                               .spanSourceMgr = diagnosticSpanSrcMgr,
                                               .spanBufferId = diagnosticSpanBufferId,
                                               .spanDisplayPath = diagnosticSpanDisplayPath});
}

auto Parser::recoverFromParserError(const ParserError& err) -> void {
  if (diagnosticsOut == nullptr) {
    throw; // not collecting diagnostics: the error the caller caught ends the parse
  }
  pushParserDiagnostic(err.getSpan(), std::string(err.what()));
  pendingDecorators.clear();
  synchronizeToNextLine();
}

auto Parser::parseGenericParamList(bool allowPack) -> std::vector<GenericParamDecl> {
  std::vector<GenericParamDecl> genericParams;
  if (!advanceIfMatchAny<TokenType::LESS>()) {
    return genericParams;
  }
  parseCommaList(TokenType::GREATER, [&] {
    auto* name = consume(TokenType::IDENTIFIER);
    GenericParamDecl param{
        .name = name->str(), .span = name->span, .traitBounds = {}, .traitBoundSpans = {}};
    if (advanceIfMatchAny<TokenType::ELLIPSIS>()) {
      // `A...`: a pack (see GenericParamDecl::isPack).
      param.isPack = true;
      param.span = llvm::SMRange{name->getStart(), previous()->getEnd()};
      if (!allowPack) {
        error(param.span, "Only a named function takes a pack (`A...`)");
      }
      if (std::ranges::any_of(genericParams, &GenericParamDecl::isPack)) {
        error(param.span, "A function has at most one pack (`A...`)");
      }
      if (check(TokenType::COLON)) {
        error(peek(), "A pack (`A...`) takes no trait bound");
      }
    }
    if (advanceIfMatchAny<TokenType::COLON>()) {
      do {
        auto* bound = consume(TokenType::IDENTIFIER);
        param.traitBounds.push_back(bound->str());
        param.traitBoundSpans.push_back(bound->span);
        parseIgnoredTypeArgList();
      } while (advanceIfMatchAny<TokenType::AMPERSAND>());
    }
    genericParams.push_back(std::move(param));
  });
  consume(TokenType::GREATER);
  return genericParams;
}

auto Parser::parseAngleBracketTypeArgList() -> std::vector<std::unique_ptr<TypeExpr>> {
  std::vector<std::unique_ptr<TypeExpr>> outs;
  consume(TokenType::LESS);
  while (true) {
    skipNewlines();
    if (isTypeArgClose()) {
      break;
    }
    outs.push_back(parseType());
    // The argument ended in `>>`, whose second half closes this list: a comma after it
    // belongs to what the type is part of (`a: list<list<int>>, b: int`).
    if (pendingTypeArgClosers > 0U) {
      break;
    }
    skipNewlines();
    if (!advanceIfMatchAny<TokenType::COMMA>()) {
      break;
    }
  }
  consumeTypeArgClose("Expected '>' after type arguments");
  return outs;
}

auto Parser::parseIgnoredTypeArgList() -> void {
  if (!advanceIfMatchAny<TokenType::LESS>()) {
    return;
  }
  while (!isTypeArgClose()) {
    skipNewlines();

    std::ignore = parseType();
    skipNewlines();
    if (!isTypeArgClose()) {
      consume(TokenType::COMMA);
    }
  }
  consumeTypeArgClose();
}

auto Parser::joinTypeNames(const std::vector<std::unique_ptr<TypeExpr>>& types,
                           std::string_view separator) -> std::string {
  std::string names;
  for (const auto& type : types) {
    names += (names.empty() ? "" : separator);
    names += type->getName();
    if (type->isSpread()) {
      names += "...";
    }
  }
  return names;
}

auto Parser::makeTypeWithArgs(llvm::SMLoc start, const std::string& name,
                              std::vector<std::unique_ptr<TypeExpr>> typeArgs)
    -> std::unique_ptr<TypeExpr> {
  std::string lexeme = name + "<" + joinTypeNames(typeArgs, ", ") + ">";
  return std::make_unique<TypeExpr>(llvm::SMRange{start, previous()->getEnd()}, std::move(lexeme),
                                    TokenType::CUSTOM_TYPE, std::move(typeArgs));
}

auto Parser::parseType() -> std::unique_ptr<TypeExpr> {
  std::vector<std::unique_ptr<TypeExpr>> arms;
  arms.push_back(parseTypePrimary());
  while (advanceIfMatchAny<TokenType::PIPE>()) {
    skipNewlines();
    arms.push_back(parseTypePrimary());
  }
  if (arms.size() == 1U) {
    return std::move(arms[0]);
  }
  // Compute name and span before moving `arms`: argument evaluation order is unspecified.
  std::string lexeme = joinTypeNames(arms, " | ");
  llvm::SMRange const unionSpan{arms.front()->getStart(), arms.back()->getEnd()};
  return TypeExpr::makeUnionType(unionSpan, std::move(lexeme), std::move(arms));
}

auto Parser::parseTypePrimary() -> std::unique_ptr<TypeExpr> {
  auto wrapOptionalType = [this](std::unique_ptr<TypeExpr> baseType) -> std::unique_ptr<TypeExpr> {
    while (advanceIfMatchAny<TokenType::QUESTION>()) {
      auto* question = previous();
      std::vector<std::unique_ptr<TypeExpr>> arms;
      arms.push_back(std::move(baseType));
      arms.push_back(std::make_unique<TypeExpr>(question->span, "null", TokenType::NIL));
      // Compute span and name before moving `arms`: argument evaluation order is unspecified.
      llvm::SMRange const optionalSpan{arms.front()->getStart(), question->getEnd()};
      std::string optionalName = arms.front()->getName() + "?";
      baseType = TypeExpr::makeUnionType(optionalSpan, std::move(optionalName), std::move(arms));
    }
    return baseType;
  };
  auto pointerTo = [](llvm::SMLoc start, std::unique_ptr<TypeExpr> elementType) {
    llvm::SMRange const span{start, elementType->getEnd()};
    std::string name = "*" + elementType->getName();
    return std::make_unique<TypeExpr>(span, std::move(name), TokenType::PTR_TYPE,
                                      std::move(elementType));
  };
  auto* type = peek();
  if (check(TokenType::LEFT_PAREN)) {
    auto* left = consume(TokenType::LEFT_PAREN);
    skipNewlines();
    std::unique_ptr<TypeExpr> innerFirst = parseType();
    skipNewlines();
    if (!advanceIfMatchAny<TokenType::COMMA>()) {
      std::ignore = consume(TokenType::RIGHT_PAREN);
      return wrapOptionalType(std::move(innerFirst));
    }
    std::vector<std::unique_ptr<TypeExpr>> elems;
    elems.push_back(std::move(innerFirst));
    parseCommaList(TokenType::RIGHT_PAREN, [&] { elems.push_back(parseType()); });
    auto* right = consume(TokenType::RIGHT_PAREN);
    std::string lexeme = "(" + joinTypeNames(elems, ", ") + (elems.size() == 1U ? ",)" : ")");
    return wrapOptionalType(TypeExpr::makeTupleType(
        llvm::SMRange{left->getStart(), right->getEnd()}, std::move(lexeme), std::move(elems)));
  }
  if (advanceIfMatchAny<TokenType::STAR>()) {
    return wrapOptionalType(pointerTo(type->getStart(), parseTypePrimary()));
  }
  if (advanceIfMatchAny<TokenType::POWER>()) {
    // `**int` lexes as the power operator: a pointer to a pointer.
    auto inner = pointerTo(llvm::SMLoc::getFromPointer(type->getStart().getPointer() + 1),
                           parseTypePrimary());
    return wrapOptionalType(pointerTo(type->getStart(), std::move(inner)));
  }
  if (checkBuiltinType(0)) {
    advance();
    std::string displayName = type->type == TokenType::NIL ? std::string("null") : type->str();
    return wrapOptionalType(
        std::make_unique<TypeExpr>(type->span, std::move(displayName), type->type));
  }
  if (advanceIfMatchAny<TokenType::FUNC>()) {
    std::vector<std::unique_ptr<TypeExpr>> params;
    consume(TokenType::LEFT_PAREN);
    while (true) {
      skipNewlines();
      if (check(TokenType::RIGHT_PAREN)) {
        break;
      }
      params.push_back(parseType());
      if (advanceIfMatchAny<TokenType::ELLIPSIS>()) {
        // `func(S, A...) -> R`: the types of a pack, spread (only last).
        params.back()->markSpread();
        skipNewlines();
        advanceIfMatchAny<TokenType::COMMA>();
        skipNewlines();
        if (!check(TokenType::RIGHT_PAREN)) {
          error(previous(), "A pack (`A...`) is the last parameter of a function type");
        }
        break;
      }
      skipNewlines();
      if (!advanceIfMatchAny<TokenType::COMMA>()) {
        break;
      }
    }
    const Token* closeParen = consume(TokenType::RIGHT_PAREN);
    std::string lexeme = type->str() + " (" + joinTypeNames(params, ", ") + ")";

    ThrowsClause throwsClause = parseThrowsClause();
    if (throwsClause.present) {
      lexeme += " throws";
      if (throwsClause.type != nullptr) {
        lexeme += " " + throwsClause.type->getName();
      }
    }
    std::unique_ptr<TypeExpr> ret;
    if (advanceIfMatchAny<TokenType::ARROW>()) {
      ret = parseType();
      lexeme += " -> " + ret->getName();
    } else {
      // `func()` / `func(int)`: no `->` means void (the formatter writes void function types so).
      ret = std::make_unique<TypeExpr>(llvm::SMRange{closeParen->getEnd(), closeParen->getEnd()},
                                       "void", TokenType::VOID_TYPE);
    }

    // Function types are nominal (like classes): values are function pointers in LLVM, but the
    // type is written `func(...)` without a leading `*`. `*func(...)` is still accepted and lowers
    // to the same type.
    auto functionType =
        std::make_unique<TypeExpr>(llvm::SMRange{type->getStart(), ret->getEnd()}, lexeme,
                                   TokenType::FUNC_TYPE, std::move(params), std::move(ret));
    if (throwsClause.present) {
      functionType->markThrowing(std::move(throwsClause.type));
    }
    return wrapOptionalType(std::move(functionType));
  }
  if (advanceIfMatchAny<TokenType::IDENTIFIER>()) {
    // `module.Type`: a type exported by an imported module, named through its alias.
    std::string qualifiedName = type->str();
    while (check(TokenType::DOT) && check(TokenType::IDENTIFIER, 1)) {
      advance();
      qualifiedName += ".";
      qualifiedName += advance()->lexeme;
    }
    if (check(TokenType::LESS)) {
      return wrapOptionalType(
          makeTypeWithArgs(type->getStart(), qualifiedName, parseAngleBracketTypeArgList()));
    }
    return wrapOptionalType(
        std::make_unique<TypeExpr>(llvm::SMRange{type->getStart(), previous()->getEnd()},
                                   qualifiedName, TokenType::CUSTOM_TYPE));
  }
  error(type, fmt::format("Unknown type: {}", type->lexeme));
}

auto Parser::skipNewlinesAt(unsigned long& off) -> void {
  while (check(TokenType::NEWLINE, off)) {
    off++;
  }
}

auto Parser::parseTypeAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool {
  if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
    return false;
  }
  while (check(TokenType::PIPE, off)) {
    off++;
    skipNewlinesAt(off);
    if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
      return false;
    }
  }
  return true;
}

// Offsets past the last token read as EOF (peek clamps), so no bounds checks are needed here.
auto Parser::parseTypePrimaryAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool {
  if (check(TokenType::STAR, off) || check(TokenType::POWER, off)) {
    off++;
    if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
      return false;
    }
  } else if (check(TokenType::LEFT_PAREN, off)) {
    off++;
    skipNewlinesAt(off);
    if (!parseTypeAt(off, pendingTypeArgClosers)) {
      return false;
    }
    skipNewlinesAt(off);
    if (check(TokenType::COMMA, off)) {
      off++;
      skipNewlinesAt(off);
      while (!check(TokenType::RIGHT_PAREN, off)) {
        if (!parseTypeAt(off, pendingTypeArgClosers)) {
          return false;
        }
        skipNewlinesAt(off);
        if (check(TokenType::COMMA, off)) {
          off++;
          skipNewlinesAt(off);
        } else if (!check(TokenType::RIGHT_PAREN, off)) {
          return false;
        }
      }
    }
    if (!check(TokenType::RIGHT_PAREN, off)) {
      return false;
    }
    off++;
  } else if (checkBuiltinType(off)) {
    off++;
  } else if (check(TokenType::FUNC, off)) {
    off++;
    if (!check(TokenType::LEFT_PAREN, off)) {
      return false;
    }
    do {
      off++;
      if (!parseTypeAt(off, pendingTypeArgClosers)) {
        return false;
      }
      if (check(TokenType::ELLIPSIS, off)) {
        off++;
      }
    } while (check(TokenType::COMMA, off));
    if (!check(TokenType::RIGHT_PAREN, off)) {
      return false;
    }
    off++;
    if (check(TokenType::THROWS, off)) {
      off++;
      if (!check(TokenType::ARROW, off)) {
        unsigned long errors = off;
        if (parseTypeAt(errors, pendingTypeArgClosers)) {
          off = errors;
        }
      }
    }
    if (check(TokenType::ARROW, off)) {
      off++;
      if (!parseTypeAt(off, pendingTypeArgClosers)) {
        return false;
      }
    }
  } else if (check(TokenType::IDENTIFIER, off)) {
    off++;
    while (check(TokenType::DOT, off) && check(TokenType::IDENTIFIER, off + 1)) {
      off += 2; // `module.Type`
    }
    if (check(TokenType::LESS, off)) {
      do {
        off++;
        skipNewlinesAt(off);
        if (!parseTypeAt(off, pendingTypeArgClosers)) {
          return false;
        }
        skipNewlinesAt(off);
      } while (pendingTypeArgClosers == 0U && check(TokenType::COMMA, off));
      if (!consumeTypeArgClose(off, pendingTypeArgClosers)) {
        return false;
      }
    }
  } else {
    return false;
  }
  while (check(TokenType::QUESTION, off)) {
    off++;
  }
  return true;
}

auto Parser::hasTypeArgsFollowedBy(TokenType next) -> bool {
  if (!(check(TokenType::IDENTIFIER) || check(TokenType::STRING_TYPE)) ||
      !check(TokenType::LESS, 1)) {
    return false;
  }
  unsigned long off = 2;
  unsigned short pendingTypeArgClosers = 0;
  while (true) {
    if (pendingTypeArgClosers == 0U) {
      skipNewlinesAt(off);
    }
    if (isTypeArgClose(off, pendingTypeArgClosers)) {
      if (!consumeTypeArgClose(off, pendingTypeArgClosers)) {
        return false;
      }
      // A `.` may start the next line (a method chain); a `(` may not.
      if (next == TokenType::DOT) {
        skipNewlinesAt(off);
      }
      return check(next, off);
    }
    // Fails at the end of the file, which ends the loop.
    if (!parseTypeAt(off, pendingTypeArgClosers)) {
      return false;
    }
    if (pendingTypeArgClosers == 0U) {
      skipNewlinesAt(off);
    }
    if (pendingTypeArgClosers == 0U && check(TokenType::COMMA, off)) {
      off++;
    } else if (!isTypeArgClose(off, pendingTypeArgClosers)) {
      return false;
    }
  }
}

auto Parser::parseValueTypeExpr() -> std::unique_ptr<Expression> {
  auto* token = peek();
  if (token->type != TokenType::IDENTIFIER && token->type != TokenType::STRING_TYPE) {
    error(token, "Expected type name");
  }
  advance();
  std::vector<std::unique_ptr<TypeExpr>> typeArgs;
  if (check(TokenType::LESS)) {
    typeArgs = parseAngleBracketTypeArgList();
  }
  if (typeArgs.empty()) {
    return std::make_unique<TypeExpr>(token->span, token->str(), TokenType::CUSTOM_TYPE);
  }
  return makeTypeWithArgs(token->getStart(), token->str(), std::move(typeArgs));
}

auto Parser::parseCallArguments(bool& spread) -> std::vector<std::unique_ptr<Expression>> {
  std::vector<std::unique_ptr<Expression>> exprs;
  parseCommaList(TokenType::RIGHT_PAREN, [&] {
    if (spread) {
      error(peek(), "A pack (`args...`) is the last argument");
    }
    exprs.push_back(parseExpression());
    spread = advanceIfMatchAny<TokenType::ELLIPSIS>();
  });
  return exprs;
}

auto Parser::parseExpressionList(TokenType close) -> std::vector<std::unique_ptr<Expression>> {
  std::vector<std::unique_ptr<Expression>> exprs;
  parseCommaList(close, [&] {
    exprs.push_back(parseExpression());
    if (check(TokenType::ELLIPSIS)) {
      error(peek(), "`...` forwards a pack, as the last argument of a call");
    }
  });
  return exprs;
}

// Expression
auto Parser::parseFunctionCall() -> std::unique_ptr<Expression> {
  auto* token = peek();
  if (token->type != TokenType::IDENTIFIER && token->type != TokenType::STRING_TYPE) {
    error(token, "Expected function or type name");
  }
  advance();

  std::vector<std::unique_ptr<TypeExpr>> explicitTypeArgs;
  if (check(TokenType::LESS)) {
    explicitTypeArgs = parseAngleBracketTypeArgList();
  }

  consume(TokenType::LEFT_PAREN);
  bool spread = false;
  auto params = parseCallArguments(spread);
  auto* paren = consume(TokenType::RIGHT_PAREN);

  auto call =
      std::make_unique<FuncCall>(llvm::SMRange{token->getStart(), paren->span.End}, token->str(),
                                 std::move(explicitTypeArgs), std::move(params));
  if (spread) {
    call->markSpreadsLastArgument();
  }
  return call;
}

auto Parser::parseListLiteral() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::LEFT_SQUARE);
  auto elements = parseExpressionList(TokenType::RIGHT_SQUARE);
  auto* end = consume(TokenType::RIGHT_SQUARE);
  return std::make_unique<ListLiteral>(llvm::SMRange{start->getStart(), end->getEnd()},
                                       std::move(elements));
}

auto Parser::parseDictLiteral() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<Expression>> keyExprs;
  std::vector<std::unique_ptr<Expression>> valueExprs;
  parseCommaList(TokenType::RIGHT_BRACE, [&] {
    keyExprs.push_back(parseExpression());
    consume(TokenType::COLON);
    valueExprs.push_back(parseExpression());
  });
  auto* end = consume(TokenType::RIGHT_BRACE);
  return std::make_unique<DictLiteral>(llvm::SMRange{start->getStart(), end->getEnd()},
                                       std::move(keyExprs), std::move(valueExprs));
}

auto Parser::matchArmOpeningBraceBeginsDictLiteral() -> bool {
  if (!check(TokenType::LEFT_BRACE)) {
    return false;
  }
  unsigned long offset = 1;
  while (check(TokenType::NEWLINE, offset)) {
    offset++;
  }
  if (check(TokenType::RIGHT_BRACE, offset)) {
    return true;
  }
  TokenType const first = peek(offset)->type;
  if (first == TokenType::STRING || first == TokenType::INTEGER || first == TokenType::DOUBLE ||
      first == TokenType::TRUE_ || first == TokenType::FALSE_ || first == TokenType::NIL ||
      first == TokenType::IDENTIFIER) {
    unsigned long afterFirst = offset + 1;
    while (check(TokenType::NEWLINE, afterFirst)) {
      afterFirst++;
    }
    return check(TokenType::COLON, afterFirst);
  }
  return false;
}

auto Parser::parseMatchPattern() -> MatchPattern {
  MatchPattern pattern;
  if (check(TokenType::ELSE)) {
    auto* elseTok = consume(TokenType::ELSE);
    pattern.kind = MatchPatternKind::ELSE_;
    pattern.span = elseTok->span;
    return pattern;
  }
  if (check(TokenType::IDENTIFIER) && peek()->lexeme == "_") {
    auto* wildcard = consume(TokenType::IDENTIFIER);
    pattern.kind = MatchPatternKind::WILDCARD;
    pattern.span = wildcard->span;
    return pattern;
  }

  if (!check(TokenType::IDENTIFIER)) {
    pattern.kind = MatchPatternKind::VALUE;
    pattern.valueExpr = parseExpression();
    pattern.span = pattern.valueExpr->getSpan();
    return pattern;
  }

  auto* first = consume(TokenType::IDENTIFIER, "Expected enum variant pattern");
  pattern.kind = MatchPatternKind::VARIANT;
  pattern.span = first->span;
  pattern.variantName = first->lexeme;
  pattern.variantNameSpan = first->span;

  if (advanceIfMatchAny<TokenType::DOT>()) {
    auto* variant = consume(TokenType::IDENTIFIER, "Expected variant name after '.' in match arm");
    pattern.enumName = first->lexeme;
    pattern.enumNameSpan = first->span;
    pattern.variantName = variant->lexeme;
    pattern.variantNameSpan = variant->span;
    pattern.span = llvm::SMRange{first->getStart(), variant->getEnd()};
  }

  if (advanceIfMatchAny<TokenType::LEFT_PAREN>()) {
    // Newlines and a trailing comma as in calls: the formatter breaks long patterns so.
    parseCommaList(TokenType::RIGHT_PAREN, [&] {
      auto* binding =
          consume(TokenType::IDENTIFIER, "Expected identifier or '_' in match pattern payload");
      pattern.bindings.push_back(binding->str());
      pattern.bindingSpans.push_back(binding->span);
    });
    auto* rightParen = consume(TokenType::RIGHT_PAREN);
    pattern.span = llvm::SMRange{pattern.span.Start, rightParen->getEnd()};
  }

  return pattern;
}

auto Parser::parseMatchExpr() -> std::unique_ptr<Expression> {
  auto* matchTok = consume(TokenType::MATCH);
  skipNewlines();
  auto scrutinee = parseExpression();
  consume(TokenType::LEFT_BRACE, "Expected '{' to start match arms");
  skipNewlines();

  std::vector<MatchArm> arms;
  while (!check(TokenType::RIGHT_BRACE)) {
    MatchPattern pattern = parseMatchPattern();
    consume(TokenType::FAT_ARROW, "Expected '=>' after match arm pattern");
    skipNewlines();
    std::unique_ptr<Expression> body;
    if (check(TokenType::LEFT_BRACE)) {
      body = matchArmOpeningBraceBeginsDictLiteral() ? parseDictLiteral() : parseBlockExpr();
    } else {
      body = parseExpression();
    }
    arms.push_back(MatchArm{std::move(pattern), std::move(body), /*leadingComments=*/{},
                            /*extraBlankLinesBefore=*/0U});
    skipNewlines();
    if (advanceIfMatchAny<TokenType::COMMA>()) {
      skipNewlines();
    }
  }
  auto* end = consume(TokenType::RIGHT_BRACE);
  return std::make_unique<MatchExpr>(llvm::SMRange{matchTok->getStart(), end->getEnd()},
                                     std::move(scrutinee), std::move(arms));
}

auto Parser::parseBlockExpr() -> std::unique_ptr<Expression> {
  std::unique_ptr<Expression> tailExpr;
  auto body = parseBlock(&tailExpr);
  llvm::SMRange const span = body->getSpan();
  return std::make_unique<BlockExpr>(span, std::move(body), std::move(tailExpr));
}

auto Parser::parseTerm() -> std::unique_ptr<Expression> {
  switch (peek()->type) {
  case TokenType::MATCH:
    return parseMatchExpr();
  case TokenType::FUNC: {
    size_t i = 1;
    while (check(TokenType::NEWLINE, i)) {
      ++i;
    }
    if (check(TokenType::LESS, i) || check(TokenType::LEFT_PAREN, i)) {
      return parseLambda();
    }
    error(peek(), "Expected 'func<' or 'func(' to start a lambda");
  }
  case TokenType::STRING_TEMPLATE_CHUNK:
    return parseStringInterpolation();
  case TokenType::STRING:
  case TokenType::INTEGER:
  case TokenType::DOUBLE:
  case TokenType::NIL: {
    auto* token = advance();
    return std::make_unique<Literal>(token->span, token->str(), token->type);
  }
  case TokenType::STRING_TYPE:
  case TokenType::IDENTIFIER: {
    if (check(TokenType::LEFT_PAREN, 1) || hasExplicitTypeArgsAndParen()) {
      return parseFunctionCall();
    }
    if (hasTypeArgsAndDot()) {
      return parseValueTypeExpr();
    }

    auto* token = advance();
    TokenType const litType =
        token->type == TokenType::STRING_TYPE ? TokenType::IDENTIFIER : token->type;
    return std::make_unique<Literal>(token->span, token->str(), litType);
  }
  case TokenType::LEFT_PAREN: {
    auto* left = consume(TokenType::LEFT_PAREN);
    skipNewlines();
    auto first = parseExpression();
    skipNewlines();
    if (advanceIfMatchAny<TokenType::COMMA>()) {
      std::vector<std::unique_ptr<Expression>> elems;
      elems.push_back(std::move(first));
      parseCommaList(TokenType::RIGHT_PAREN, [&] { elems.push_back(parseExpression()); });
      auto* right = consume(TokenType::RIGHT_PAREN);
      return std::make_unique<TupleLiteral>(llvm::SMRange{left->getStart(), right->getEnd()},
                                            std::move(elems));
    }
    std::ignore = consume(TokenType::RIGHT_PAREN);
    if (auto* cast = llvm::dyn_cast_if_present<CastOp>(first.get())) {
      cast->markParenthesized();
    }
    return first;
  }
  case TokenType::LEFT_SQUARE:
    return parseListLiteral();
  case TokenType::LEFT_BRACE:
    return parseDictLiteral();
  case TokenType::TRUE_:
  case TokenType::FALSE_: {
    auto* token = advance();
    return std::make_unique<Literal>(token->span, token->str(), TokenType::BOOL);
  }
  case TokenType::SUPER:
    return std::make_unique<SuperExpr>(advance()->span);
  default:
    // `int.parse(text)`: a static method of a built-in type (`extension int { static func ... }`).
    if (checkBuiltinType(0)) {
      // The formatter may put the rest of the chain on the next line (`int` then `.parse(...)`).
      size_t next = 1;
      while (check(TokenType::NEWLINE, next)) {
        ++next;
      }
      if (check(TokenType::DOT, next)) {
        return parseTypePrimary();
      }
    }
    error(peek(), fmt::format("Unknown literal: {}", peek()->lexeme));
  }

  return nullptr;
}

auto Parser::parseLambda() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::FUNC);
  // A lambda is an ordinary function, also inside an async one: no `await` in it.
  bool const enclosingAsyncBody = inAsyncBody;
  inAsyncBody = false;
  ++functionDepth;
  llvm::scope_exit restoreAsyncContext([this, enclosingAsyncBody] {
    inAsyncBody = enclosingAsyncBody;
    --functionDepth;
  });
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  std::vector<std::unique_ptr<Parameter>> parameters = parseParameterList(false, true).parameters;

  std::unique_ptr<TypeExpr> returnType;
  if (advanceIfMatchAny<TokenType::ARROW>()) {
    returnType = parseType();
  }

  if (advanceIfMatchAny<TokenType::FAT_ARROW>()) {
    skipNewlines();
    auto bodyExpr = parseExpression();
    if (bodyExpr == nullptr) {
      error(peek(), "Expected expression after '=>'");
    }
    return std::make_unique<LambdaExpr>(llvm::SMRange{start->getStart(), bodyExpr->getEnd()},
                                        std::move(genericParams), std::move(parameters),
                                        std::move(returnType), std::move(bodyExpr), nullptr);
  }

  if (returnType == nullptr) {
    returnType = std::make_unique<TypeExpr>(start->span, "void", TokenType::VOID_TYPE);
  }
  auto block = parseBlock();
  auto lambdaEnd = block != nullptr ? block->getEnd() : returnType->getEnd();
  return std::make_unique<LambdaExpr>(llvm::SMRange{start->getStart(), lambdaEnd},
                                      std::move(genericParams), std::move(parameters),
                                      std::move(returnType), nullptr, std::move(block));
}

auto Parser::parseStringInterpolation() -> std::unique_ptr<Expression> {
  auto* chunk0 = consume(TokenType::STRING_TEMPLATE_CHUNK);
  std::vector<std::string> chunks;
  chunks.push_back(chunk0->str());
  // The source text of each chunk: from after the opening quote (or the `}`) to the next `${` (or
  // the closing quote).
  std::vector<std::string> written;
  bool writtenKnown = chunk0->span.isValid();
  const char* chunkStart = writtenKnown ? chunk0->span.Start.getPointer() + 1 : nullptr;
  llvm::SMRange span = chunk0->span;
  std::vector<std::unique_ptr<Expression>> exprs;
  while (check(TokenType::STRING_TEMPLATE_EXPR_START)) {
    auto* exprStart = consume(TokenType::STRING_TEMPLATE_EXPR_START);
    writtenKnown = writtenKnown && exprStart->span.isValid();
    if (writtenKnown) {
      written.emplace_back(chunkStart, exprStart->span.Start.getPointer());
    }
    std::unique_ptr<Expression> expr = parseExpression();
    consume(TokenType::STRING_TEMPLATE_EXPR_END);
    exprs.push_back(std::move(expr));
    auto* tail = consume(TokenType::STRING_TEMPLATE_CHUNK,
                         "Expected string text after } in interpolated string");
    chunks.push_back(tail->str());
    writtenKnown = writtenKnown && tail->span.isValid();
    chunkStart = writtenKnown ? tail->span.Start.getPointer() : nullptr;
    span = llvm::SMRange{span.Start, tail->span.End};
  }
  auto interpolation =
      std::make_unique<StringInterpolation>(span, std::move(chunks), std::move(exprs));
  // The last chunk ends at the closing quote, unless the string is unterminated.
  if (writtenKnown && span.End.getPointer() > chunkStart && span.End.getPointer()[-1] == '"') {
    written.emplace_back(chunkStart, span.End.getPointer() - 1);
    interpolation->setWrittenChunks(std::move(written));
  }
  return interpolation;
}

auto Parser::parsePostfix() -> std::unique_ptr<Expression> {
  auto left = parseTerm();

  while (true) {
    // A line starting with `.` continues a method chain. One starting with `[` is a list
    // literal of its own, not a subscript of the line before.
    continueLineBefore<TokenType::DOT>();
    if (advanceIfMatchAny<TokenType::DOT>()) {
      auto* op = previous();
      auto expr = parseTerm();
      // `m.Pair<int>`: a generic type of module `m`, spelled as type annotations spell it, so
      // `m.Pair<int>.of(5)` is the static call `Pair<int>.of(5)` is (a value has no member
      // types).
      if (auto* typeArgsType = llvm::dyn_cast_if_present<TypeExpr>(expr.get());
          typeArgsType != nullptr && typeArgsType->getType() == TokenType::CUSTOM_TYPE &&
          !typeArgsType->getTypeArgs().empty()) {
        if (auto* module = llvm::dyn_cast_if_present<Literal>(left.get());
            module != nullptr && module->getType() == TokenType::IDENTIFIER) {
          llvm::SMRange const span{left->getStart(), expr->getEnd()};
          std::string qualified = module->getValue() + "." + typeArgsType->getName();
          left = std::make_unique<TypeExpr>(span, std::move(qualified), TokenType::CUSTOM_TYPE,
                                            typeArgsType->takeTypeArgs());
          continue;
        }
      }
      left = std::make_unique<DotOp>(llvm::SMRange{left->getStart(), expr->getEnd()},
                                     std::move(left), op->type, std::move(expr));
      continue;
    }
    // `(func() -> int => 1)()`, `makeAdder(1)(2)`, `handlers[0](x)`: a call of the value.
    if (check(TokenType::LEFT_PAREN)) {
      llvm::SMLoc const argsStart = peek()->getStart();
      consume(TokenType::LEFT_PAREN);
      bool spread = false;
      auto args = parseCallArguments(spread);
      auto* paren = consume(TokenType::RIGHT_PAREN);
      auto call =
          std::make_unique<FuncCall>(llvm::SMRange{argsStart, paren->getEnd()},
                                     fmt::format("__call_expr_{}", callExpressionCount++),
                                     std::vector<std::unique_ptr<TypeExpr>>{}, std::move(args));
      if (spread) {
        call->markSpreadsLastArgument();
      }
      llvm::SMRange const span{left->getStart(), paren->getEnd()};
      left = std::make_unique<CallExpr>(span, std::move(left), std::move(call));
      continue;
    }
    if (advanceIfMatchAny<TokenType::LEFT_SQUARE>()) {
      std::vector<std::unique_ptr<Expression>> indices;
      parseCommaList(TokenType::RIGHT_SQUARE, [&] { indices.push_back(parseSubscriptIndex()); });
      skipNewlines();
      auto* end = consume(TokenType::RIGHT_SQUARE, "Expected ']' after subscript index");
      if (indices.empty()) {
        error(end, "Expected an index between '[' and ']'");
      }
      left = std::make_unique<SubscriptOp>(llvm::SMRange{left->getStart(), end->getEnd()},
                                           std::move(left), std::move(indices));
      continue;
    }
    break;
  }

  return left;
}

auto Parser::parseSubscriptIndex() -> std::unique_ptr<Expression> {
  skipNewlines();
  llvm::SMLoc const start = peek()->getStart();
  auto atPartEnd = [this] {
    return checkAny<TokenType::COLON, TokenType::COMMA, TokenType::RIGHT_SQUARE,
                    TokenType::NEWLINE>();
  };
  std::unique_ptr<Expression> first;
  if (!check(TokenType::COLON)) {
    first = parseExpression();
    skipNewlines();
    if (!check(TokenType::COLON)) {
      return first;
    }
  }
  // `start:end:step`, each part optional: `__slice(start, end, step)` with `null` for a part
  // left out.
  std::vector<std::unique_ptr<Expression>> parts;
  parts.push_back(std::move(first));
  llvm::SMLoc end = previous()->getEnd();
  for (int separator = 0; separator < 2 && check(TokenType::COLON); ++separator) {
    end = advance()->getEnd();
    skipNewlines();
    std::unique_ptr<Expression> part;
    if (!atPartEnd()) {
      part = parseExpression();
      end = part->getEnd();
      skipNewlines();
    }
    parts.push_back(std::move(part));
  }
  if (check(TokenType::COLON)) {
    error(peek(), "A slice has at most three parts: `start:end:step`");
  }
  parts.resize(3);
  llvm::SMRange const span{start, end};
  for (auto& part : parts) {
    if (part == nullptr) {
      part = std::make_unique<Literal>(llvm::SMRange{end, end}, "null", TokenType::NIL);
    }
  }
  auto call =
      std::make_unique<FuncCall>(span, std::string{SLICE_FUNCTION},
                                 std::vector<std::unique_ptr<TypeExpr>>{}, std::move(parts));
  call->markSliceSyntax();
  return call;
}

auto Parser::parseUnary() -> std::unique_ptr<Expression> {
  if (check(TokenType::TRY)) {
    error(peek(), "`try` covers the whole expression, so it is written first (`try a + b()`); "
                  "to cover only this part, put it in parentheses (`a + (try b())`)");
  }
  // Handle unary operators recursively to allow chaining: - - x, * * ptr, etc.
  if (advanceIfMatchAny<TokenType::MINUS, TokenType::STAR, TokenType::AMPERSAND, TokenType::BANG,
                        TokenType::TILDE>()) {
    auto* op = previous();
    skipNewlines();
    auto expr = parseUnary(); // Recursive call for chained unary operators
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), expr->getEnd()}, op->type,
                                     std::move(expr));
  }
  // `await task`: the task's result, once it is done.
  if (advanceIfMatchAny<TokenType::AWAIT>()) {
    auto* op = previous();
    skipNewlines();
    auto expr = parseUnary();
    if (expr == nullptr) {
      error(op, "Expected a task after `await`");
      return nullptr;
    }
    llvm::SMRange const span{op->getStart(), expr->getEnd()};
    if (keepSourceSyntax) {
      return std::make_unique<UnaryOp>(span, TokenType::AWAIT, std::move(expr));
    }
    if (!inAsyncBody && functionDepth > 0U) {
      error(op, "`await` is only allowed in an `async func` or at the top level of a program");
      return nullptr;
    }
    // The task's class comes from the `thread` module, also when another module made the task.
    usesAsync = true;
    if (inAsyncBody) {
      // Suspends the function until the task is done; its value is the task's result.
      std::vector<std::unique_ptr<Expression>> args;
      args.push_back(std::move(expr));
      auto suspend = std::make_unique<FuncCall>(
          span, "__coro_await", std::vector<std::unique_ptr<TypeExpr>>{}, std::move(args));
      suspend->markFromAsyncSyntax();
      return suspend;
    }
    // Top-level code is not a coroutine: it waits for the task.
    auto join =
        std::make_unique<FuncCall>(op->span, "join", std::vector<std::unique_ptr<TypeExpr>>{},
                                   std::vector<std::unique_ptr<Expression>>{});
    join->markFromAsyncSyntax();
    return std::make_unique<DotOp>(span, std::move(expr), TokenType::DOT, std::move(join));
  }
  // `**pp` lexes as the power operator; in prefix position it is two dereferences.
  if (advanceIfMatchAny<TokenType::POWER>()) {
    auto* op = previous();
    skipNewlines();
    auto expr = parseUnary();
    llvm::SMRange const innerSpan{llvm::SMLoc::getFromPointer(op->getStart().getPointer() + 1),
                                  expr->getEnd()};
    auto inner = std::make_unique<UnaryOp>(innerSpan, TokenType::STAR, std::move(expr));
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), inner->getEnd()},
                                     TokenType::STAR, std::move(inner));
  }

  return parsePostfix();
}

auto Parser::parseCast() -> std::unique_ptr<Expression> {
  auto left = parseUnary();
  while (true) {
    continueLineBefore<TokenType::AS>();
    if (!advanceIfMatchAny<TokenType::AS>()) {
      break;
    }
    skipNewlines();
    auto type = parseType();
    left = std::make_unique<CastOp>(llvm::SMRange{left->getStart(), type->getEnd()},
                                    std::move(left), std::move(type));
  }
  return left;
}

auto Parser::lineHasAssignmentOperatorAt(unsigned long pos) -> bool {
  for (unsigned long i = pos; !checkAny<TokenType::NEWLINE, TokenType::EOF_TOKEN>(i); ++i) {
    if (checkAssignmentOperator(i)) {
      return true;
    }
  }
  return false;
}

template <TokenType... types>
auto Parser::continueLineBefore() -> void {
  while (check(TokenType::NEWLINE) && checkAny<types...>(1)) {
    advance();
  }
}

auto Parser::parseInfix(Precedence level) -> std::unique_ptr<Expression> {
  if (level == Precedence::Cast) {
    return parseCast();
  }
  // `not` is a prefix operator that chains: `not not x`.
  if (level == Precedence::Not && advanceIfMatchAny<TokenType::NOT>()) {
    auto* op = previous();
    skipNewlines();
    auto expr = parseInfix(Precedence::Not);
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), expr->getEnd()}, TokenType::NOT,
                                     std::move(expr));
  }
  auto left = parseInfix(tighterPrecedence(level));
  while (true) {
    // A line starting with an operator continues the expression, unless it is an assignment
    // through a pointer (`*p = v`, `**pp = v`), which starts a new statement.
    while (check(TokenType::NEWLINE) && infixPrecedence(peek(1)->type) == level &&
           !(checkAny<TokenType::STAR, TokenType::POWER>(1) && lineHasAssignmentOperatorAt(1))) {
      advance();
    }
    if (infixPrecedence(peek()->type) != level) {
      return left;
    }
    auto op = advance()->type;
    skipNewlines();
    if (op == TokenType::IS || op == TokenType::IS_NOT) {
      auto right = parseType();
      left = std::make_unique<IsOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                    std::move(left), op, std::move(right));
      continue;
    }
    auto right = parseInfix(isRightAssociative(level) ? level : tighterPrecedence(level));
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
    if (isRightAssociative(level)) {
      return left;
    }
  }
}

auto Parser::parseExpression() -> std::unique_ptr<Expression> {
  // `try` covers the whole expression to its right.
  return check(TokenType::TRY) ? parseTry() : parseInfix(Precedence::Or);
}

// Statements
auto Parser::parseVarDecl(bool fieldIsPrivate, bool fieldIsStatic) -> std::unique_ptr<VarDecl> {
  bool const isMutable = !check(TokenType::LET);
  Token const* startTok = isMutable ? consume(TokenType::VAR) : advance();
  std::vector<std::unique_ptr<Literal>> vars;
  auto* firstId = consume(TokenType::IDENTIFIER);
  vars.push_back(std::make_unique<Literal>(firstId->span, firstId->str(), firstId->type));
  while (advanceIfMatchAny<TokenType::COMMA>()) {
    skipNewlines();
    auto* nextId = consume(TokenType::IDENTIFIER);
    vars.push_back(std::make_unique<Literal>(nextId->span, nextId->str(), nextId->type));
  }
  std::unique_ptr<TypeExpr> type;
  if (advanceIfMatchAny<TokenType::COLON>()) {
    type = parseType();
  }

  std::unique_ptr<Expression> expr;
  if (advanceIfMatchAny<TokenType::EQUAL>()) {
    skipNewlines();
    expr = parseExpression();
  }

  Literal* nameEnd = vars.back().get();
  if (!type && !expr) {
    throw ParserError(llvm::SMRange{startTok->getStart(), nameEnd->getEnd()},
                      "Expected either a type or a value");
  }

  if (!expr && !isMutable) {
    // In a class, `let x: T` without `=` is allowed: initialized by `new` (explicit or
    // synthesized from required fields).
    if (!(inClass && type != nullptr)) {
      throw ParserError(
          llvm::SMRange{startTok->getStart(), type != nullptr ? type->getEnd() : nameEnd->getEnd()},
          "Cannot declare an immutable variable without an initial expression");
    }
  }

  consumeNewlineOrBlockEnd();
  llvm::SMLoc endLoc = nameEnd->getEnd();
  if (expr != nullptr) {
    endLoc = expr->getEnd();
  } else if (type != nullptr) {
    endLoc = type->getEnd();
  }
  return std::make_unique<VarDecl>(llvm::SMRange{startTok->getStart(), endLoc}, std::move(vars),
                                   std::move(type), std::move(expr), isMutable, isExported,
                                   fieldIsPrivate, fieldIsStatic);
}

auto Parser::parseClassFields(bool fieldIsPrivate, bool fieldIsStatic)
    -> std::vector<std::unique_ptr<VarDecl>> {
  size_t const declStart = index;
  std::vector<std::unique_ptr<VarDecl>> fields;
  fields.push_back(parseVarDecl(fieldIsPrivate, fieldIsStatic));
  VarDecl& decl = *fields.front();
  size_t const nameCount = decl.getVarLiterals().size();
  if (nameCount == 1U) {
    return fields;
  }
  // As anywhere else, names with a value destructure it (and a type is then the tuple's); here
  // the value must be a tuple literal, whose elements become the fields' defaults. Without a
  // value, every name has the type.
  auto* tuple = llvm::dyn_cast_if_present<TupleLiteral>(decl.getValue());
  TypeExpr* declType = decl.getType();
  if (decl.getValue() != nullptr &&
      (tuple == nullptr || tuple->getElements().size() != nameCount ||
       (declType != nullptr && (declType->getType() != TokenType::TUPLE_TYPE ||
                                declType->getParams().size() != nameCount)))) {
    throw ParserError(decl.getSpan(),
                      "Fields declared together take one type (`var x, y: float`) or a tuple "
                      "literal with a value for each (`var x, y = (0.0, 1.0)`)");
  }
  if (keepSourceSyntax) {
    return fields; // the formatter prints the declaration as written
  }
  return splitDeclaration(std::move(fields.front()), declStart);
}

auto Parser::splitDeclaration(std::unique_ptr<VarDecl> declaration, size_t declStart)
    -> std::vector<std::unique_ptr<VarDecl>> {
  VarDecl& decl = *declaration;
  size_t const nameCount = decl.getVarLiterals().size();
  auto* tuple = llvm::dyn_cast_if_present<TupleLiteral>(decl.getValue());
  // Each name gets its own copy of the type: parse it again from its tokens.
  size_t typeIndex = 0;
  if (decl.getType() != nullptr && tuple == nullptr) {
    char const* const typeStart = decl.getType()->getStart().getPointer();
    typeIndex = declStart;
    while (typeIndex < tokenCount && tokenData[typeIndex].getStart().getPointer() != typeStart) {
      ++typeIndex;
    }
  }
  size_t const endIndex = index;
  std::vector<std::unique_ptr<Literal>> names = decl.takeVarLiterals();
  std::unique_ptr<TypeExpr> firstType = decl.takeType();
  std::vector<std::unique_ptr<Expression>> values;
  std::vector<std::unique_ptr<TypeExpr>> elementTypes;
  if (tuple != nullptr) {
    values = tuple->takeElements();
    if (firstType != nullptr) {
      elementTypes = firstType->takeParams();
    }
  }
  std::vector<std::unique_ptr<VarDecl>> parts;
  for (size_t i = 0; i < nameCount; ++i) {
    std::unique_ptr<TypeExpr> type;
    if (!elementTypes.empty()) {
      type = std::move(elementTypes[i]);
    } else if (i == 0U) {
      type = std::move(firstType);
    } else if (typeIndex != 0U) {
      index = typeIndex;
      type = parseType();
    }
    std::unique_ptr<Expression> value = values.empty() ? nullptr : std::move(values[i]);
    llvm::SMLoc const start = i == 0U ? decl.getStart() : names[i]->getStart();
    llvm::SMLoc const end = value != nullptr  ? value->getEnd()
                            : type != nullptr ? type->getEnd()
                                              : names[i]->getEnd();
    std::vector<std::unique_ptr<Literal>> name;
    name.push_back(std::move(names[i]));
    parts.push_back(std::make_unique<VarDecl>(
        llvm::SMRange{start, end}, std::move(name), std::move(type), std::move(value),
        decl.getMutability(), decl.isExported(), decl.getIsPrivate(), decl.getIsStatic()));
  }
  index = endIndex;
  return parts;
}

auto Parser::parseLocalVarDecl() -> std::unique_ptr<Statement> {
  size_t const declStart = index;
  auto decl = parseVarDecl();
  // `var a, b: int` declares each name with the type (with a value, the names destructure it).
  if (decl->getVarLiterals().size() == 1U || decl->getValue() != nullptr || keepSourceSyntax) {
    return decl;
  }
  std::vector<std::unique_ptr<VarDecl>> parts = splitDeclaration(std::move(decl), declStart);
  for (size_t i = 1; i < parts.size(); ++i) {
    splitDeclarations.push_back(std::move(parts[i]));
  }
  return std::move(parts.front());
}

auto Parser::appendStatement(std::vector<std::unique_ptr<Statement>>& statements,
                             std::unique_ptr<Statement> statement) -> void {
  statements.push_back(std::move(statement));
  for (auto& declaration : splitDeclarations) {
    statements.push_back(std::move(declaration));
  }
  splitDeclarations.clear();
}

auto Parser::parseIf() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::IF);
  skipNewlines();

  std::vector<std::unique_ptr<Expression>> conds;
  std::vector<std::unique_ptr<Compound>> blocks;

  // Read first If cond and block
  conds.push_back(parseExpression());
  blocks.push_back(parseBlock());

  while (true) {
    skipNewlines();
    if (!advanceIfMatchAny<TokenType::ELSE_IF>()) {
      break;
    }
    skipNewlines();
    conds.push_back(parseExpression());
    blocks.push_back(parseBlock());
  }
  skipNewlines();
  if (advanceIfMatchAny<TokenType::ELSE>()) {
    conds.push_back(std::make_unique<Else>(peek()->span));
    blocks.push_back(parseBlock());
  }

  return std::make_unique<If>(llvm::SMRange{loc.Start, blocks.back()->getEnd()}, std::move(conds),
                              std::move(blocks));
}

auto Parser::parseWhile() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::WHILE);
  skipNewlines();

  auto cond = parseExpression();
  auto block = parseBlock();

  return std::make_unique<While>(llvm::SMRange{loc.Start, block->getEnd()}, std::move(cond),
                                 std::move(block));
}

auto Parser::parseFor() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::FOR);
  std::vector<std::unique_ptr<Literal>> names;
  do {
    auto* identifier = consume(TokenType::IDENTIFIER);
    names.push_back(
        std::make_unique<Literal>(identifier->span, identifier->str(), identifier->type));
  } while (advanceIfMatchAny<TokenType::COMMA>());
  consume(TokenType::IN);
  skipNewlines();
  auto iterable = parseExpression();
  auto block = parseBlock();
  llvm::SMRange const span{loc.Start, block->getEnd()};
  if (names.size() == 1U) {
    return std::make_unique<ForIn>(span, std::move(names.front()), std::move(iterable),
                                   std::move(block));
  }
  // `for k, v in xs` is `for item in xs { let k, v = item ... }`: the item is a hidden name at
  // the start of the names (no width, so the names keep their own hover and definition).
  llvm::SMRange const itemSpan{names.front()->getStart(), names.front()->getStart()};
  llvm::SMRange const namesSpan{names.front()->getStart(), names.back()->getEnd()};
  auto destructure = std::make_unique<VarDecl>(
      namesSpan, std::move(names), nullptr,
      std::make_unique<Literal>(itemSpan, std::string{FOR_ITEM_NAME}, TokenType::IDENTIFIER),
      false);
  destructure->setDeclaresLoopNames();
  return std::make_unique<ForIn>(
      span, std::make_unique<Literal>(itemSpan, std::string{FOR_ITEM_NAME}, TokenType::IDENTIFIER),
      std::move(iterable), std::move(block), std::move(destructure));
}

auto Parser::parseAssignmentTarget() -> std::unique_ptr<Expression> {
  // `*p = v` stores through a raw pointer: the target is a dereference.
  auto target = checkAny<TokenType::STAR, TokenType::POWER>() ? parseUnary() : parsePostfix();

  auto* literalPtr = llvm::dyn_cast_if_present<Literal>(target.get());
  auto* dotOpPtr = llvm::dyn_cast_if_present<DotOp>(target.get());
  auto* subscriptPtr = llvm::dyn_cast_if_present<SubscriptOp>(target.get());
  auto* derefPtr = llvm::dyn_cast_if_present<UnaryOp>(target.get());

  if ((literalPtr == nullptr || literalPtr->getType() != TokenType::IDENTIFIER) &&
      dotOpPtr == nullptr && subscriptPtr == nullptr &&
      (derefPtr == nullptr || derefPtr->getOperator() != TokenType::STAR)) {
    throw ParserError(target->getSpan(), "Expected identifier, field access, subscript, or "
                                         "pointer dereference for assignment");
  }
  return target;
}

auto Parser::parseAssignment() -> std::unique_ptr<Statement> {
  auto identifier = parseAssignmentTarget();
  if (check(TokenType::COMMA)) {
    return parseParallelAssignment(std::move(identifier));
  }

  if (checkAssignmentOperator(0)) {
    auto op = advance()->type;
    skipNewlines();
    auto expr = parseExpression();

    consumeNewlineOrBlockEnd();
    return std::make_unique<Assignment>(llvm::SMRange{identifier->getStart(), expr->getEnd()},
                                        std::move(identifier), op, std::move(expr));
  }

  error(peek(), fmt::format("Unsupported assignment operator: {}", peek()->lexeme));
}

auto Parser::parseParallelAssignment(std::unique_ptr<Expression> first)
    -> std::unique_ptr<Statement> {
  // `a, b = b, a`: the targets, then the values (several, or one tuple).
  std::vector<std::unique_ptr<Expression>> targets;
  targets.push_back(std::move(first));
  while (advanceIfMatchAny<TokenType::COMMA>()) {
    targets.push_back(parseAssignmentTarget());
  }
  llvm::SMLoc const start = targets.front()->getStart();
  llvm::SMRange const targetsSpan{start, targets.back()->getEnd()};
  if (!check(TokenType::EQUAL)) {
    throw ParserError(peek()->span, fmt::format("Assigning to several targets needs `=`, found {}",
                                                peek()->lexeme));
  }
  advance();
  skipNewlines();
  std::vector<std::unique_ptr<Expression>> values;
  values.push_back(parseExpression());
  while (advanceIfMatchAny<TokenType::COMMA>()) {
    skipNewlines();
    values.push_back(parseExpression());
  }
  llvm::SMLoc const end = values.back()->getEnd();
  std::unique_ptr<Expression> rhs;
  if (values.size() == 1U) {
    rhs = std::move(values.front());
  } else {
    llvm::SMRange const valuesSpan{values.front()->getStart(), end};
    rhs = std::make_unique<TupleLiteral>(valuesSpan, std::move(values));
  }
  consumeNewlineOrBlockEnd();
  // Each target is assigned from a hidden name holding its value, so every value is evaluated
  // before any target changes. The names are local to the statement.
  std::vector<std::unique_ptr<Literal>> valueNames;
  for (size_t i = 0; i < targets.size(); ++i) {
    llvm::SMRange const at{targets[i]->getStart(), targets[i]->getStart()};
    valueNames.push_back(std::make_unique<Literal>(
        at, std::string{PARALLEL_VALUE_PREFIX} + std::to_string(i), TokenType::IDENTIFIER));
  }
  return std::make_unique<Assignment>(
      llvm::SMRange{start, end}, std::make_unique<TupleLiteral>(targetsSpan, std::move(targets)),
      TokenType::EQUAL, std::move(rhs), std::move(valueNames));
}

auto Parser::parseBreak() -> std::unique_ptr<Statement> {
  auto span = consume(TokenType::BREAK)->span;
  consumeNewlineOrBlockEnd();
  return std::make_unique<Break>(span);
}

auto Parser::parseContinue() -> std::unique_ptr<Statement> {
  auto span = consume(TokenType::CONTINUE)->span;
  consumeNewlineOrBlockEnd();
  return std::make_unique<Continue>(span);
}

auto Parser::parseReturn() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::RETURN);
  consumeIndentedContinuationNewlines(previous()->getStart());
  if (check(TokenType::NEWLINE) || peek()->type == TokenType::EOF_TOKEN ||
      check(TokenType::RIGHT_BRACE)) {
    consumeNewlineOrBlockEnd();
    if (inAsyncBody && !keepSourceSyntax) {
      if (asyncBodyReturnsValue) {
        error(loc, "This async function must return a value");
      }
      return std::make_unique<Return>(loc, asyncTaskResult(loc, asyncNoResult(loc)));
    }
    return std::make_unique<Return>(loc, nullptr);
  }
  auto val = parseExpression();
  consumeNewlineOrBlockEnd();
  llvm::SMRange const span{loc.Start, val->getEnd()};
  if (inAsyncBody && !keepSourceSyntax) {
    val = asyncTaskResult(span, std::move(val));
  }
  return std::make_unique<Return>(span, std::move(val));
}

auto Parser::parseThrow() -> std::unique_ptr<Statement> {
  const Token* keyword = consume(TokenType::THROW);
  if (check(TokenType::NEWLINE) || check(TokenType::RIGHT_BRACE) ||
      peek()->type == TokenType::EOF_TOKEN) {
    error(keyword, "Expected the error to throw after `throw`");
  }
  auto value = parseExpression();
  consumeNewlineOrBlockEnd();
  return std::make_unique<Throw>(llvm::SMRange{keyword->getStart(), value->getEnd()},
                                 std::move(value));
}

auto Parser::uncaughtErrorClause(llvm::SMRange at) -> CatchClause {
  // catch __error { __uncaughtError(__error) }
  std::vector<std::unique_ptr<Expression>> arguments;
  arguments.push_back(std::make_unique<Literal>(at, "__error", TokenType::IDENTIFIER));
  std::vector<std::unique_ptr<Statement>> statements;
  statements.push_back(std::make_unique<ExpressionStatement>(
      at,
      std::make_unique<FuncCall>(at, "__uncaughtError", std::vector<std::unique_ptr<TypeExpr>>{},
                                 std::move(arguments))));
  CatchClause report;
  report.span = at;
  report.name = "__error";
  report.nameSpan = at;
  report.body = std::make_unique<BlockExpr>(
      at, std::make_unique<Compound>(at, std::move(statements)), nullptr);
  report.endsProgram = true;
  return report;
}

auto Parser::stopProgramOnError(llvm::SMRange at, std::unique_ptr<Expression> covered)
    -> std::unique_ptr<Expression> {
  std::vector<CatchClause> clauses;
  clauses.push_back(uncaughtErrorClause(at));
  return std::make_unique<TryExpr>(at, TryMode::CATCH, std::move(covered), std::move(clauses));
}

auto Parser::tryStatementAssigns() -> bool {
  // `try a[i] = v`: an assignment operator outside any brackets, before any `catch`.
  int depth = 0;
  for (unsigned long i = 1; !checkAny<TokenType::NEWLINE, TokenType::EOF_TOKEN>(i); ++i) {
    if (checkAny<TokenType::LEFT_PAREN, TokenType::LEFT_SQUARE, TokenType::LEFT_BRACE>(i)) {
      ++depth;
    } else if (checkAny<TokenType::RIGHT_PAREN, TokenType::RIGHT_SQUARE, TokenType::RIGHT_BRACE>(
                   i)) {
      --depth;
    } else if (depth == 0 && check(TokenType::CATCH, i)) {
      return false;
    } else if (depth == 0 && checkAssignmentOperator(i)) {
      return true;
    }
  }
  return false;
}

auto Parser::parseTryAssignment() -> std::unique_ptr<Statement> {
  // `try a[i] = v`, `try? total += x`: the assignment is the code the `try` covers (its `[]=`
  // or operator may throw).
  const Token* keyword = consume(TokenType::TRY);
  TryMode mode = TryMode::PROPAGATE;
  if (checkAny<TokenType::QUESTION, TokenType::BANG>() && peek()->getStart() == keyword->getEnd()) {
    mode = advance()->type == TokenType::QUESTION ? TryMode::OPTIONAL : TryMode::FORCE;
  }
  std::unique_ptr<Statement> assignment = parseAssignment();
  llvm::SMRange const span{keyword->getStart(), assignment->getEnd()};
  std::vector<std::unique_ptr<Statement>> statements;
  statements.push_back(std::move(assignment));
  auto block = std::make_unique<BlockExpr>(
      span, std::make_unique<Compound>(span, std::move(statements)), nullptr);
  std::vector<CatchClause> clauses;
  if (!keepSourceSyntax &&
      (mode == TryMode::FORCE || (mode == TryMode::PROPAGATE && functionDepth == 0U))) {
    clauses.push_back(uncaughtErrorClause(span));
    mode = TryMode::CATCH;
  }
  auto node = std::make_unique<TryExpr>(span, mode, std::move(block), std::move(clauses));
  node->markCoversAssignment();
  return std::make_unique<ExpressionStatement>(span, std::move(node));
}

auto Parser::parseTry() -> std::unique_ptr<Expression> {
  const Token* keyword = consume(TokenType::TRY);
  TryMode mode = TryMode::PROPAGATE;
  // `try?` and `try!`: the mark is written against the keyword.
  if (checkAny<TokenType::QUESTION, TokenType::BANG>() && peek()->getStart() == keyword->getEnd()) {
    mode = advance()->type == TokenType::QUESTION ? TryMode::OPTIONAL : TryMode::FORCE;
  }
  // `try { ... } catch`, unless the brace opens a dict literal (`try {"a": f()}`).
  bool const block = check(TokenType::LEFT_BRACE) && !matchArmOpeningBraceBeginsDictLiteral();
  size_t const topLevelTriesBefore = topLevelTries.size();
  std::unique_ptr<Expression> operand = block ? parseBlockExpr() : parseInfix(Precedence::Or);
  size_t const topLevelTriesInOperand = topLevelTries.size();
  if (operand == nullptr) {
    error(keyword, "Expected an expression after `try`");
  }
  std::vector<CatchClause> clauses;
  auto atCatch = [this]() -> bool {
    unsigned long offset = 0;
    skipNewlinesAt(offset);
    return check(TokenType::CATCH, offset);
  };
  while (atCatch()) {
    skipNewlines();
    CatchClause clause;
    const Token* catchToken = consume(TokenType::CATCH);
    if (check(TokenType::IDENTIFIER)) {
      const Token* name = advance();
      clause.name = name->str();
      clause.nameSpan = name->span;
      if (advanceIfMatchAny<TokenType::COLON>()) {
        clause.type = parseType();
      }
    }
    if (!check(TokenType::LEFT_BRACE)) {
      error(peek(), "Expected '{' to start the body of `catch`");
    }
    clause.body = parseBlockExpr();
    clause.span = llvm::SMRange{catchToken->getStart(), clause.body->getEnd()};
    if (!clauses.empty() && clauses.back().type == nullptr) {
      error(catchToken, "A `catch` without a type takes every error: it is the last one");
    }
    clauses.push_back(std::move(clause));
  }
  if (!clauses.empty()) {
    if (mode != TryMode::PROPAGATE) {
      error(keyword, "`try?` and `try!` take no `catch`");
    }
    mode = TryMode::CATCH;
  } else if (block) {
    error(keyword, "A `try { ... }` block needs a `catch`");
  }
  llvm::SMLoc const end = clauses.empty() ? operand->getEnd() : clauses.back().span.End;
  bool passesOnAtTopLevel = false;
  // An error nothing handles stops the program: `try!`, and a `try` in the program's own
  // statements, which no function's caller could receive it from.
  //   try e catch __error { __uncaughtError(__error) }
  if (!keepSourceSyntax &&
      (mode == TryMode::FORCE || (mode == TryMode::PROPAGATE && functionDepth == 0U))) {
    clauses.push_back(uncaughtErrorClause(llvm::SMRange{keyword->getStart(), end}));
    passesOnAtTopLevel = mode == TryMode::PROPAGATE;
    mode = TryMode::CATCH;
  }
  // The `try`s inside the code of one that handles errors hand theirs to it.
  if (!passesOnAtTopLevel && mode != TryMode::PROPAGATE) {
    for (size_t i = topLevelTriesBefore; i < topLevelTriesInOperand; ++i) {
      topLevelTries[i]->passErrorOn();
    }
    topLevelTries.erase(topLevelTries.begin() + static_cast<std::ptrdiff_t>(topLevelTriesBefore),
                        topLevelTries.begin() +
                            static_cast<std::ptrdiff_t>(topLevelTriesInOperand));
  }
  auto node = std::make_unique<TryExpr>(llvm::SMRange{keyword->getStart(), end}, mode,
                                        std::move(operand), std::move(clauses));
  if (passesOnAtTopLevel) {
    topLevelTries.push_back(node.get());
  }
  return node;
}

auto Parser::parseDefer() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::DEFER);
  auto val = parseStatement(false);

  // Don't consume newline, since statement will
  return std::make_unique<Defer>(llvm::SMRange{loc.Start, val->getEnd()}, std::move(val));
}

auto Parser::parseStatement(bool isTopLevel) -> std::unique_ptr<Statement> {
  skipNewlines();

  if (check(TokenType::AT)) {
    const Token* atSign = peek();
    pendingDecorators = parseDecorators();
    if (!isTopLevel ||
        !(checkAny<TokenType::FUNC, TokenType::CLASS, TokenType::ENUM, TokenType::EXPORT>() ||
          atFunctionDeclaration())) {
      error(atSign, "Decorators go before a function, a method, a class or an enum");
    }
  }

  if ((checkAny<TokenType::FUNC, TokenType::IMPORT, TokenType::CLASS, TokenType::ENUM,
                TokenType::TYPE, TokenType::TRAIT, TokenType::EXPORT>() ||
       atFunctionDeclaration() || atExtensionDeclaration()) &&
      !isTopLevel) {
    error(peek(), "Statement not allowed inside a block");
  }

  if (check(TokenType::PRIVATE) || check(TokenType::OVERLOAD)) {
    error(peek(), "`private` and `overload` are only valid on class fields and methods");
  }
  if (check(TokenType::STATIC)) {
    error(peek(), "`static` is only valid on class fields and methods");
  }
  switch (peek()->type) {
  case TokenType::ASYNC:
    if (!atFunctionDeclaration()) {
      break;
    }
    [[fallthrough]];
  case TokenType::FUNC:
    return parseFunctionDeclaration();
  case TokenType::TRAIT:
    return parseTrait();
  case TokenType::IMPORT:
  case TokenType::FROM:
    return parseImport();
  case TokenType::TYPE:
    return parseTypeAlias();
  case TokenType::CLASS:
    return parseClass();
  case TokenType::ENUM:
    return parseEnum();
  case TokenType::EXPORT:
    return parseExport();
  case TokenType::IDENTIFIER:
    if (atExtensionDeclaration()) {
      return parseExtension();
    }
    break;
  case TokenType::LET:
  case TokenType::VAR:
    return parseLocalVarDecl();
  case TokenType::IF:
    return parseIf();
  case TokenType::WHILE:
    return parseWhile();
  case TokenType::FOR:
    return parseFor();
  case TokenType::BREAK:
    return parseBreak();
  case TokenType::CONTINUE:
    return parseContinue();
  case TokenType::RETURN:
    return parseReturn();
  case TokenType::DEFER:
    return parseDefer();
  case TokenType::THROW:
    return parseThrow();
  default:
    break;
  }
  if (check(TokenType::TRY) && tryStatementAssigns()) {
    return parseTryAssignment();
  }
  if (lineHasAssignmentOperatorAt(0)) {
    return parseAssignment();
  }

  // Anything else is an expression statement.
  auto expr = parseExpression();
  consumeNewlineOrBlockEnd();
  return std::make_unique<ExpressionStatement>(expr->getSpan(), std::move(expr));
}

auto Parser::skipBlock() -> const Token* {
  skipNewlines();
  consume(TokenType::LEFT_BRACE);
  // `${...}` in strings has its own token types, so braces balance.
  unsigned depth = 1;
  while (!check(TokenType::EOF_TOKEN)) {
    const Token* tok = advance();
    if (tok->type == TokenType::LEFT_BRACE) {
      ++depth;
    } else if (tok->type == TokenType::RIGHT_BRACE && --depth == 0U) {
      return tok;
    }
  }
  error(peek(), "Expected '}' at the end of the function body");
}

auto Parser::parseBlock(std::unique_ptr<Expression>* tailExpr) -> std::unique_ptr<Compound> {
  skipNewlines();
  auto* openBrace = consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<Statement>> statements;

  auto startsStatement = [this]() -> bool {
    return checkAny<TokenType::FUNC, TokenType::TRAIT, TokenType::IMPORT, TokenType::FROM,
                    TokenType::CLASS, TokenType::ENUM, TokenType::EXPORT, TokenType::LET,
                    TokenType::VAR, TokenType::IF, TokenType::WHILE, TokenType::FOR,
                    TokenType::BREAK, TokenType::CONTINUE, TokenType::RETURN, TokenType::DEFER,
                    TokenType::THROW>();
  };

  while (true) {
    skipNewlines();
    if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
      break;
    }
    try {
      if (tailExpr == nullptr || startsStatement() || lineHasAssignmentOperatorAt(0)) {
        appendStatement(statements, parseStatement(false));
        continue;
      }
      // In a block expression, an expression followed only by the closing brace is its value.
      std::unique_ptr<Expression> expr = parseExpression();
      unsigned long offset = 0;
      skipNewlinesAt(offset);
      if (check(TokenType::RIGHT_BRACE, offset)) {
        skipNewlines();
        *tailExpr = std::move(expr);
        break;
      }
      consumeNewlineOrBlockEnd();
      statements.push_back(std::make_unique<ExpressionStatement>(expr->getSpan(), std::move(expr)));
    } catch (const ParserError& err) {
      recoverFromParserError(err);
    }
  }

  auto* closeBrace = consume(TokenType::RIGHT_BRACE);
  return std::make_unique<Compound>(llvm::SMRange{openBrace->getStart(), closeBrace->getEnd()},
                                    std::move(statements));
}

auto Parser::parseParameterList(bool allowVarargsEllipsis, bool allowPack)
    -> ParameterListParseResult {
  ParameterListParseResult result;
  consume(TokenType::LEFT_PAREN);
  bool takesPack = false;
  bool takesVariadic = false;
  parseCommaList(TokenType::RIGHT_PAREN, [&] {
    if (result.varargs) {
      error(peek(), "Varargs should be the last parameter");
    }
    if (takesPack) {
      error(peek(), "A pack parameter (`args: A...`) is the last parameter");
    }
    if (takesVariadic) {
      error(peek(), "A variadic parameter (`xs: T...`) is the last parameter");
    }
    if (allowVarargsEllipsis && advanceIfMatchAny<TokenType::ELLIPSIS>()) {
      result.varargs = true;
      return;
    }
    std::unique_ptr<Expression> defaultVal;
    std::unique_ptr<TypeExpr> type;
    auto* paramIdent = consume(TokenType::IDENTIFIER);
    if (advanceIfMatchAny<TokenType::COLON>()) {
      type = parseType();
      if (advanceIfMatchAny<TokenType::ELLIPSIS>()) {
        const Token* ellipsis = previous();
        if (allowPack) {
          // `args: A...` on a lambda: the rest of the arguments, as one value of the pack's
          // tuple type.
          type->markSpread();
          takesPack = true;
        } else if (allowVarargsEllipsis) {
          error(ellipsis, "An extern function takes C's variable arguments as a bare `...`");
        } else {
          // `xs: T...`: the rest of the arguments, gathered into a `list<T>`.
          takesVariadic = true;
          std::string listName = "list<" + type->getName() + ">";
          llvm::SMRange const listSpan{type->getStart(), ellipsis->getEnd()};
          std::vector<std::unique_ptr<TypeExpr>> element;
          element.push_back(std::move(type));
          type = std::make_unique<TypeExpr>(listSpan, std::move(listName), TokenType::CUSTOM_TYPE,
                                            std::move(element));
        }
        if (check(TokenType::EQUAL)) {
          error(peek(), takesPack ? "A pack parameter has no default value"
                                  : "A variadic parameter has no default value: without "
                                    "arguments it is an empty list");
        }
      }
    }
    if (advanceIfMatchAny<TokenType::EQUAL>()) {
      skipNewlines();
      defaultVal = parseExpression();
    }
    if (!defaultVal && !type) {
      throw ParserError(paramIdent->span, "{} should have either a type, a value or both specified",
                        paramIdent->lexeme);
    }
    result.parameters.push_back(std::make_unique<Parameter>(paramIdent->str(), paramIdent->span,
                                                            std::move(type), takesVariadic,
                                                            std::move(defaultVal)));
  });
  consume(TokenType::RIGHT_PAREN);
  return result;
}

auto Parser::parseThrowsClause() -> ThrowsClause {
  ThrowsClause clause;
  if (!advanceIfMatchAny<TokenType::THROWS>()) {
    return clause;
  }
  clause.present = true;
  clause.span = previous()->span;
  // `throws` alone is followed by the result, the body or the end of the declaration.
  if (checkAny<TokenType::IDENTIFIER, TokenType::LEFT_PAREN>()) {
    clause.type = parseType();
    clause.span.End = clause.type->getEnd();
  }
  return clause;
}

auto Parser::collectThrowsNames(const TypeExpr* type, bool afterThrows,
                                std::vector<std::string>& names, std::vector<std::string>& others)
    -> void {
  if (type == nullptr) {
    return;
  }
  if (type->getType() == TokenType::CUSTOM_TYPE && type->getTypeArgs().empty()) {
    (afterThrows ? names : others).push_back(type->getName());
  }
  bool const listOfErrors = afterThrows && type->getType() == TokenType::UNION_TYPE;
  collectThrowsNames(type->getElementType(), false, names, others);
  for (const TypeExpr* argument : type->getTypeArgs()) {
    collectThrowsNames(argument, false, names, others);
  }
  for (const TypeExpr* part : type->getParams()) {
    collectThrowsNames(part, listOfErrors, names, others);
  }
  collectThrowsNames(type->getReturnType(), false, names, others);
  collectThrowsNames(type->getThrowsType(), true, names, others);
}

auto Parser::takeErrorParameters(std::vector<GenericParamDecl>& genericParams,
                                 const std::vector<std::unique_ptr<Parameter>>& parameters,
                                 const ThrowsClause& throwsClause, const TypeExpr* returnType)
    -> std::vector<std::string> {
  // A name used as a type too (`-> ThrowingTask<T, E>`) stays a type parameter: the function is
  // then made once for each `E`, which its result's type needs.
  std::vector<std::string> named;
  std::vector<std::string> others;
  collectThrowsNames(throwsClause.type.get(), true, named, others);
  collectThrowsNames(returnType, false, named, others);
  for (const auto& parameter : parameters) {
    collectThrowsNames(parameter->type.get(), false, named, others);
  }
  std::vector<std::string> errorParams;
  std::erase_if(genericParams, [&](const GenericParamDecl& param) {
    if (!llvm::is_contained(named, param.name) || llvm::is_contained(others, param.name)) {
      return false;
    }
    if (param.isPack || !param.traitBounds.empty()) {
      error(param.span, fmt::format("`{}` stands for the errors of a function argument "
                                    "(`throws {}`): it takes no bound and is not a pack",
                                    param.name, param.name));
    }
    errorParams.push_back(param.name);
    return true;
  });
  return errorParams;
}

auto Parser::parseReturnTypeOrVoid() -> std::unique_ptr<TypeExpr> {
  if (advanceIfMatchAny<TokenType::ARROW>()) {
    return parseType();
  }
  return std::make_unique<TypeExpr>(previous()->span, "void", TokenType::VOID_TYPE);
}

auto Parser::parseFunctionDeclaration(bool methodIsPrivate, bool declaresInheritanceOverload,
                                      bool methodIsStatic) -> std::unique_ptr<Statement> {
  std::vector<Decorator> decorators = takeDecorators();
  auto loc = isExported ? previous()->span : peek()->span;
  llvm::SMLoc const declarationStart = loc.Start;
  if (!decorators.empty()) {
    loc.Start = decorators.front().span.Start;
  }
  // The class or enum the function is a method of (the body below is parsed outside it).
  std::string const ownerType =
      inClass || inEnum || inExtension ? enclosingTypeName : std::string{};
  if (methodIsStatic && !inClass && !inEnum && !inExtension) {
    error(peek(), "`static func` is only allowed inside class, enum or extension bodies");
  }
  bool const asyncFunc = advanceIfMatchAny<TokenType::ASYNC>();
  consume(TokenType::FUNC);
  // `export class` / `export func` leave isExported set; locals inside the body must not inherit
  // it.
  bool const funcExported = isExported;
  bool externFunc = false;
  std::string externLibrary;

  if (advanceIfMatchAny<TokenType::EXTERN>()) {
    externFunc = true;
    // `func extern "curl" curl_easy_init()`: the library that defines the function.
    if (check(TokenType::STRING)) {
      const Token* libraryTok = consume(TokenType::STRING);
      externLibrary = libraryTok->str();
      if (externLibrary.empty()) {
        error(libraryTok, "Expected a library name after `extern`");
      }
    }
  }

  if (externFunc && asyncFunc) {
    error(previous(), "An extern function cannot be `async`");
    return nullptr;
  }
  if (externFunc && (inClass || inEnum || inExtension)) {
    error(previous(), "Extern functions are not allowed in class, enum or extension definitions.");
  }
  if (externFunc && !decorators.empty()) {
    error(decorators.front().span, "An extern function takes no decorators");
  }

  std::string functionName;
  llvm::SMRange functionNameSpan;
  llvm::SMRange overloadGlyphSpan{};
  std::optional<TokenType> pendingOverloadOperatorToken;
  if (asyncFunc && check(TokenType::OPERATOR)) {
    error(peek(), "An operator cannot be `async`");
    return nullptr;
  }
  if (advanceIfMatchAny<TokenType::OPERATOR>()) {
    if (methodIsStatic) {
      error(previous(), "`static` cannot be used with `operator` declarations");
    }
    if (!inClass) {
      error(previous(), "Operator declarations are only allowed in class definition.");
    }
    llvm::SMLoc operatorStart = previous()->getStart();
    llvm::SMLoc operatorEnd = previous()->getEnd();
    if (advanceIfMatchAny<TokenType::LEFT_SQUARE>()) {
      llvm::SMLoc const bracketStart = previous()->getStart();
      consume(TokenType::RIGHT_SQUARE, "Expected ']' after operator '['");
      operatorEnd = previous()->getEnd();
      overloadGlyphSpan = llvm::SMRange{bracketStart, operatorEnd};
      functionName = std::string{OperatorUtils::SUBSCRIPT_GET_NAME};
      if (advanceIfMatchAny<TokenType::EQUAL>()) {
        operatorEnd = previous()->getEnd();
        overloadGlyphSpan = llvm::SMRange{bracketStart, operatorEnd};
        functionName = std::string{OperatorUtils::SUBSCRIPT_SET_NAME};
      }
    } else {
      const Token* opToken = advance();
      if (!OperatorUtils::isOverloadableDeclarationToken(opToken->type)) {
        error(opToken,
              fmt::format("Unsupported operator declaration token {}", NAMEOF_ENUM(opToken->type)));
      }
      operatorEnd = opToken->getEnd();
      overloadGlyphSpan = opToken->span;
      pendingOverloadOperatorToken = opToken->type;
    }
    functionNameSpan = llvm::SMRange{operatorStart, operatorEnd};
  } else {
    if (!checkAny<TokenType::IDENTIFIER, TokenType::STRING_TYPE>()) {
      error(peek(), "Expected function name");
    }
    const Token* nameTok = advance();
    functionName = nameTok->str();
    functionNameSpan = nameTok->span;
  }
  // `func new?(...)`: a constructor that may give no object.
  bool failable = false;
  if (check(TokenType::QUESTION) && peek()->getStart() == previous()->getEnd()) {
    if (!inClass || functionName != "new") {
      error(peek(), "Only a constructor can be `new?` (one that may give no object)");
    }
    advance();
    failable = true;
  }
  std::vector<GenericParamDecl> genericParams = parseGenericParamList(true);

  auto [parameters, varargs] = parseParameterList(externFunc);

  if (overloadGlyphSpan.isValid() && !parameters.empty() && parameters.back()->variadic) {
    error(parameters.back()->nameSpan, "An operator takes no variadic parameter");
  }
  if (pendingOverloadOperatorToken.has_value()) {
    const TokenType opKind = *pendingOverloadOperatorToken;
    bool const unary = parameters.empty();
    auto operatorName = unary ? OperatorUtils::getUnaryOperatorName(opKind)
                              : OperatorUtils::getBinaryOperatorName(opKind);
    if (!operatorName.has_value()) {
      error(previous(),
            fmt::format("Operator {} is not overloadable as a {} operator ({} parameters)",
                        NAMEOF_ENUM(opKind), unary ? "unary" : "binary", unary ? "no" : "with"));
    }
    functionName = std::string{*operatorName};
  }

  if (asyncFunc && (inClass || inEnum) && (functionName == "new" || functionName == "deinit")) {
    error(previous(), fmt::format("`{}` cannot be `async`", functionName));
  }
  ThrowsClause throwsClause = parseThrowsClause();
  if (throwsClause.present) {
    if (externFunc) {
      error(throwsClause.span,
            "An extern function cannot be `throws`: a C function reports an error in its result");
    } else if ((inClass || inEnum) && functionName == "deinit") {
      error(throwsClause.span, "`deinit` cannot be `throws`");
    }
  }
  size_t const returnTypeIndex = index;
  std::unique_ptr<TypeExpr> returnType = parseReturnTypeOrVoid();
  // An async function's callers get a task for its result. The declared type is parsed a
  // second time, for the task the body creates.
  bool const lowerAsync = asyncFunc && !keepSourceSyntax;
  bool asyncReturnsValue = false;
  std::unique_ptr<TypeExpr> asyncTaskResult;
  if (lowerAsync) {
    usesAsync = true;
    llvm::SMRange const span = returnType->getSpan();
    asyncReturnsValue = returnType->getType() != TokenType::VOID_TYPE;
    if (asyncReturnsValue) {
      size_t const resume = index;
      index = returnTypeIndex;
      consume(TokenType::ARROW);
      asyncTaskResult = parseType();
      index = resume;
    }
    returnType = asyncTaskType(asyncReturnsValue ? std::move(returnType) : nullptr, span,
                               asyncErrorType(throwsClause));
  }

  if (externFunc) {
    consumeNewline();
    return std::make_unique<ExternFuncDecl>(
        llvm::SMRange{loc.Start, returnType->getEnd()}, functionName, functionNameSpan,
        std::move(genericParams), std::move(returnType), std::move(parameters), varargs,
        funcExported, std::move(externLibrary));
  }

  // `func f<T, E>(g: func(T) throws E) throws E`: E is not a type argument (the formatter's
  // parse keeps the list as written).
  std::vector<std::string> errorParams;
  if (!keepSourceSyntax && !externFunc) {
    errorParams = takeErrorParameters(genericParams, parameters, throwsClause, returnType.get());
  }
  std::unique_ptr<Compound> body;
  llvm::SMLoc funcEnd;
  bool const skipBody =
      skipFunctionBodies && genericParams.empty() && errorParams.empty() && !inGenericTypeBody;
  if (skipBody) {
    funcEnd = skipBlock()->getEnd();
  } else {
    bool const savedExported = isExported;
    isExported = false;
    // A method body is ordinary code: `let a, b = …` there is a destructuring local, not a field,
    // and class-only rules (operators, `static`) apply again only after the body.
    bool const savedInClass = inClass;
    bool const savedInEnum = inEnum;
    bool const savedInExtension = inExtension;
    inClass = false;
    inEnum = false;
    inExtension = false;
    llvm::scope_exit restoreMemberContext([this, savedInClass, savedInEnum, savedInExtension] {
      inClass = savedInClass;
      inEnum = savedInEnum;
      inExtension = savedInExtension;
    });
    bool const enclosingAsyncBody = inAsyncBody;
    bool const enclosingAsyncReturnsValue = asyncBodyReturnsValue;
    inAsyncBody = asyncFunc;
    asyncBodyReturnsValue = asyncReturnsValue;
    ++functionDepth;
    body = parseBlock();
    --functionDepth;
    inAsyncBody = enclosingAsyncBody;
    asyncBodyReturnsValue = enclosingAsyncReturnsValue;
    isExported = savedExported;
    funcEnd = body->getEnd();
    if (lowerAsync) {
      lowerAsyncBody(*body, std::move(asyncTaskResult), asyncErrorType(throwsClause),
                     throwsClause.present && throwsClause.type != nullptr
                         ? throwsClause.type->clone()
                         : nullptr);
    }
  }

  auto decl = std::make_unique<FuncDecl>(
      llvm::SMRange{loc.Start, funcEnd}, functionName, functionNameSpan, overloadGlyphSpan,
      std::move(genericParams), std::move(returnType), std::move(parameters), std::move(body),
      false, funcExported, methodIsPrivate, declaresInheritanceOverload, methodIsStatic);
  decl->setErrorParams(std::move(errorParams));
  if (failable) {
    decl->markFailable();
  }
  bool const throwing = throwsClause.present;
  // Calling an async function never throws: its errors reach whoever awaits its task.
  if (!lowerAsync) {
    decl->setThrows(std::move(throwsClause));
  }
  if (skipBody) {
    decl->markBodySkipped();
  } else if (asyncFunc && keepSourceSyntax) {
    decl->markAsync();
  } else if (lowerAsync) {
    decl->markCoroutine();
  }
  if (keepSourceSyntax) {
    decl->setDecorators(std::move(decorators));
    decl->setDeclarationStart(declarationStart);
    return decl;
  }
  if (decorators.empty()) {
    return decl;
  }
  std::optional<TestDeclaration> const test =
      takeTestDecorator(decorators, *decl, !ownerType.empty(), asyncFunc);
  bool const returnsValue = asyncFunc || decl->getReturnType()->getType() != TokenType::VOID_TYPE;
  unsigned const entryPointsBefore = entryPointCount;
  auto attributes = takeBuiltinDecorators(
      decorators, ownerType.empty() ? DecoratorTarget::FUNCTION : DecoratorTarget::METHOD,
      returnsValue, nullptr);
  if (asyncFunc && attributes != nullptr && attributes->inlineHint != InlineHint::NONE) {
    error(loc, "An async function cannot be `@inline` or `@noinline`");
  }
  bool const isEntryPoint = entryPointCount != entryPointsBefore;
  if (isEntryPoint && !decl->getParameters().empty()) {
    error(entryPointSpan,
          "A `@main` function takes no parameters: the program's arguments are `args()`");
  }
  if (isEntryPoint && !decl->getGenericParamDecls().empty()) {
    error(entryPointSpan, "A `@main` function cannot be generic");
  }
  decl->setAttributes(std::move(attributes));
  if (!decorators.empty()) {
    decl = lowerDecoratedFunction(std::move(decl), std::move(decorators), ownerType);
  }
  if (isEntryPoint) {
    entryPointDecl = decl.get();
    entryPointIsAsync = asyncFunc;
    entryPointThrows = throwing;
  }
  if (test.has_value()) {
    if (isEntryPoint) {
      error(test->span, "A test cannot be the program's `@main` function");
    }
    registerTest(*test, *decl, asyncFunc, throwing);
  }
  return decl;
}

auto Parser::atExtensionDeclaration() -> bool {
  // `extension` is a keyword only here, so `fs.extension(path)` and a variable of that name
  // keep working: the word, then the type it extends.
  return check(TokenType::IDENTIFIER) && peek()->lexeme == EXTENSION_KEYWORD &&
         (checkBuiltinType(1) || check(TokenType::IDENTIFIER, 1));
}

auto Parser::atFunctionDeclaration() -> bool {
  return check(TokenType::FUNC) || (check(TokenType::ASYNC) && check(TokenType::FUNC, 1));
}

auto Parser::asyncErrorType(const ThrowsClause& clause) -> std::unique_ptr<TypeExpr> {
  if (!clause.present) {
    return nullptr;
  }
  // A bare `throws` on an async function is any error: its task has to say what awaiting it
  // can throw before the body is checked.
  return clause.type != nullptr
             ? clause.type->clone()
             : std::make_unique<TypeExpr>(clause.span, "Error", TokenType::CUSTOM_TYPE);
}

auto Parser::asyncTaskType(std::unique_ptr<TypeExpr> resultType, llvm::SMRange span,
                           std::unique_ptr<TypeExpr> errorType) -> std::unique_ptr<TypeExpr> {
  std::string const module{ASYNC_MODULE_ALIAS};
  if (resultType == nullptr) {
    resultType = std::make_unique<TypeExpr>(span, "void", TokenType::VOID_TYPE);
  }
  bool const throws = errorType != nullptr;
  std::string name = module + "." + std::string{throws ? ASYNC_THROWING_TASK_CLASS : "Task"} + "<" +
                     resultType->getName() +
                     (throws ? ", " + errorType->getName() : std::string{}) + ">";
  std::vector<std::unique_ptr<TypeExpr>> typeArgs;
  typeArgs.push_back(std::move(resultType));
  if (throws) {
    typeArgs.push_back(std::move(errorType));
  }
  return std::make_unique<TypeExpr>(span, std::move(name), TokenType::CUSTOM_TYPE,
                                    std::move(typeArgs));
}

auto Parser::asyncTaskReference(llvm::SMRange span) -> std::unique_ptr<Expression> {
  return std::make_unique<Literal>(span, std::string{ASYNC_TASK_NAME}, TokenType::IDENTIFIER);
}

auto Parser::asyncTaskResult(llvm::SMRange span, std::unique_ptr<Expression> value)
    -> std::unique_ptr<Expression> {
  // The value goes into the function's task (`__set` returns the task).
  std::vector<std::unique_ptr<Expression>> args;
  args.push_back(std::move(value));
  auto set = std::make_unique<FuncCall>(span, "__set", std::vector<std::unique_ptr<TypeExpr>>{},
                                        std::move(args));
  set->markFromAsyncSyntax();
  return std::make_unique<DotOp>(span, asyncTaskReference(span), TokenType::DOT, std::move(set));
}

auto Parser::asyncNoResult(llvm::SMRange span) -> std::unique_ptr<Expression> {
  auto finished =
      std::make_unique<FuncCall>(span, "__finished", std::vector<std::unique_ptr<TypeExpr>>{},
                                 std::vector<std::unique_ptr<Expression>>{});
  return std::make_unique<DotOp>(
      span, std::make_unique<Literal>(span, std::string{ASYNC_MODULE_ALIAS}, TokenType::IDENTIFIER),
      TokenType::DOT, std::move(finished));
}

auto Parser::lowerAsyncBody(Compound& body, std::unique_ptr<TypeExpr> resultType,
                            std::unique_ptr<TypeExpr> errorType,
                            std::unique_ptr<TypeExpr> declaredErrors) -> void {
  bool const throws = errorType != nullptr;
  llvm::SMRange const span = body.getSpan();
  llvm::SMRange const start{span.Start, span.Start};
  llvm::SMRange const end{span.End, span.End};
  bool const returnsValue = resultType != nullptr;
  // Every `return x` is `return __task.__set(x)` (see parseReturn); a body without a result
  // ends with `return __task.__set(__async.__finished())`, its void value
  // (unless it already ends with a `return`, which the appended one would follow unreachably).
  if (!returnsValue &&
      (body.getChildren().empty() || !llvm::isa<Return>(body.getChildren().back()))) {
    body.addChild(std::make_unique<Return>(end, asyncTaskResult(end, asyncNoResult(end))));
  }
  if (throws) {
    // An error that leaves the body goes into the task, for whoever awaits it:
    //   try { body } catch __error { return __task.__fail(__error) }
    std::vector<std::unique_ptr<Expression>> failure;
    failure.push_back(std::make_unique<Literal>(end, "__error", TokenType::IDENTIFIER));
    auto fail = std::make_unique<FuncCall>(end, "__fail", std::vector<std::unique_ptr<TypeExpr>>{},
                                           std::move(failure));
    fail->markFromAsyncSyntax();
    std::vector<std::unique_ptr<Statement>> onError;
    onError.push_back(
        std::make_unique<Return>(end, std::make_unique<DotOp>(end, asyncTaskReference(end),
                                                              TokenType::DOT, std::move(fail))));
    CatchClause clause;
    clause.span = end;
    clause.name = "__error";
    clause.nameSpan = end;
    clause.body = std::make_unique<BlockExpr>(
        end, std::make_unique<Compound>(end, std::move(onError)), nullptr);
    std::vector<CatchClause> clauses;
    clauses.push_back(std::move(clause));
    auto covered = std::make_unique<BlockExpr>(
        span, std::make_unique<Compound>(span, body.takeChildren()), nullptr);
    auto receive =
        std::make_unique<TryExpr>(span, TryMode::CATCH, std::move(covered), std::move(clauses));
    receive->markOnlyReceivesErrors(std::move(declaredErrors));
    body.addChild(std::make_unique<ExpressionStatement>(span, std::move(receive)));
  }
  // let __task = __async.Task<R>()   (`Task<void>` without a result)
  if (!returnsValue) {
    resultType = std::make_unique<TypeExpr>(start, "void", TokenType::VOID_TYPE);
  }
  std::vector<std::unique_ptr<TypeExpr>> typeArgs;
  typeArgs.push_back(std::move(resultType));
  if (throws) {
    typeArgs.push_back(std::move(errorType));
  }
  auto construct =
      std::make_unique<FuncCall>(start, std::string{throws ? ASYNC_THROWING_TASK_CLASS : "Task"},
                                 std::move(typeArgs), std::vector<std::unique_ptr<Expression>>{});
  auto task = std::make_unique<DotOp>(
      start,
      std::make_unique<Literal>(start, std::string{ASYNC_MODULE_ALIAS}, TokenType::IDENTIFIER),
      TokenType::DOT, std::move(construct));
  std::vector<std::unique_ptr<Literal>> names;
  names.push_back(
      std::make_unique<Literal>(start, std::string{ASYNC_TASK_NAME}, TokenType::IDENTIFIER));
  body.insertChild(
      0U, std::make_unique<VarDecl>(start, std::move(names), nullptr, std::move(task), false));
  // __coro_begin(__task): the call returns the task here; the rest runs on a worker thread.
  std::vector<std::unique_ptr<Expression>> args;
  args.push_back(asyncTaskReference(start));
  auto begin = std::make_unique<FuncCall>(
      start, "__coro_begin", std::vector<std::unique_ptr<TypeExpr>>{}, std::move(args));
  begin->markFromAsyncSyntax();
  body.insertChild(1U, std::make_unique<ExpressionStatement>(start, std::move(begin)));
}

auto Parser::parseExport() -> std::unique_ptr<Statement> {
  Token const* exportToken = consume(TokenType::EXPORT);

  if (inClass) {
    error(peek(), "Cannot export class members");
  }

  skipNewlines();

  // `export Name, Other as Alias`: names already in scope.
  if (check(TokenType::IDENTIFIER) && !atFunctionDeclaration() && !atExtensionDeclaration()) {
    return parseReExport(exportToken);
  }
  if (!checkAny<TokenType::FUNC, TokenType::CLASS, TokenType::ENUM, TokenType::TRAIT,
                TokenType::TYPE, TokenType::LET, TokenType::VAR>() &&
      !atFunctionDeclaration() && !atExtensionDeclaration()) {
    error(peek(), "Can only export functions, classes, enums, extensions, traits, type "
                  "aliases, variables, and names already in scope (`export Name`)");
  }

  if (!pendingDecorators.empty() &&
      !(checkAny<TokenType::FUNC, TokenType::CLASS, TokenType::ENUM>() ||
        atFunctionDeclaration())) {
    error(pendingDecorators.front().span,
          "Decorators go before a function, a method, a class or an enum");
  }

  isExported = true;
  std::unique_ptr<Statement> statement = parseStatement(true);
  isExported = false;
  return statement;
}

auto Parser::parseReExport(Token const* exportToken) -> std::unique_ptr<Statement> {
  std::vector<ImportedNameBinding> names;
  llvm::SMRange span = exportToken->span;
  do {
    Token const* nameToken = consume(TokenType::IDENTIFIER, "Expected a name to export");
    ImportedNameBinding binding{
        .name = nameToken->str(), .alias = {}, .nameSpan = nameToken->span, .aliasSpan = {}};
    span = llvm::SMRange{span.Start, nameToken->span.End};
    if (advanceIfMatchAny<TokenType::AS>()) {
      Token const* aliasToken = consume(TokenType::IDENTIFIER, "Expected the exported name");
      binding.alias = aliasToken->lexeme;
      binding.aliasSpan = aliasToken->span;
      span = llvm::SMRange{span.Start, aliasToken->span.End};
    }
    names.push_back(std::move(binding));
  } while (advanceIfMatchAny<TokenType::COMMA>());
  return std::make_unique<ReExport>(span, std::move(names));
}

auto Parser::parseImport() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  bool const selectiveImport = advanceIfMatchAny<TokenType::FROM>();
  if (!selectiveImport) {
    consume(TokenType::IMPORT);
  }

  // `"path.les"`, or a name: a dependency or a stdlib module (the typechecker decides which),
  // or `pkg.export`, an export of a dependency.
  const Token* token = peek();
  std::string target;
  llvm::SMRange nameSpan = token->span;
  if (advanceIfMatchAny<TokenType::STRING>()) {
    target = token->str();
  } else if (advanceIfMatchAny<TokenType::IDENTIFIER>()) {
    target = token->str();
    if (advanceIfMatchAny<TokenType::DOT>()) {
      Token const* exportToken =
          consume(TokenType::IDENTIFIER, "Expected the name of a package export after '.'");
      target += ".";
      target += exportToken->lexeme;
      nameSpan = exportToken->span;
      if (peek()->type == TokenType::DOT) {
        error(peek(), "Imports name a package export with one dot (`import pkg.export`)");
      }
    }
  } else {
    error(token, "Imports must be either strings for files or names of modules");
  }

  // `x` or `x as y`: the local name and where it is written.
  auto parseAlias = [this](std::string& alias, llvm::SMRange& aliasSpan) {
    if (advanceIfMatchAny<TokenType::AS>()) {
      Token const* aliasToken = consume(TokenType::IDENTIFIER);
      alias = aliasToken->lexeme;
      aliasSpan = aliasToken->span;
    }
  };
  bool const isModuleName = token->type == TokenType::IDENTIFIER;
  std::string alias;
  llvm::SMRange aliasSpan;
  bool importAll = true;
  std::vector<ImportedNameBinding> importedNames;
  if (!selectiveImport) {
    // `import pkg.export` binds `export`; `import "dir/m.les"` binds `m`.
    alias = isModuleName ? target.substr(target.rfind('.') + 1) : getBasename(token->str());
    aliasSpan = isModuleName ? nameSpan : llvm::SMRange();
    parseAlias(alias, aliasSpan);
  } else {
    consume(TokenType::IMPORT);
    importAll = advanceIfMatchAny<TokenType::STAR>();
    while (!importAll) {
      Token const* identToken = consume(TokenType::IDENTIFIER);
      ImportedNameBinding binding{.name = identToken->str(),
                                  .alias = identToken->str(),
                                  .nameSpan = identToken->span,
                                  .aliasSpan = identToken->span};
      parseAlias(binding.alias, binding.aliasSpan);
      importedNames.push_back(std::move(binding));
      if (!advanceIfMatchAny<TokenType::COMMA>()) {
        break;
      }
    }
  }

  // The import ends at its last token: the newlines consumed after it may span comment lines,
  // which belong to the next statement (the formatter dropped them).
  auto endLoc = previous()->getEnd();
  consumeNewline();
  return std::make_unique<Import>(llvm::SMRange{loc.Start, endLoc}, target, alias, aliasSpan,
                                  isModuleName, importAll, selectiveImport,
                                  std::move(importedNames));
}

auto Parser::parseTypeAlias() -> std::unique_ptr<Statement> {
  auto loc = isExported ? previous()->span : peek()->span;
  consume(TokenType::TYPE);
  auto* nameTok = consume(TokenType::IDENTIFIER);
  consume(TokenType::EQUAL, "Expected '=' in type alias");
  skipNewlines();
  auto aliasedType = parseType();
  consumeNewlineOrBlockEnd();
  return std::make_unique<TypeAlias>(llvm::SMRange{loc.Start, aliasedType->getEnd()},
                                     nameTok->str(), nameTok->span, std::move(aliasedType),
                                     isExported);
}

auto Parser::parseClass() -> std::unique_ptr<Statement> {
  std::vector<Decorator> decorators = takeDecorators();
  auto loc = peek()->span;
  llvm::SMLoc const declarationStart = loc.Start;
  if (!decorators.empty()) {
    loc.Start = decorators.front().span.Start;
  }
  consume(TokenType::CLASS);

  auto* token = consume(TokenType::IDENTIFIER);
  enclosingTypeName = token->lexeme;
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  std::unique_ptr<TypeExpr> baseType;
  llvm::SMRange baseTypeSpan;
  if (advanceIfMatchAny<TokenType::COLON>()) {
    baseType = parseType();
    baseTypeSpan = baseType->getSpan();
  }
  std::vector<std::string> implTraitNames;
  std::vector<llvm::SMRange> implTraitSpans;
  std::vector<std::vector<std::unique_ptr<TypeExpr>>> implTraitTypeArgs;
  // The formatter moves a long head's `impl` list to a line of its own.
  continueLineBefore<TokenType::IMPL>();
  if (advanceIfMatchAny<TokenType::IMPL>()) {
    while (true) {
      skipNewlines();
      auto* traitName = consume(TokenType::IDENTIFIER);
      std::vector<std::unique_ptr<TypeExpr>> traitArgs;
      if (advanceIfMatchAny<TokenType::LESS>()) {
        while (true) {
          skipNewlines();
          traitArgs.push_back(parseType());
          skipNewlines();
          if (!advanceIfMatchAny<TokenType::COMMA>()) {
            break;
          }
        }
        consumeTypeArgClose("Expected '>' after trait type arguments");
      }
      implTraitNames.push_back(traitName->str());
      implTraitSpans.push_back(traitName->span);
      implTraitTypeArgs.push_back(std::move(traitArgs));
      if (!advanceIfMatchAny<TokenType::COMMA>()) {
        break;
      }
    }
  }
  skipNewlines();
  consume(TokenType::LEFT_BRACE);

  std::vector<std::unique_ptr<VarDecl>> fields;
  std::vector<std::unique_ptr<FuncDecl>> methods;

  inClass = true;
  bool const savedInGenericTypeBody = inGenericTypeBody;
  inGenericTypeBody = !genericParams.empty();
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    try {
      if (checkAny<TokenType::PRIVATE, TokenType::OVERLOAD, TokenType::STATIC, TokenType::LET,
                   TokenType::VAR, TokenType::FUNC, TokenType::ASYNC, TokenType::AT>()) {
        std::vector<Decorator> memberDecorators = parseDecorators();
        bool memberPrivate = false;
        bool inheritanceOverload = false;
        bool memberStatic = false;
        while (check(TokenType::PRIVATE) || check(TokenType::OVERLOAD) ||
               check(TokenType::STATIC)) {
          if (advanceIfMatchAny<TokenType::PRIVATE>()) {
            if (memberPrivate) {
              error(previous(), "Duplicate `private`");
            }
            memberPrivate = true;
          } else if (advanceIfMatchAny<TokenType::STATIC>()) {
            if (memberStatic) {
              error(previous(), "Duplicate `static`");
            }
            memberStatic = true;
          } else {
            if (inheritanceOverload) {
              error(peek(), "Duplicate `overload`");
            }
            consume(TokenType::OVERLOAD);
            inheritanceOverload = true;
          }
        }
        if (inheritanceOverload && memberStatic) {
          error(peek(), "`overload` cannot be used with `static` methods");
        }
        // Members reuse parseVarDecl / parseFunctionDeclaration; they do not inherit `export`
        // from `export class …`.
        bool const savedExported = isExported;
        isExported = false;
        llvm::scope_exit restoreExported([this, savedExported] { isExported = savedExported; });
        if (checkAny<TokenType::LET, TokenType::VAR>()) {
          if (inheritanceOverload) {
            error(peek(), "`overload` is not valid on class fields");
          }
          if (!memberDecorators.empty()) {
            error(memberDecorators.front().span, "A field takes no decorators");
          }
          for (auto& field : parseClassFields(memberPrivate, memberStatic)) {
            fields.push_back(std::move(field));
          }
        } else if (atFunctionDeclaration()) {
          // Never an extern declaration: those are rejected inside a class.
          pendingDecorators = std::move(memberDecorators);
          methods.push_back(llvm::cast<FuncDecl>(
              parseFunctionDeclaration(memberPrivate, inheritanceOverload, memberStatic)));
          for (auto& method : trailingMethods) {
            methods.push_back(std::move(method));
          }
          trailingMethods.clear();
        } else if (!memberDecorators.empty()) {
          error(peek(), "Expected a method after its decorators");
        } else {
          error(peek(), "Expected field or method after `private` / `overload` / `static`");
        }
      } else if (!advanceIfMatchAny<TokenType::NEWLINE>()) {
        error(peek(), "Expected field, method, or newline in class body");
      }
    } catch (const ParserError& err) {
      recoverFromParserError(err);
    }
  }
  inClass = false;
  inGenericTypeBody = savedInGenericTypeBody;

  auto endLoc = consume(TokenType::RIGHT_BRACE)->getEnd();
  std::shared_ptr<const DeclarationAttributes> attributes;
  if (!keepSourceSyntax && !decorators.empty()) {
    DerivedTraits derived;
    attributes = takeBuiltinDecorators(decorators, DecoratorTarget::CLASS, false, &derived);
    if ((derived.eq || derived.display || derived.json) && baseType != nullptr) {
      error(derived.eq        ? derived.eqSpan
            : derived.display ? derived.displaySpan
                              : derived.jsonSpan,
            "`@derive` is for a class without a base class");
    }
    deriveClassMethods(derived, token->str(), genericParams, fields, methods);
    if (derived.json) {
      if (!genericParams.empty()) {
        error(derived.jsonSpan, "`@derive(Json)` is for a class without type parameters");
      } else {
        deriveJsonMethods(derived.jsonSpan, token->str(), fields, methods);
        if (std::ranges::find(implTraitNames, "JsonConvertible") == implTraitNames.end()) {
          implTraitNames.emplace_back("JsonConvertible");
          implTraitSpans.push_back(derived.jsonSpan);
          std::vector<std::unique_ptr<TypeExpr>> args;
          args.push_back(
              std::make_unique<TypeExpr>(derived.jsonSpan, token->str(), TokenType::CUSTOM_TYPE));
          implTraitTypeArgs.push_back(std::move(args));
        }
      }
    }
    if (derived.display && std::ranges::find(implTraitNames, "Display") == implTraitNames.end()) {
      implTraitNames.emplace_back("Display");
      implTraitSpans.push_back(derived.displaySpan);
      implTraitTypeArgs.emplace_back();
    }
    lowerTypeDecorators(std::move(decorators), token->str(), token->span, !genericParams.empty());
    decorators.clear();
  }
  auto declaration = std::make_unique<Class>(
      llvm::SMRange{loc.Start, endLoc}, token->str(), token->span, std::move(genericParams),
      std::move(implTraitNames), std::move(implTraitSpans), std::move(implTraitTypeArgs),
      std::move(baseType), baseTypeSpan, std::move(fields), std::move(methods), isExported);
  declaration->setDecorators(std::move(decorators));
  declaration->setDeclarationStart(declarationStart);
  declaration->setAttributes(std::move(attributes));
  return declaration;
}

auto Parser::parseTraitMethodDeclaration() -> std::unique_ptr<FuncDecl> {
  auto loc = peek()->span;
  bool const methodStatic = advanceIfMatchAny<TokenType::STATIC>();
  consume(TokenType::FUNC);
  if (inClass) {
    error(previous(), "Trait requirements cannot be declared inside a class");
  }
  auto* identifier = consume(TokenType::IDENTIFIER);
  if (check(TokenType::LESS)) {
    error(peek(), "Generic parameters are not allowed on trait requirement methods");
  }
  std::vector<std::unique_ptr<Parameter>> parameters = parseParameterList(false).parameters;
  ThrowsClause throwsClause = parseThrowsClause();
  std::unique_ptr<TypeExpr> returnType = parseReturnTypeOrVoid();
  // Requirement: signature only, or default body `{ ... }`.
  std::unique_ptr<Compound> body;
  llvm::SMLoc funcEndLoc = returnType->getEnd();
  skipNewlines();
  if (check(TokenType::LEFT_BRACE)) {
    body = parseBlock();
    funcEndLoc = body->getEnd();
  }
  auto requirement = std::make_unique<FuncDecl>(
      llvm::SMRange{loc.Start, funcEndLoc}, identifier->str(), identifier->span, llvm::SMRange{},
      std::vector<GenericParamDecl>{}, std::move(returnType), std::move(parameters),
      std::move(body), false, false, false, false, methodStatic);
  requirement->setThrows(std::move(throwsClause));
  return requirement;
}

auto Parser::parseTrait() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::TRAIT);
  auto* nameTok = consume(TokenType::IDENTIFIER);
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  skipNewlines();
  consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<FuncDecl>> requirements;
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    skipNewlines();
    if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
      break;
    }
    try {
      if (!checkAny<TokenType::STATIC, TokenType::FUNC>()) {
        error(peek(), "Expected 'func' or 'static func' in trait body");
      }
      requirements.push_back(parseTraitMethodDeclaration());
    } catch (const ParserError& err) {
      recoverFromParserError(err);
    }
  }
  auto endLoc = consume(TokenType::RIGHT_BRACE)->getEnd();
  return std::make_unique<TraitDecl>(llvm::SMRange{loc.Start, endLoc}, nameTok->str(),
                                     nameTok->span, std::move(genericParams),
                                     std::move(requirements), isExported);
}

auto Parser::parseEnum() -> std::unique_ptr<Statement> {
  std::vector<Decorator> decorators = takeDecorators();
  auto loc = peek()->span;
  llvm::SMLoc const declarationStart = loc.Start;
  if (!decorators.empty()) {
    loc.Start = decorators.front().span.Start;
  }
  consume(TokenType::ENUM);

  auto* token = consume(TokenType::IDENTIFIER);
  enclosingTypeName = token->lexeme;
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  skipNewlines();
  consume(TokenType::LEFT_BRACE);

  std::vector<EnumValueDecl> values;
  std::vector<std::unique_ptr<FuncDecl>> methods;

  inEnum = true;
  bool const savedInGenericTypeBody = inGenericTypeBody;
  inGenericTypeBody = !genericParams.empty();
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    try {
      skipNewlines();
      if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
        break;
      }
      if (check(TokenType::AT)) {
        pendingDecorators = parseDecorators();
        if (!check(TokenType::STATIC) && !check(TokenType::FUNC)) {
          error(peek(), "Expected a method after its decorators");
        }
      }
      if (check(TokenType::STATIC) || check(TokenType::FUNC)) {
        bool const methodStatic = advanceIfMatchAny<TokenType::STATIC>();
        // Never an extern declaration: those are rejected inside an enum.
        methods.push_back(
            llvm::cast<FuncDecl>(parseFunctionDeclaration(false, false, methodStatic)));
        for (auto& method : trailingMethods) {
          methods.push_back(std::move(method));
        }
        trailingMethods.clear();
        continue;
      }
      auto* valueToken = consume(TokenType::IDENTIFIER);
      std::vector<std::unique_ptr<TypeExpr>> payloadTypes;
      llvm::SMLoc valueEnd = valueToken->getEnd();
      if (advanceIfMatchAny<TokenType::LEFT_PAREN>()) {
        parseCommaList(TokenType::RIGHT_PAREN, [&] { payloadTypes.push_back(parseType()); });
        valueEnd = consume(TokenType::RIGHT_PAREN)->getEnd();
      }
      values.push_back(EnumValueDecl{
          .name = valueToken->str(),
          .span = llvm::SMRange{valueToken->getStart(), valueEnd},
          .payloadTypes = std::move(payloadTypes),
      });
      consumeNewlineOrBlockEnd();
    } catch (const ParserError& err) {
      recoverFromParserError(err);
    }
  }
  inEnum = false;
  inGenericTypeBody = savedInGenericTypeBody;

  auto endLoc = consume(TokenType::RIGHT_BRACE)->getEnd();
  std::shared_ptr<const DeclarationAttributes> attributes;
  if (!keepSourceSyntax && !decorators.empty()) {
    attributes = takeBuiltinDecorators(decorators, DecoratorTarget::ENUM, false, nullptr);
    lowerTypeDecorators(std::move(decorators), token->str(), token->span, !genericParams.empty());
    decorators.clear();
  }
  auto declaration = std::make_unique<Enum>(llvm::SMRange{loc.Start, endLoc}, token->str(),
                                            token->span, std::move(genericParams),
                                            std::move(values), std::move(methods), isExported);
  declaration->setDecorators(std::move(decorators));
  declaration->setDeclarationStart(declarationStart);
  declaration->setAttributes(std::move(attributes));
  return declaration;
}

auto Parser::parseExtension() -> std::unique_ptr<Statement> {
  if (!pendingDecorators.empty()) {
    error(pendingDecorators.front().span, "An extension takes no decorators");
  }
  auto loc = advance()->span; // `extension`
  std::unique_ptr<TypeExpr> target = parseType();
  enclosingTypeName = target->getName();
  skipNewlines();
  consume(TokenType::LEFT_BRACE);

  std::vector<std::unique_ptr<FuncDecl>> methods;
  bool const extensionExported = isExported;
  inExtension = true;
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    try {
      if (advanceIfMatchAny<TokenType::NEWLINE>()) {
        continue;
      }
      std::vector<Decorator> memberDecorators = parseDecorators();
      bool memberPrivate = false;
      bool memberStatic = false;
      while (checkAny<TokenType::PRIVATE, TokenType::STATIC>()) {
        bool& flag = check(TokenType::PRIVATE) ? memberPrivate : memberStatic;
        if (flag) {
          error(peek(), fmt::format("Duplicate `{}`", peek()->lexeme));
        }
        advance();
        flag = true;
      }
      if (memberPrivate) {
        error(previous(), "An extension's methods are not `private`: a helper they share is a "
                          "function of the module");
      }
      if (!atFunctionDeclaration()) {
        error(peek(), "Expected a method in an extension");
      }
      // Its methods are exported with the block, not one by one.
      bool const savedExported = isExported;
      isExported = false;
      llvm::scope_exit restoreExported([this, savedExported] { isExported = savedExported; });
      pendingDecorators = std::move(memberDecorators);
      methods.push_back(
          llvm::cast<FuncDecl>(parseFunctionDeclaration(memberPrivate, false, memberStatic)));
      for (auto& method : trailingMethods) {
        methods.push_back(std::move(method));
      }
      trailingMethods.clear();
    } catch (const ParserError& err) {
      recoverFromParserError(err);
    }
  }
  inExtension = false;
  auto endLoc = consume(TokenType::RIGHT_BRACE)->getEnd();
  return std::make_unique<Extension>(llvm::SMRange{loc.Start, endLoc}, std::move(target),
                                     std::move(methods), extensionExported);
}

auto Parser::parseCompound() -> std::unique_ptr<Compound> {
  std::vector<std::unique_ptr<Statement>> statements;
  while (!isAtEnd()) {
    // Remove lingering newlines
    skipNewlines();
    if (isAtEnd()) {
      break;
    }
    try {
      unsigned const entryPointsBefore = entryPointCount;
      std::size_t const parsed = statements.size();
      appendStatement(statements, parseStatement(true));
      if (entryPointCount != entryPointsBefore) {
        noteEntryPoint(statements.size() > parsed ? statements[parsed].get() : nullptr);
      }
    } catch (const ParserError& err) {
      recoverFromParserError(err);
      if (peek()->type == TokenType::RIGHT_BRACE) {
        advance();
      }
    }
    // What a decorated declaration adds after itself (see lowerDecoratedFunction).
    for (auto& trailing : trailingStatements) {
      statements.push_back(std::move(trailing));
    }
    trailingStatements.clear();
  }
  if (entryPointCall != nullptr && !testMode) {
    // After all top-level code: the `@main` function runs once the program's modules are set up.
    // `lesma test` runs the tests instead.
    statements.push_back(std::move(entryPointCall));
  }
  if (testMode) {
    // `lesma test`: the tests the top-level code registered run once it is done, through the
    // `test` module, under a name of its own.
    llvm::SMRange const at = peek()->span;
    statements.push_back(std::make_unique<ExpressionStatement>(
        at, std::make_unique<DotOp>(
                at, identifier(at, std::string{TEST_MODULE_ALIAS}), TokenType::DOT,
                std::make_unique<FuncCall>(at, "__run", std::vector<std::unique_ptr<TypeExpr>>{},
                                           std::vector<std::unique_ptr<Expression>>{}))));
    statements.insert(statements.begin(),
                      std::make_unique<Import>(at, "test", std::string{TEST_MODULE_ALIAS},
                                               llvm::SMRange(), true, true, false,
                                               std::vector<ImportedNameBinding>{}));
  }
  if (usesJsonDerive) {
    // `@derive(Json)` writes code that uses the `json` module under a name of its own, and
    // `impl JsonConvertible` (a trait is named as it is declared).
    llvm::SMRange const at{statements.front()->getStart(), statements.front()->getStart()};
    statements.insert(statements.begin(),
                      std::make_unique<Import>(at, "json", std::string{JSON_MODULE_ALIAS},
                                               llvm::SMRange(), true, true, false,
                                               std::vector<ImportedNameBinding>{}));
    // Unless the unit imports the trait itself (then that import is the one used).
    bool const importsTrait = std::ranges::any_of(statements, [](const auto& statement) {
      const auto* import = llvm::dyn_cast_if_present<Import>(statement.get());
      return import != nullptr && import->getTarget() == "json" &&
             std::ranges::any_of(import->getImportedNames(), [](const ImportedNameBinding& name) {
               return name.alias == "JsonConvertible";
             });
    });
    if (!importsTrait) {
      std::vector<ImportedNameBinding> trait;
      trait.push_back(ImportedNameBinding{.name = "JsonConvertible",
                                          .alias = "JsonConvertible",
                                          .nameSpan = at,
                                          .aliasSpan = at});
      statements.insert(statements.begin(),
                        std::make_unique<Import>(at, "json", "", llvm::SMRange(), true, false, true,
                                                 std::move(trait)));
    }
  }
  if (usesAsync) {
    // Async functions start threads through the `thread` module, under a name of its own.
    llvm::SMRange const at{statements.front()->getStart(), statements.front()->getStart()};
    statements.insert(statements.begin(),
                      std::make_unique<Import>(at, "thread", std::string{ASYNC_MODULE_ALIAS},
                                               llvm::SMRange(), true, true, false,
                                               std::vector<ImportedNameBinding>{}));
  }
  if (statements.empty()) {
    return std::make_unique<Compound>(peek()->span, std::move(statements));
  }
  return std::make_unique<Compound>(llvm::SMRange{statements.front()->getStart(), peek()->getEnd()},
                                    std::move(statements));
}

auto Parser::parse() -> void { tree = parseCompound(); }
