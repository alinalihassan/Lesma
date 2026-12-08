#pragma once

#include <memory>
#include <ostream>
#include <string>
#include <string_view>

#include "llvm/Support/SourceMgr.h"
#include <llvm/Support/SMLoc.h>

#include "liblesma/Token/TokenType.h"

namespace lesma {
struct Token {
  std::string_view lexeme;
  llvm::SMRange span;
  TokenType type = TokenType::NULL_TOKEN;

  Token() = default;
  Token(TokenType type, std::string_view lexeme, llvm::SMRange span) noexcept
      : lexeme(lexeme), span(span), type(type) {}

  [[nodiscard]] auto getStart() const noexcept -> llvm::SMLoc { return span.Start; }
  [[nodiscard]] auto getEnd() const noexcept -> llvm::SMLoc { return span.End; }
  [[nodiscard]] auto str() const -> std::string { return std::string(lexeme); }

  static auto getIdentifierType(std::string_view identifier, TokenType lastTokType) noexcept
      -> TokenType;
  static auto getIdentifierType(const std::string& identifier, const Token* lastTok) noexcept
      -> TokenType {
    return getIdentifierType(std::string_view(identifier),
                             lastTok != nullptr ? lastTok->type : TokenType::NULL_TOKEN);
  }
  [[nodiscard]] auto dump(const std::shared_ptr<llvm::SourceMgr>& srcMgr) const -> std::string;

  auto operator==(const Token& rhs) const noexcept -> bool {
    return (type == rhs.type) && (lexeme == rhs.lexeme) &&
           (span.Start.getPointer() == rhs.span.Start.getPointer()) &&
           (span.End.getPointer() == rhs.span.End.getPointer());
  }
  auto operator!=(const Token& rhs) const noexcept -> bool { return !operator==(rhs); }

  friend auto operator<<(std::ostream& os, const Token& tok) -> std::ostream& {
    os << "Token{lexeme=\"" << tok.lexeme << "\", type=" << static_cast<unsigned int>(tok.type)
       << "}";
    return os;
  }
};
} // namespace lesma
