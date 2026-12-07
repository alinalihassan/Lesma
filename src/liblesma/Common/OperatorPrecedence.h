#pragma once

#include <cstdint>
#include <optional>

#include "liblesma/Token/TokenType.h"

namespace lesma {

/** How tightly an expression binds, loosest first. The parser parses one level per value
 *  (`Parser::parseInfix`), and the formatter parenthesizes an operand that binds looser than its
 *  position needs, so the two cannot disagree. */
enum class Precedence : std::uint8_t {
  Lowest, // a lambda with an expression body and `match`: they extend as far right as they can
  Or,
  And,
  Not,        // prefix `not`: `not a == b` is `not (a == b)`
  Comparison, // `==`, `<`, `is`, ...: left-associative, `a < b < c` is `(a < b) < c`
  Coalesce,   // `??`: right-associative
  BitwiseOr,
  BitwiseXor,
  BitwiseAnd,
  Shift,
  Additive,
  Multiplicative,
  Power,   // `**`: left-associative, and its operands are casts (`a ** b as T` is `a ** (b as T)`)
  Cast,    // postfix `as T`
  Prefix,  // `-x`, `*p`, `&x`, `!x`, `~x`, `await t`: tighter than `as` and `**` (`-a ** b` is
           // `(-a) ** b`)
  Postfix, // `a.b`, `f(x)`, `a[i]`
  Primary,
};

/** The next tighter level. */
[[nodiscard]] constexpr auto tighterPrecedence(Precedence level) -> Precedence {
  return level == Precedence::Primary ? level
                                      : static_cast<Precedence>(static_cast<int>(level) + 1);
}

/** The level of an infix operator (`is` / `is not` included), or none for another token. */
[[nodiscard]] constexpr auto infixPrecedence(TokenType op) -> std::optional<Precedence> {
  switch (op) {
  case TokenType::OR:
    return Precedence::Or;
  case TokenType::AND:
    return Precedence::And;
  case TokenType::EQUAL_EQUAL:
  case TokenType::BANG_EQUAL:
  case TokenType::LESS:
  case TokenType::LESS_EQUAL:
  case TokenType::GREATER:
  case TokenType::GREATER_EQUAL:
  case TokenType::IS:
  case TokenType::IS_NOT:
    return Precedence::Comparison;
  case TokenType::NULL_COALESCE:
    return Precedence::Coalesce;
  case TokenType::PIPE:
    return Precedence::BitwiseOr;
  case TokenType::XOR:
    return Precedence::BitwiseXor;
  case TokenType::AMPERSAND:
    return Precedence::BitwiseAnd;
  case TokenType::SHIFT_LEFT:
  case TokenType::SHIFT_RIGHT:
    return Precedence::Shift;
  case TokenType::PLUS:
  case TokenType::MINUS:
    return Precedence::Additive;
  case TokenType::STAR:
  case TokenType::SLASH:
  case TokenType::MOD:
    return Precedence::Multiplicative;
  case TokenType::POWER:
    return Precedence::Power;
  default:
    return std::nullopt;
  }
}

/** `a ?? b ?? c` is `a ?? (b ?? c)`; every other infix level is left-associative. */
[[nodiscard]] constexpr auto isRightAssociative(Precedence level) -> bool {
  return level == Precedence::Coalesce;
}

/** A type (after `as` or `is`) followed by \p op takes it as part of the type: `|` makes a union
 *  and `<` starts type arguments, so `(x as T) | y` keeps its parentheses. */
[[nodiscard]] constexpr auto continuesType(TokenType op) -> bool {
  return op == TokenType::PIPE || op == TokenType::LESS;
}

} // namespace lesma
