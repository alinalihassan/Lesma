#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>

#include "liblesma/Token/TokenType.h"

namespace lesma::OperatorUtils {

inline constexpr std::string_view SUBSCRIPT_GET_NAME = "__operator_subscript";
inline constexpr std::string_view SUBSCRIPT_SET_NAME = "__operator_subscript_set";

/** Methods lowered on list-like `__buffer<T>` receivers (codegen + LSP). */
inline constexpr std::array<std::string_view, 7U> BUILTIN_LIST_METHOD_NAMES{
    "len", "clear", "push", "pop", "copy", SUBSCRIPT_GET_NAME, SUBSCRIPT_SET_NAME};

[[nodiscard]] constexpr auto isBuiltinListMethodName(std::string_view methodName) noexcept -> bool {
  return std::ranges::find(BUILTIN_LIST_METHOD_NAMES, methodName) !=
         BUILTIN_LIST_METHOD_NAMES.end();
}

/** An overloadable operator: its token, the name of the method that implements it and how
 *  it is spelled in source. */
struct OperatorName {
  TokenType token;
  std::string_view mangled;
  std::string_view spelling;
};

inline constexpr std::array<OperatorName, 17U> BINARY_OPERATORS{{
    {TokenType::PLUS, "__operator_plus", "operator +"},
    {TokenType::MINUS, "__operator_minus", "operator -"},
    {TokenType::STAR, "__operator_multiply", "operator *"},
    {TokenType::SLASH, "__operator_divide", "operator /"},
    {TokenType::MOD, "__operator_modulo", "operator %"},
    {TokenType::POWER, "__operator_power", "operator **"},
    {TokenType::AMPERSAND, "__operator_bitwise_and", "operator &"},
    {TokenType::PIPE, "__operator_bitwise_or", "operator |"},
    {TokenType::XOR, "__operator_bitwise_xor", "operator ^"},
    {TokenType::SHIFT_LEFT, "__operator_shift_left", "operator <<"},
    {TokenType::SHIFT_RIGHT, "__operator_shift_right", "operator >>"},
    {TokenType::EQUAL_EQUAL, "__operator_equal", "operator =="},
    {TokenType::BANG_EQUAL, "__operator_not_equal", "operator !="},
    {TokenType::GREATER, "__operator_greater", "operator >"},
    {TokenType::GREATER_EQUAL, "__operator_greater_equal", "operator >="},
    {TokenType::LESS, "__operator_less", "operator <"},
    {TokenType::LESS_EQUAL, "__operator_less_equal", "operator <="},
}};

inline constexpr std::array<OperatorName, 4U> UNARY_OPERATORS{{
    {TokenType::MINUS, "__operator_minus", "operator -"},
    {TokenType::BANG, "__operator_not", "operator not"},
    {TokenType::NOT, "__operator_not", "operator not"},
    {TokenType::TILDE, "__operator_bitwise_not", "operator ~"},
}};

template <size_t N>
[[nodiscard]] constexpr auto findOperator(const std::array<OperatorName, N>& table, TokenType op)
    -> std::optional<std::string_view> {
  auto it = std::ranges::find(table, op, &OperatorName::token);
  return it != table.end() ? std::optional(it->mangled) : std::nullopt;
}

template <size_t N>
[[nodiscard]] constexpr auto findSpelling(const std::array<OperatorName, N>& table,
                                          std::string_view mangled)
    -> std::optional<std::string_view> {
  auto it = std::ranges::find(table, mangled, &OperatorName::mangled);
  return it != table.end() ? std::optional(it->spelling) : std::nullopt;
}

inline auto getBinaryOperatorName(TokenType op) -> std::optional<std::string_view> {
  return findOperator(BINARY_OPERATORS, op);
}

inline auto getUnaryOperatorName(TokenType op) -> std::optional<std::string_view> {
  return findOperator(UNARY_OPERATORS, op);
}

inline auto isOverloadableBinaryOperator(TokenType op) -> bool {
  return getBinaryOperatorName(op).has_value();
}

inline auto isOverloadableUnaryOperator(TokenType op) -> bool {
  return getUnaryOperatorName(op).has_value();
}

inline auto isOverloadableDeclarationToken(TokenType op) -> bool {
  return isOverloadableBinaryOperator(op) || isOverloadableUnaryOperator(op);
}

/** Source spelling for a mangled operator method name (for LSP / docs). */
[[nodiscard]] inline auto surfaceSpellingForMangledOperator(std::string_view mangled)
    -> std::optional<std::string_view> {
  if (mangled == SUBSCRIPT_GET_NAME) {
    return "operator []";
  }
  if (mangled == SUBSCRIPT_SET_NAME) {
    return "operator []=";
  }
  if (auto spelling = findSpelling(BINARY_OPERATORS, mangled)) {
    return spelling;
  }
  return findSpelling(UNARY_OPERATORS, mangled);
}

} // namespace lesma::OperatorUtils
