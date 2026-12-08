#pragma once

#include <cstdint>
#include <string>

namespace lesma {

enum class InlineHint : std::uint8_t { NONE, ALWAYS, NEVER };

/** What the built-in decorators say about a function, method, class or enum (`@deprecated`,
 *  `@mustUse`, `@inline`, `@noinline`; see Parser::takeBuiltinDecorators). */
struct DeclarationAttributes {
  bool deprecated = false;
  /** `@deprecated("use x instead")`: what to do instead; may be empty. */
  std::string deprecationMessage;
  bool mustUse = false;
  /** `@mustUse("...")`: why the result matters; may be empty. */
  std::string mustUseMessage;
  InlineHint inlineHint = InlineHint::NONE;
};

} // namespace lesma
