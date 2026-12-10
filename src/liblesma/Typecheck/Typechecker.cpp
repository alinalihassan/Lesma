#include "Typechecker.h"

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SaveAndRestore.h"

#include "fmt/format.h"
#include "nameof.hpp"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/TokenType.h"
#include "liblesma/Typecheck/DefiniteAssignment.h"

namespace lesma {

auto Typechecker::isControlFlowTerminator(const Statement* stmt) -> bool {
  return llvm::isa_and_present<Return, Break, Continue, Throw>(stmt);
}

auto Typechecker::expressionFallsThrough(const Expression* expr) -> bool {
  if (expr == nullptr) {
    return true;
  }
  if (expressionCallsStdlibBaseLesExit(const_cast<Expression*>(expr))) {
    return false;
  }
  if (auto const* blockExpr = llvm::dyn_cast<BlockExpr>(expr)) {
    return (blockExpr->getBody() == nullptr ||
            pathLeadsToEndWithoutReturn(blockExpr->getBody()->getChildren(), 0)) &&
           expressionFallsThrough(blockExpr->getTailExpr());
  }
  if (auto const* matchExpr = llvm::dyn_cast<MatchExpr>(expr)) {
    return llvm::any_of(matchExpr->getArms(), [this](const MatchArm& arm) {
      return expressionFallsThrough(arm.body.get());
    });
  }
  if (auto const* tryExpr = llvm::dyn_cast<TryExpr>(expr)) {
    return expressionFallsThrough(tryExpr->getOperand()) ||
           llvm::any_of(tryExpr->getClauses(), [this](const CatchClause& clause) {
             return expressionFallsThrough(clause.body.get());
           });
  }
  return true;
}

auto Typechecker::pathLeadsToEndWithoutReturn(const std::vector<Statement*>& statements,
                                              size_t index) -> bool {
  if (index >= statements.size()) {
    return true; // fell off the end
  }
  Statement* s = statements[index];
  if (isControlFlowTerminator(s)) {
    // This path returns, or leaves the enclosing loop body (a match arm's `break`). Loops are not
    // walked into, so a `break` here never belongs to a loop inside these statements.
    return false;
  }
  if (auto* exprStmt = llvm::dyn_cast_if_present<ExpressionStatement>(s);
      exprStmt != nullptr && !expressionFallsThrough(exprStmt->getExpression())) {
    return false; // noreturn (stdlib extern exit in base.les)
  }
  if (auto* comp = llvm::dyn_cast_if_present<Compound>(s);
      comp != nullptr && !pathLeadsToEndWithoutReturn(comp->getChildren(), 0)) {
    return false; // the inner block always returns
  }
  if (auto* ifStmt = llvm::dyn_cast_if_present<If>(s)) {
    // Any branch that falls through continues with the following statements. Without an
    // else-branch, skipping the whole if also falls through.
    const std::vector<Compound*> blocks = ifStmt->getBlocks();
    if (blocks.size() != 1U && llvm::none_of(blocks, [this](Compound* block) {
          return pathLeadsToEndWithoutReturn(block->getChildren(), 0);
        })) {
      return false; // all branches return
    }
  }
  // Anything else (a loop may run zero times) falls through to the next statement.
  return pathLeadsToEndWithoutReturn(statements, index + 1);
}

auto Typechecker::bindingForbidsContentMutation(const Value* sym) -> bool {
  // A `let` list is immutable all the way down. A parameter cannot be rebound, but the caller's
  // list (like the caller's object, whose fields a parameter may already set) can be changed.
  return sym != nullptr && !sym->getMutability() &&
         sym->getDeclarationKind() != ValueDeclarationKind::PARAMETER;
}

auto Typechecker::blockAlwaysReturns(const Compound* body) -> bool {
  return !pathLeadsToEndWithoutReturn(body->getChildren(), 0);
}

auto Typechecker::visitExprWithExpectedType(const Expression* node, Type* expected) -> ExprResult {
  // `let r: float = 2`: a number literal takes the floating-point type it is used as.
  if (const Literal* number = numericLiteralOf(node)) {
    number->setFloatLiteralType(floatTypeForNumericLiteral(expected));
    // `return 0` for a `uint8`, `let level: uint8? = 3`: an integer literal takes the integer
    // type it is used as (checked to fit below).
    number->setIntegerLiteralType(number->getFloatLiteralType() == nullptr
                                      ? sizedIntegerTypeForLiteral(number, expected)
                                      : nullptr);
  }
  typeConstantIntegerExpression(node, expected);
  expectedTypes.push_back(expected);
  ExprResult evaluated;
  {
    // Popped when the check throws too: overload resolution tries an argument against several
    // parameter types, and a type left behind became what the next `match` was expected to give.
    llvm::scope_exit const popExpected([this] { expectedTypes.pop_back(); });
    evaluated = evalExpr(node);
  }
  checkIntegerLiteralFits(node, expected);
  if (evaluated.valid()) {
    warnIfLossyConversion(node->getSpan(), evaluated.type, expected);
  }
  return evaluated;
}

auto Typechecker::constantIntegerValue(const Expression* node) -> std::optional<ConstantInteger> {
  // Far beyond any integer type, and far below what the arithmetic here can overflow.
  constexpr ConstantInteger LIMIT = static_cast<ConstantInteger>(1) << 100U;
  std::optional<ConstantInteger> value;
  if (const auto* literal = llvm::dyn_cast_if_present<Literal>(node)) {
    std::optional<unsigned long long> const bits =
        literal->getType() == TokenType::INTEGER ? parseLesmaIntegerLiteralBits(literal->getValue())
                                                 : std::nullopt;
    value = bits.has_value() ? std::optional(static_cast<ConstantInteger>(*bits)) : std::nullopt;
  } else if (const auto* unary = llvm::dyn_cast_if_present<UnaryOp>(node)) {
    std::optional<ConstantInteger> const operand =
        unary->getOperator() == TokenType::MINUS ? constantIntegerValue(unary->getExpression())
                                                 : std::nullopt;
    value = operand.has_value() ? std::optional(-*operand) : std::nullopt;
  } else if (const auto* binary = llvm::dyn_cast_if_present<BinaryOp>(node)) {
    std::optional<ConstantInteger> const left = constantIntegerValue(binary->getLeft());
    std::optional<ConstantInteger> const right =
        left.has_value() ? constantIntegerValue(binary->getRight()) : std::nullopt;
    if (!right.has_value()) {
      return std::nullopt;
    }
    ConstantInteger const a = *left;
    ConstantInteger const b = *right;
    // Bitwise operators and shifts only on values every integer type reads the same way.
    bool const bitwise = a >= 0 && b >= 0;
    bool const shift = bitwise && b < 64;
    switch (binary->getOperator()) {
    case TokenType::PLUS:
      value = a + b;
      break;
    case TokenType::MINUS:
      value = a - b;
      break;
    case TokenType::STAR:
      value = a * b;
      break;
    case TokenType::SLASH:
      value = b != 0 ? std::optional(a / b) : std::nullopt;
      break;
    case TokenType::MOD:
      value = b != 0 ? std::optional(a % b) : std::nullopt;
      break;
    case TokenType::AMPERSAND:
      value = bitwise ? std::optional(a & b) : std::nullopt;
      break;
    case TokenType::PIPE:
      value = bitwise ? std::optional(a | b) : std::nullopt;
      break;
    case TokenType::XOR:
      value = bitwise ? std::optional(a ^ b) : std::nullopt;
      break;
    case TokenType::SHIFT_LEFT:
      value = shift ? std::optional(a << static_cast<unsigned>(b)) : std::nullopt;
      break;
    case TokenType::SHIFT_RIGHT:
      value = shift ? std::optional(a >> static_cast<unsigned>(b)) : std::nullopt;
      break;
    default:
      break;
    }
  }
  return value.has_value() && *value < LIMIT && *value > -LIMIT ? value : std::nullopt;
}

auto Typechecker::constantIntegerFits(ConstantInteger value, const Type* integer) -> bool {
  unsigned const width = integer->getIntWidth();
  if (width == 0U || width > 64U) {
    return false;
  }
  if (!integer->isSigned()) {
    return value >= 0 && value < (static_cast<ConstantInteger>(1) << width);
  }
  ConstantInteger const limit = static_cast<ConstantInteger>(1) << (width - 1U);
  return value >= -limit && value < limit;
}

auto Typechecker::isConstantIntegerExpression(const Expression* node) -> bool {
  // A literal alone (negated or not) has rules of its own (checkIntegerLiteralFits).
  return numericLiteralOf(node) == nullptr && llvm::isa_and_present<BinaryOp, UnaryOp>(node) &&
         constantIntegerValue(node).has_value();
}

auto Typechecker::typeConstantIntegerExpression(const Expression* node, Type* expected) -> void {
  if (numericLiteralOf(node) != nullptr || !llvm::isa_and_present<BinaryOp, UnaryOp>(node)) {
    return;
  }
  // `let mask: uint32 = 1 << 31`, `f(250 + 5)` for a `uint8`, `let half: uint8 = 300 / 2`: an
  // expression of integer literals only, used as a sized integer, is that type's constant with
  // the expression's value. Its own arithmetic is not done in that type, where a step might not
  // fit although the value does. Anywhere else it is `int` arithmetic, as written.
  node->setConstantInteger(nullptr, 0);
  Type* integer =
      floatTypeForNumericLiteral(expected) == nullptr ? integerTypeForLiteral(expected) : nullptr;
  if (integer == nullptr || !integer->is(BaseType::TY_INT) ||
      integer->isEqual(types.integer(64, true))) {
    return;
  }
  std::optional<ConstantInteger> const value = constantIntegerValue(node);
  if (!value.has_value()) {
    return;
  }
  if (!constantIntegerFits(*value, integer)) {
    // `let b: uint8 = 200 + 100` says what does not fit, as `let b: uint8 = 300` does.
    constexpr ConstantInteger PRINTABLE = static_cast<ConstantInteger>(1) << 63U;
    if (*value >= PRINTABLE || *value < -PRINTABLE) {
      throw TypeCheckError(node->getSpan(), "Integer constant does not fit in {}",
                           integer->toString());
    }
    throw TypeCheckError(node->getSpan(), "Integer constant {} does not fit in {}",
                         static_cast<long long>(*value), integer->toString());
  }
  node->setConstantInteger(integer, static_cast<unsigned long long>(*value));
}

auto Typechecker::checkIntegerLiteralFits(const Expression* node, Type* expected) -> void {
  // `let b: uint8 = 300` would silently keep the low bits (`let b: uint8? = 300` too).
  expected = integerTypeForLiteral(expected);
  if (expected == nullptr || !expected->is(BaseType::TY_INT)) {
    return;
  }
  bool negated = false;
  const auto* literal = llvm::dyn_cast_if_present<Literal>(node);
  if (const auto* unary = llvm::dyn_cast_if_present<UnaryOp>(node);
      unary != nullptr && unary->getOperator() == TokenType::MINUS) {
    literal = llvm::dyn_cast_if_present<Literal>(unary->getExpression());
    negated = true;
  }
  if (literal == nullptr || literal->getType() != TokenType::INTEGER) {
    return;
  }
  std::optional<unsigned long long> const bits = parseLesmaIntegerLiteralBits(literal->getValue());
  unsigned const width = expected->getIntWidth();
  if (!bits.has_value() || width == 0U || width > 64U) {
    return;
  }
  bool const isSigned = expected->isSigned();
  unsigned long long const value = *bits;
  bool fits = true;
  if (!isSigned) {
    unsigned long long const max = width == 64U ? ~0ULL : (1ULL << width) - 1ULL;
    fits = (!negated || value == 0ULL) && value <= max;
  } else if (width < 64U) {
    unsigned long long const limit = 1ULL << (width - 1U); // |min|; max is one less
    fits = negated ? value <= limit : value < limit;
  }
  if (!fits) {
    throw TypeCheckError(node->getSpan(), "Integer literal {}{} does not fit in {}",
                         negated ? "-" : "", literal->getValue(), expected->toString());
  }
}

auto Typechecker::currentExpectedType() const -> Type* {
  return expectedTypes.empty() ? nullptr : expectedTypes.back();
}

auto Typechecker::currentFunctionRootScope() const -> SymbolTable* {
  return functionScopeStack.empty() ? nullptr : functionScopeStack.back();
}

auto Typechecker::getOrCreateLambdaCaptureShadow(Value* lambda, Value* outerSym,
                                                 const std::string& name, llvm::SMRange span)
    -> Value* {
  if (lambda == nullptr || lambda->getBodyScope() == nullptr) {
    throw TypeCheckError(span, "Internal error: lambda capture outside lambda");
  }
  SymbolTable* body = lambda->getBodyScope();
  if (Value* shallow = body->lookupShallow(name); shallow != nullptr) {
    if (shallow->getClosureSlotOuter() != nullptr) {
      return shallow;
    }
    throw TypeCheckError(span, "Lambda capture '{}' conflicts with a parameter or local", name);
  }
  lambda->pushClosureCaptureOuterIfNew(outerSym);
  outerSym->getCaptureOrigin()->setCapturedByLambda(true);
  auto shadow = newStorageSymbol(name, outerSym->getType(), ValueDeclarationKind::VARIABLE, span);
  shadow->setClosureSlotOuter(outerSym);
  shadow->setMutable(outerSym->getMutability());
  Value* raw = shadow.get();
  body->insertSymbol(std::move(shadow));
  return raw;
}

auto Typechecker::lambdaCaptureShadowFor(Value* sym, const std::string& name, llvm::SMRange span)
    -> Value* {
  // A variable, loop variable or parameter of an enclosing function (not a module global) used
  // inside a lambda is captured: the lambda reads it through a shadow slot filled from its
  // environment.
  if (sym == nullptr || currentFunction == nullptr ||
      !currentFunction->getName().starts_with("__lambda_") ||
      (sym->getDeclarationKind() != ValueDeclarationKind::VARIABLE &&
       sym->getDeclarationKind() != ValueDeclarationKind::PARAMETER && !sym->isLoopVariable())) {
    return nullptr;
  }
  SymbolTable* foundScope = scope;
  while (foundScope != nullptr && !foundScope->containsSymbol(sym)) {
    foundScope = foundScope->getParent();
  }
  if (foundScope == nullptr || foundScope->getParent() == nullptr) {
    return nullptr;
  }
  for (SymbolTable* s = foundScope; s != nullptr; s = s->getParent()) {
    if (s == currentFunctionRootScope()) {
      return nullptr; // declared inside this lambda
    }
  }
  // Every lambda between the declaration and here captures it, the outermost from the variable
  // and each inner one from the lambda around it: an inner lambda's environment is built inside
  // the outer lambda, where only the outer one's copy exists.
  Value* captured = sym;
  for (Value* lambda : lambdaStack) {
    bool declaredOutside = false;
    for (SymbolTable* s = lambda->getBodyScope()->getParent(); s != nullptr && !declaredOutside;
         s = s->getParent()) {
      declaredOutside = s == foundScope;
    }
    if (declaredOutside) {
      captured = getOrCreateLambdaCaptureShadow(lambda, captured, name, span);
    }
  }
  return captured == sym ? getOrCreateLambdaCaptureShadow(currentFunction, sym, name, span)
                         : captured;
}

auto Typechecker::checkLambdaSelfReferenceUse(const Value* sym, const std::string& name,
                                              llvm::SMRange span) -> void {
  if (sym == nullptr || !sym->isLambdaSelfReference()) {
    return;
  }
  if (sym->getMutability()) {
    // As in Swift and Kotlin: the `var` has no value yet, and once it has, it may be another.
    throw TypeCheckError(span,
                         "Variable '{}' is used in its own initial value: declare it with `let` "
                         "for a lambda that calls itself",
                         name);
  }
  if (sym->getType() == nullptr || sym->getType()->getReturnType() == nullptr) {
    throw TypeCheckError(span, "Lambda '{}' uses itself, so it needs a declared return type", name);
  }
}

auto Typechecker::cacheType(std::unique_ptr<Type> type) -> Type* {
  typeCache.push_back(std::move(type));
  return typeCache.back().get();
}

auto Typechecker::typeWithoutEquality(Type* type, std::vector<Type*>& visiting) const -> Type* {
  if (type == nullptr) {
    return nullptr;
  }
  if (type->isOneOf({BaseType::TY_FUNCTION, BaseType::TY_ANY})) {
    return type;
  }
  // A recursive type (`JsonValue`, a union holding `list<JsonValue>`) is checked once.
  if (llvm::is_contained(visiting, type)) {
    return nullptr;
  }
  std::vector<Type*> parts;
  if (Type* element = getStdListElementType(type); element != nullptr) {
    parts.push_back(element);
  } else if (Type* key = stdDictTypeArg(type, "K"); key != nullptr) {
    parts = {key, stdDictTypeArg(type, "V")};
  } else if (type->is(BaseType::TY_TUPLE)) {
    for (Field* field : type->getFields()) {
      parts.push_back(field->type);
    }
  } else if (type->is(BaseType::TY_UNION)) {
    parts = type->getUnionMembers();
  }
  visiting.push_back(type);
  Type* found = nullptr;
  for (Type* part : parts) {
    if ((found = typeWithoutEquality(part, visiting)) != nullptr) {
      break;
    }
  }
  visiting.pop_back();
  return found;
}

auto Typechecker::typecheckTupleComparison(TokenType op, Type* leftTy, Type* rightTy,
                                           llvm::SMRange span) -> Type* {
  // Tuples are equal when their elements are, pairwise, as `==` compares each (Python, Swift,
  // Rust). They have no ordering.
  if (op != TokenType::EQUAL_EQUAL && op != TokenType::BANG_EQUAL) {
    throw TypeCheckError(span, "Tuples can only be compared with == and !=, got {} and {}",
                         leftTy->toString(), rightTy->toString());
  }
  if (!leftTy->is(BaseType::TY_TUPLE) || !rightTy->is(BaseType::TY_TUPLE)) {
    throw TypeCheckError(span, "Cannot compare {} with {}", leftTy->toString(),
                         rightTy->toString());
  }
  std::vector<Field*> const leftFields = leftTy->getFields();
  std::vector<Field*> const rightFields = rightTy->getFields();
  if (leftFields.size() != rightFields.size()) {
    throw TypeCheckError(span, "Cannot compare tuples of different sizes: {} and {}",
                         leftTy->toString(), rightTy->toString());
  }
  for (size_t i = 0; i < leftFields.size(); ++i) {
    try {
      typecheckBinaryOpResult(op, leftFields[i]->type, rightFields[i]->type, span);
    } catch (const TypeCheckError&) {
      throw TypeCheckError(span, "Cannot compare {} with {}: elements {} and {} at index {} differ",
                           leftTy->toString(), rightTy->toString(), leftFields[i]->type->toString(),
                           rightFields[i]->type->toString(), i);
    }
  }
  return types.primitive(BaseType::TY_BOOL);
}

auto Typechecker::adaptIntegerLiteralOperand(TokenType op, const Expression* leftNode,
                                             ExprResult& left, const Expression* rightNode,
                                             ExprResult& right) -> void {
  // A shift's count is an integer of its own, whatever is shifted.
  if (op == TokenType::SHIFT_LEFT || op == TokenType::SHIFT_RIGHT || op == TokenType::AND ||
      op == TokenType::OR || op == TokenType::NULL_COALESCE) {
    return;
  }
  // `b + 1`, `b == 0`, `255 - b`, `b & (1 << 4) - 1` with `b: uint8`: the literal or constant
  // expression is a `uint8` too (and must fit), so the result stays one. Two of them are typed
  // by what the whole expression is used as (typeConstantIntegerExpression).
  auto adapt = [&](const Expression* constantNode, ExprResult& constant,
                   const Expression* otherNode, const ExprResult& other) {
    // Beside another constant only a literal adapts (`0x8000000000000000 >> 63 != 1`, whose
    // left side is a `uint64`).
    bool const literal = isIntegerLiteral(constantNode);
    bool const otherIsConstant = isConstantIntegerExpression(otherNode);
    if (!(literal || (isConstantIntegerExpression(constantNode) && !otherIsConstant)) ||
        numericLiteralOf(otherNode) != nullptr || !other.valid() ||
        !other.type->is(BaseType::TY_INT)) {
      return;
    }
    constant = visitExprWithExpectedType(constantNode, other.type);
  };
  adapt(rightNode, right, leftNode, left);
  adapt(leftNode, left, rightNode, right);
}

auto Typechecker::rejectMixedIntegerOperands(TokenType op, Type* leftTy, Type* rightTy,
                                             llvm::SMRange span) -> void {
  if (!leftTy->is(BaseType::TY_INT) || !rightTy->is(BaseType::TY_INT) || leftTy->isEqual(rightTy) ||
      TypeUtils::isLosslessNumericWidening(leftTy, rightTy) ||
      TypeUtils::isLosslessNumericWidening(rightTy, leftTy)) {
    return;
  }
  // `int` and `uint64`, `int8` and `uint8`: neither type holds every value of the other, so
  // whichever one the operation ran in would misread some operands (`1 > -1` was false).
  throw TypeCheckError(span,
                       "Operator {} cannot mix {} and {}: neither type holds every value of the "
                       "other. Convert one operand with `as`",
                       NAMEOF_ENUM(op), leftTy->toString(), rightTy->toString());
}

auto Typechecker::typecheckBinaryOpResult(TokenType op, Type* leftTy, Type* rightTy,
                                          llvm::SMRange span, Value** outOverload,
                                          bool* outNegateOverload) -> Type* {
  bool hasGeneric = leftTy->is(BaseType::TY_GENERIC) || rightTy->is(BaseType::TY_GENERIC);
  if (op != TokenType::SHIFT_LEFT && op != TokenType::SHIFT_RIGHT) {
    rejectMixedIntegerOperands(op, leftTy, rightTy, span);
  }
  Type* unified = getExtendedType(leftTy, rightTy);
  auto tryOverload = [this, op, leftTy, rightTy, span, outOverload, outNegateOverload]() -> Type* {
    auto operatorName = OperatorUtils::getBinaryOperatorName(op);
    if (!operatorName.has_value()) {
      return nullptr;
    }
    ResolvedMethodCallInfo ownInfo =
        resolveMethodWithTraitEnv(leftTy, std::string{*operatorName}, {rightTy}, span);
    if (ownInfo.returnType != nullptr || op != TokenType::BANG_EQUAL) {
      if (ownInfo.returnType != nullptr && outOverload != nullptr) {
        *outOverload = ownInfo.method;
      }
      return ownInfo.returnType;
    }
    // Without a `!=` of its own, `a != b` is `not (a == b)` when the type's `==` gives a bool.
    auto equalName = OperatorUtils::getBinaryOperatorName(TokenType::EQUAL_EQUAL);
    ResolvedMethodCallInfo equalInfo =
        equalName.has_value()
            ? resolveMethodWithTraitEnv(leftTy, std::string{*equalName}, {rightTy}, span)
            : ResolvedMethodCallInfo{};
    if (equalInfo.returnType != nullptr && equalInfo.returnType->is(BaseType::TY_BOOL)) {
      if (outOverload != nullptr) {
        *outOverload = equalInfo.method;
      }
      if (outNegateOverload != nullptr) {
        *outNegateOverload = true;
      }
      return equalInfo.returnType;
    }
    return nullptr;
  };
  // Arithmetic and bitwise operators: the unified type when \p operandsFit holds of it, else a
  // user-defined operator.
  auto numericOrOverload = [&](bool operandsFit, const char* requirement) -> Type* {
    if (hasGeneric) {
      return leftTy->is(BaseType::TY_GENERIC) ? leftTy : rightTy;
    }
    if (unified != nullptr && operandsFit) {
      return unified;
    }
    if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
      return overloadedType;
    }
    if (unified == nullptr) {
      throw TypeCheckError(span, "Operator {} not applicable to {} and {}", NAMEOF_ENUM(op),
                           leftTy->toString(), rightTy->toString());
    }
    throw TypeCheckError(span, std::string(requirement));
  };
  bool const equality = op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL;

  switch (op) {
  case TokenType::PLUS:
  case TokenType::MINUS:
  case TokenType::STAR:
  case TokenType::SLASH:
  case TokenType::MOD:
  case TokenType::POWER:
    return numericOrOverload(unified != nullptr &&
                                 (unified->is(BaseType::TY_INT) || unified->isFloatingPoint()),
                             "Arithmetic operator requires numeric types");
  case TokenType::AMPERSAND:
  case TokenType::PIPE:
  case TokenType::XOR:
    return numericOrOverload(unified != nullptr && unified->is(BaseType::TY_INT),
                             "Bitwise operator requires integer types");
  case TokenType::SHIFT_LEFT:
  case TokenType::SHIFT_RIGHT:
    if (hasGeneric) {
      return leftTy != nullptr ? leftTy : rightTy;
    }
    if (leftTy == nullptr || rightTy == nullptr || !leftTy->is(BaseType::TY_INT) ||
        !rightTy->is(BaseType::TY_INT)) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        return overloadedType;
      }
      throw TypeCheckError(span, "Shift operator requires integer types");
    }
    return leftTy;
  case TokenType::EQUAL_EQUAL:
  case TokenType::BANG_EQUAL:
  case TokenType::GREATER:
  case TokenType::GREATER_EQUAL:
  case TokenType::LESS:
  case TokenType::LESS_EQUAL: {
    bool const leftNull = leftTy->is(BaseType::TY_NULL);
    bool const rightNull = rightTy->is(BaseType::TY_NULL);
    if (equality && !leftNull && !rightNull) {
      std::vector<Type*> visiting;
      for (Type* side : {leftTy, rightTy}) {
        if (Type* incomparable = typeWithoutEquality(side, visiting); incomparable != nullptr) {
          throw TypeCheckError(span, "Cannot compare {} with {}: {} values have no `==`",
                               leftTy->toString(), rightTy->toString(), incomparable->toString());
        }
      }
    }
    if ((leftTy->is(BaseType::TY_TUPLE) || rightTy->is(BaseType::TY_TUPLE)) && !hasGeneric) {
      return typecheckTupleComparison(op, leftTy, rightTy, span);
    }
    // `value == null` in generic code, checked for a type argument that has no `null`: never
    // equal, as the template (where the type is not known) allows.
    if (equality && checkingInstantiation && leftNull != rightNull) {
      return types.primitive(BaseType::TY_BOOL);
    }
    if (!equality || (!leftNull && !rightNull)) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        return overloadedType;
      }
    }
    // `null == null`, `x == null` for a nullable `x`, and a raw pointer against an address.
    if (equality && ((leftNull && (rightNull || isNullableType(rightTy))) ||
                     (rightNull && isNullableType(leftTy)) ||
                     (leftTy->isRawPointer() && rightTy->is(BaseType::TY_INT)) ||
                     (leftTy->is(BaseType::TY_INT) && rightTy->isRawPointer()))) {
      return types.primitive(BaseType::TY_BOOL);
    }
    if (equality) {
      // `T? == U`: null equals only null, otherwise the payloads compare as `T == U` would.
      auto singlePayload = [this](Type* t) -> Type* {
        Type* payload = getOptionalPayloadType(t);
        return payload != nullptr && !payload->is(BaseType::TY_UNION) ? payload : nullptr;
      };
      Type* leftPayload = singlePayload(leftTy);
      Type* rightPayload = singlePayload(rightTy);
      // A side that is not `T?` must not be another union either.
      bool const otherSideIsPlain = (leftPayload != nullptr || !leftTy->is(BaseType::TY_UNION)) &&
                                    (rightPayload != nullptr || !rightTy->is(BaseType::TY_UNION));
      if ((leftPayload != nullptr || rightPayload != nullptr) && otherSideIsPlain) {
        typecheckBinaryOpResult(op, leftPayload != nullptr ? leftPayload : leftTy,
                                rightPayload != nullptr ? rightPayload : rightTy, span);
        return types.primitive(BaseType::TY_BOOL);
      }
      // `u == v` where `v`'s type is one of the union's members (`json == "x"`): equal when `u`
      // holds that member and the two compare equal as that type.
      bool const leftUnion = leftTy->is(BaseType::TY_UNION);
      bool const rightUnion = rightTy->is(BaseType::TY_UNION);
      if (leftUnion != rightUnion) {
        Type* unionSide = leftUnion ? leftTy : rightTy;
        Type* valueSide = leftUnion ? rightTy : leftTy;
        if (rhsTypeIsUnionMember(unionSide, valueSide)) {
          typecheckBinaryOpResult(op, valueSide, valueSide, span);
          return types.primitive(BaseType::TY_BOOL);
        }
      }
    }
    if (classPointeeOrSelf(leftTy)->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS}) ||
        classPointeeOrSelf(rightTy)->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS})) {
      // A call's class result is `*C`, a variable's `C`: the same class (`xs == f()`).
      if (classPointeeOrSelf(leftTy) != classPointeeOrSelf(rightTy)) {
        // `b == "a"` with `b` a byte (`s.bytes()[i]`, `s.byteAt(i)`): a number and a str.
        bool const byteAndStr = (leftTy->is(BaseType::TY_INT) && isStdStrClassType(rightTy)) ||
                                (rightTy->is(BaseType::TY_INT) && isStdStrClassType(leftTy));
        if (byteAndStr) {
          throw TypeCheckError(span,
                               "Cannot compare {} with {}: a byte is a number (`s.bytes()[i]`, "
                               "`ord(\"a\")`) and a character a str (`s[i]`, `for c in s`)",
                               leftTy->toString(), rightTy->toString());
        }
        throw TypeCheckError(span,
                             "Comparison requires operands of the same enum or class type, "
                             "got {} and {}",
                             leftTy->toString(), rightTy->toString());
      }
    }
    if (equality && (isAssignableTo(leftTy, rightTy) || isAssignableTo(rightTy, leftTy))) {
      return types.primitive(BaseType::TY_BOOL);
    }
    if (!equality && !hasGeneric) {
      // Numbers and raw pointers have an order of their own; any other type needs the operator
      // (which tryOverload did not find).
      auto ordered = [](Type* type) {
        return type->is(BaseType::TY_INT) || type->isFloatingPoint() ||
               type->is(BaseType::TY_STRING) || type->isRawPointer();
      };
      if (!ordered(leftTy) || !ordered(rightTy)) {
        throw TypeCheckError(span, "Operator {} not applicable to {} and {}", NAMEOF_ENUM(op),
                             leftTy->toString(), rightTy->toString());
      }
    }
    if (!hasGeneric && unified == nullptr && !leftTy->isEqual(rightTy)) {
      throw TypeCheckError(span, "Comparison requires compatible types: {} and {}",
                           leftTy->toString(), rightTy->toString());
    }
    return types.primitive(BaseType::TY_BOOL);
  }
  case TokenType::AND:
  case TokenType::OR:
    if (!hasGeneric && (leftTy == nullptr || !leftTy->is(BaseType::TY_BOOL) || rightTy == nullptr ||
                        !rightTy->is(BaseType::TY_BOOL))) {
      throw TypeCheckError(span, "Logical operator requires Bool operands");
    }
    return types.primitive(BaseType::TY_BOOL);
  case TokenType::NULL_COALESCE: {
    Type* payloadType = getOptionalPayloadType(leftTy);
    if (payloadType == nullptr) {
      throw TypeCheckError(span, "Nil-coalescing requires an optional left operand, got {}",
                           leftTy != nullptr ? leftTy->toString() : "unknown");
    }
    if (rightTy == nullptr || !isAssignableTo(rightTy, payloadType) ||
        isLossyImplicitConversion(rightTy, payloadType)) {
      throw TypeCheckError(
          span, "Nil-coalescing default type {} does not match optional payload {}",
          rightTy != nullptr ? rightTy->toString() : "unknown", payloadType->toString());
    }
    return payloadType;
  }
  default:
    throw TypeCheckError(span, "Unsupported binary operator: {}", NAMEOF_ENUM(op));
  }
}

Typechecker::Typechecker()
    : rootScope(std::make_unique<SymbolTable>(nullptr)), scope(rootScope.get()) {}

Typechecker::Typechecker(std::string mainFilePath, GetExportsFn getExports,
                         std::vector<AnalysisDiagnostic>* warningDiagnosticsOut,
                         std::shared_ptr<llvm::SourceMgr> diagnosticUnitSourceMgrIn,
                         unsigned diagnosticUnitBufferIdIn, Timer* phaseTimerIn)
    : rootScope(std::make_unique<SymbolTable>(nullptr)), scope(rootScope.get()),
      mainFilePath(std::move(mainFilePath)), getExports(std::move(getExports)),
      phaseTimer(phaseTimerIn), warningDiagnostics(warningDiagnosticsOut),
      diagnosticUnitSourceMgr(std::move(diagnosticUnitSourceMgrIn)),
      diagnosticUnitBufferId(diagnosticUnitBufferIdIn) {}

void Typechecker::loadImplicitStdModule(const std::string& moduleFilename) {
  const std::string basePath = Stdlib::modulePath(moduleFilename);
  if (!mainFilePath.empty() && normalizeResolvedFilesystemPath(mainFilePath) == basePath) {
    return;
  }

  SymbolTable* baseScope = getOrTypecheckImport(basePath);
  if (baseScope == nullptr) {
    return;
  }

  auto* importType = cacheType(std::make_unique<Type>(BaseType::TY_IMPORT));
  importType->setDeclarationFilePath(basePath);
  for (auto* sym : baseScope->getSymbols()) {
    // Methods of exported classes (`file.text`, `dict.values`) are not names of the prelude: a
    // local `text` shadows nothing. (An enum's members are: `Ok(v)` names `Result.Ok`.)
    Type* const memberOf = sym->getMemberDeclaredInClass();
    if (!sym->isExported() || (memberOf != nullptr && memberOf->is(BaseType::TY_CLASS))) {
      continue;
    }
    const std::string& name = sym->getName();
    if (importedNameToSource.contains(name)) {
      continue;
    }
    // Nominal types need a TYPE_SYMBOL so `file.write` and `str` resolve as types; keep the
    // TY_IMPORT stub too so importedNameToSource / FuncCall logic still opens the defining scope.
    if (sym->getDeclarationKind() != ValueDeclarationKind::VARIABLE &&
        sym->getType()->isOneOf(
            {BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_TRAIT_EXISTENTIAL})) {
      auto typeSym = std::make_unique<Value>(name, sym->getType());
      typeSym->setCategory(ValueCategory::TYPE_SYMBOL);
      typeSym->setDeclarationKind(sym->getDeclarationKind());
      typeSym->setExported(sym->isExported());
      typeSym->setGenericClassTemplate(sym->getGenericClassTemplate());
      typeSym->setDeclarationSpan(sym->getDeclarationSpan());
      typeSym->setDeclarationFilePath(sym->getDeclarationFilePath());
      scope->insertTypeRef(name, sym->getType());
      scope->insertSymbol(std::move(typeSym));
    }
    if (sym->getDeclarationKind() == ValueDeclarationKind::VARIABLE) {
      auto varSym = newStorageSymbol(name, sym->getType(), ValueDeclarationKind::VARIABLE,
                                     sym->getDeclarationSpan());
      varSym->setMutable(sym->getMutability());
      varSym->setDeclarationFilePath(sym->getDeclarationFilePath());
      varSym->setExported(sym->isExported());
      scope->insertSymbol(std::move(varSym));
    }
    auto symbol = std::make_unique<Value>(name, importType);
    symbol->setCategory(ValueCategory::MODULE_SYMBOL);
    scope->insertSymbol(std::move(symbol));
    importedNameToSource[name] = std::make_pair(basePath, name);
  }
  // Non-exported classes/enums may appear in exported members' signatures; resolve them
  // via the same module path as for exported types (not added as top-level module names).
  for (auto* sym : baseScope->getSymbols()) {
    if (!sym->isExported() && sym->getType()->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS})) {
      importedNameToSource.try_emplace(sym->getName(), basePath, sym->getName());
    }
  }
}

void Typechecker::validateParameterDefaultOrdering(llvm::SMRange span,
                                                   const std::vector<Parameter*>& params) {
  bool seenDefault = false;
  for (Parameter* param : params) {
    if (param->defaultVal != nullptr) {
      seenDefault = true;
    } else if (seenDefault) {
      throw TypeCheckError(span, "Parameters without default values must appear before parameters "
                                 "with default values");
    }
  }
}

auto Typechecker::run(const Compound* ast) -> void {
  // Every module sees the prelude, except the prelude itself.
  if (!mainFileIsPrelude()) {
    loadImplicitStdModule(std::string(Stdlib::PRELUDE_FILE));
    registerTraitsFromImportedModule(Stdlib::preludePath());
  }
  classesPendingUnusedMemberDiagnosis.clear();
  moduleBody = ast;
  llvm::SaveAndRestore<bool> const checkingThrows(SymbolTable::checksThrows, true);
  llvm::SaveAndRestore<const SymbolTable::TraitBoundJudge*> const judging(
      SymbolTable::traitBoundJudge, &traitBoundJudge);
  throwScopes.clear();
  enterThrowScope(ThrowScope::Kind::TOP_LEVEL, nullptr, {});
  declarationPass = true;
  visit(ast);
  declarationPass = false;
  visit(ast);
  resolveInferredThrows();
  for (auto& [blockScope, symbol] : hiddenBlockSymbols) {
    blockScope->unhideSymbol(symbol);
  }
  hiddenBlockSymbols.clear();
  markClassesWithoutVtableSlot(ast);
  // A module whose bodies an object supplies was checked when that object was built.
  if (!skipsOwnBodies) {
    for (const DefiniteAssignment::Error& error : DefiniteAssignment::check(ast)) {
      recoverFromTypeError(TypeCheckError(error.span, "{}", error.message));
    }
  }
  if (warningDiagnostics != nullptr && rootScope != nullptr) {
    for (const Class* classNode : classesPendingUnusedMemberDiagnosis) {
      diagnoseUnusedNonExportedClassMembers(classNode);
    }
    classesPendingUnusedMemberDiagnosis.clear();
    checkUnusedBindingsInScope(rootScope.get());
  }
}

auto Typechecker::takeRootScope() -> std::unique_ptr<SymbolTable> {
  // The analysis owns the scopes from here on; this checker (kept by it) still resolves in them.
  moduleScope = rootScope.get();
  scope = moduleScope;
  return std::move(rootScope);
}

auto Typechecker::takeTypeCache() -> std::vector<std::unique_ptr<Type>> {
  for (auto& [_, mod] : importedModuleCache) {
    mergeImportedAnalysisTypeCachesInto(typeCache, mod);
  }
  if (rootScope != nullptr) {
    rootScope->releaseOwnedTypesInto(typeCache);
  }
  types.clear(); // the interned types leave with the cache
  return std::move(typeCache);
}

auto Typechecker::takeSpecializedTypeEnv()
    -> std::unordered_map<Type*, std::unordered_map<std::string, Type*>> {
  // Copies: checkInstantiation still reads them after the analysis has taken its results.
  auto result = specializedTypeEnv;
  for (const auto& [ty, env] : specializedTraitExistentialEnv) {
    result.insert_or_assign(ty, env);
  }
  return result;
}

auto Typechecker::takeSpecializedTypeToTemplate() -> std::unordered_map<Type*, Type*> {
  return specializedTypeToTemplate;
}

auto Typechecker::takeSpecializedClassTypes() -> std::unordered_map<std::string, Type*> {
  return specializedClassTypes;
}

auto Typechecker::takeImportAliasToPath() -> ImportAliasMap { return importAliasToPath; }

auto Typechecker::takeImportedNameToSource() -> ImportedNameSourceMap {
  return importedNameToSource;
}

auto Typechecker::takeImportedModules()
    -> std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>> {
  return importedModuleCache; // a copy: this checker still resolves in them (checkInstantiation)
}

auto Typechecker::checkStmt(const Statement* node) -> void {
  if (node == nullptr) {
    return;
  }
  switch (node->getKind()) {
  case ASTKind::Compound:
    visit(llvm::cast<Compound>(node));
    return;
  case ASTKind::Enum:
    visit(llvm::cast<Enum>(node));
    return;
  case ASTKind::Import:
    visit(llvm::cast<Import>(node));
    return;
  case ASTKind::ReExport:
    visit(llvm::cast<ReExport>(node));
    return;
  case ASTKind::TypeAlias:
    visit(llvm::cast<TypeAlias>(node));
    return;
  case ASTKind::VarDecl:
    visit(llvm::cast<VarDecl>(node));
    return;
  case ASTKind::If:
    visit(llvm::cast<If>(node));
    return;
  case ASTKind::While:
    visit(llvm::cast<While>(node));
    return;
  case ASTKind::ForIn:
    visit(llvm::cast<ForIn>(node));
    return;
  case ASTKind::FuncDecl:
    visit(llvm::cast<FuncDecl>(node));
    return;
  case ASTKind::TraitDecl:
    visit(llvm::cast<TraitDecl>(node));
    return;
  case ASTKind::ExternFuncDecl:
    visit(llvm::cast<ExternFuncDecl>(node));
    return;
  case ASTKind::Assignment:
    visit(llvm::cast<Assignment>(node));
    return;
  case ASTKind::ExpressionStatement:
    visit(llvm::cast<ExpressionStatement>(node));
    return;
  case ASTKind::Break:
    visit(llvm::cast<Break>(node));
    return;
  case ASTKind::Continue:
    visit(llvm::cast<Continue>(node));
    return;
  case ASTKind::Return:
    visit(llvm::cast<Return>(node));
    return;
  case ASTKind::Defer:
    visit(llvm::cast<Defer>(node));
    return;
  case ASTKind::Throw:
    visit(llvm::cast<Throw>(node));
    return;
  case ASTKind::UnimplementedStatement:
    visit(llvm::cast<UnimplementedStatement>(node));
    return;
  case ASTKind::Class:
    visit(llvm::cast<Class>(node));
    return;
  default:
    return;
  }
}

auto Typechecker::evalExpr(const Expression* node) -> ExprResult {
  if (node == nullptr) {
    return {};
  }
  ExprResult out;
  switch (node->getKind()) {
  case ASTKind::Literal:
    out = visit(llvm::cast<Literal>(node));
    break;
  case ASTKind::StringInterpolation:
    out = visit(llvm::cast<StringInterpolation>(node));
    break;
  case ASTKind::TypeExpr: {
    const auto* te = llvm::cast<TypeExpr>(node);
    Type* type = resolveType(te);
    if (Value* resolvedSym = te->getResolvedSymbol();
        resolvedSym != nullptr && resolvedSym->getCategory() == ValueCategory::TYPE_SYMBOL) {
      out = ExprResult::fromSymbol(resolvedSym, type);
    } else {
      out = ExprResult::of(type, type != nullptr && te->getType() == TokenType::CUSTOM_TYPE
                                     ? ValueCategory::TYPE_SYMBOL
                                     : ValueCategory::DIRECT_VALUE);
    }
    break;
  }
  case ASTKind::LambdaExpr:
    out = visit(llvm::cast<LambdaExpr>(node));
    break;
  case ASTKind::FuncCall:
    out = visit(llvm::cast<FuncCall>(node));
    break;
  case ASTKind::CallExpr:
    out = visit(llvm::cast<CallExpr>(node));
    break;
  case ASTKind::SuperExpr:
    out = visit(llvm::cast<SuperExpr>(node));
    break;
  case ASTKind::BinaryOp:
    out = visit(llvm::cast<BinaryOp>(node));
    noteOperatorMayThrow(node);
    break;
  case ASTKind::SubscriptOp:
    out = visit(llvm::cast<SubscriptOp>(node));
    noteOperatorMayThrow(node);
    break;
  case ASTKind::IsOp:
    out = visit(llvm::cast<IsOp>(node));
    break;
  case ASTKind::CastOp:
    out = visit(llvm::cast<CastOp>(node));
    break;
  case ASTKind::MatchExpr:
    out = visit(llvm::cast<MatchExpr>(node));
    break;
  case ASTKind::BlockExpr:
    out = visit(llvm::cast<BlockExpr>(node));
    break;
  case ASTKind::TryExpr:
    out = visit(llvm::cast<TryExpr>(node));
    break;
  case ASTKind::UnaryOp:
    out = visit(llvm::cast<UnaryOp>(node));
    noteOperatorMayThrow(node);
    break;
  case ASTKind::ListLiteral:
    out = visit(llvm::cast<ListLiteral>(node));
    break;
  case ASTKind::DictLiteral:
    out = visit(llvm::cast<DictLiteral>(node));
    break;
  case ASTKind::TupleLiteral:
    out = visit(llvm::cast<TupleLiteral>(node));
    break;
  case ASTKind::DotOp:
    out = visit(llvm::cast<DotOp>(node));
    break;
  case ASTKind::Else:
    out = visit(llvm::cast<Else>(node));
    break;
  default:
    return {};
  }
  if (out.type != nullptr) {
    node->setCheckedType(out.type);
  }
  return out;
}

auto Typechecker::visit(const Else* /*node*/) -> ExprResult {
  // The condition of an `else` arm: always true (codegen lowers it to `true` too).
  return ExprResult::of(types.primitive(BaseType::TY_BOOL));
}

auto Typechecker::visit(const Compound* node) -> void {
  bool precededByTerminator = false;
  unionNarrowingStack.emplace_back();
  size_t const followingStatementNarrowingIndex = unionNarrowingStack.size() - 1U;
  // The module's own statements (an `if` body at the top level shares its scope, not its order).
  bool const topLevelDeclarations = declarationPass && node == moduleBody;
  if (topLevelDeclarations) {
    hoistTypeDeclarations(node);
    deferTraitImplChecks = true;
  }
  // Top-level statements that failed before the functions and classes below them were declared.
  std::vector<Statement*> retryAfterDeclarations;
  for (Statement* elem : node->getChildren()) {
    if (precededByTerminator) {
      emitWarning(elem->getSpan(), "Unreachable code");
    }
    // A run of class declarations may refer to each other; anything else (top-level code calling
    // a trait default method, say) needs the classes' impls checked first.
    if (topLevelDeclarations && !llvm::isa_and_present<Class>(elem)) {
      runPendingTraitImplChecks();
    }
    if (topLevelDeclarations && isDeferrableTopLevelStatement(elem)) {
      if (!tryTopLevelStatementBeforeDeclarations(elem)) {
        retryAfterDeclarations.push_back(elem);
      } else if (auto* ifStmt = llvm::dyn_cast_if_present<If>(elem)) {
        fillUnionNarrowingForFollowingStatements(
            ifStmt, unionNarrowingStack[followingStatementNarrowingIndex]);
        applyNarrowingAfterIf(unionNarrowingStack[followingStatementNarrowingIndex]);
      }
      precededByTerminator = isControlFlowTerminator(elem);
      continue;
    }
    try {
      checkStmt(elem);
    } catch (const TypeCheckError& err) {
      recoverFromTypeError(err);
    }
    if (auto* ifStmt = llvm::dyn_cast_if_present<If>(elem)) {
      fillUnionNarrowingForFollowingStatements(
          ifStmt, unionNarrowingStack[followingStatementNarrowingIndex]);
      applyNarrowingAfterIf(unionNarrowingStack[followingStatementNarrowingIndex]);
    }
    precededByTerminator = isControlFlowTerminator(elem);
  }
  if (topLevelDeclarations) {
    runPendingTraitImplChecks();
    deferTraitImplChecks = false;
    for (Statement* elem : retryAfterDeclarations) {
      elem->setUsesLaterDeclarations(true);
      try {
        checkStmt(elem);
      } catch (const TypeCheckError& err) {
        recoverFromTypeError(err);
      }
      if (auto* ifStmt = llvm::dyn_cast_if_present<If>(elem)) {
        fillUnionNarrowingForFollowingStatements(
            ifStmt, unionNarrowingStack[followingStatementNarrowingIndex]);
        applyNarrowingAfterIf(unionNarrowingStack[followingStatementNarrowingIndex]);
      }
    }
  }
  if (node == narrowingCaptureBlock && narrowingCapture != nullptr) {
    *narrowingCapture = flattenedUnionNarrowing();
  }
  unionNarrowingStack.pop_back();
}

auto Typechecker::isDeferrableTopLevelStatement(const Statement* stmt) -> bool {
  // Top-level code, which may use a variable whose declaration was itself retried.
  return llvm::isa_and_present<VarDecl, ExpressionStatement, Assignment, If, While, ForIn>(stmt);
}

auto Typechecker::tryTopLevelStatementBeforeDeclarations(Statement* stmt) -> bool {
  // An error can leave the visitors mid-way (a lambda's scope entered, narrowing pushed), so the
  // state they change is restored before the statement is retried.
  SymbolTable* const savedScope = scope;
  Value* const savedFunction = currentFunction;
  bool const savedInTopLevel = inTopLevel;
  auto savedGenerics = currentGenericTypes;
  size_t const savedFunctionScopes = functionScopeStack.size();
  size_t const savedLambdas = lambdaStack.size();
  size_t const savedExpectedTypes = expectedTypes.size();
  size_t const savedNarrowing = unionNarrowingStack.size();
  size_t const savedHiddenBlockSymbols = hiddenBlockSymbols.size();
  size_t const savedWarnings = warningDiagnostics != nullptr ? warningDiagnostics->size() : 0U;
  llvm::SaveAndRestore<bool> const deferring(deferringTopLevelStatement, true);
  try {
    checkStmt(stmt);
    return true;
  } catch (const TypeCheckError&) {
    scope = savedScope;
    currentFunction = savedFunction;
    inTopLevel = savedInTopLevel;
    currentGenericTypes = std::move(savedGenerics);
    functionScopeStack.resize(savedFunctionScopes);
    lambdaStack.resize(savedLambdas);
    expectedTypes.resize(savedExpectedTypes);
    unionNarrowingStack.resize(savedNarrowing);
    // Names a body declared before the error stay hidden: the retry declares them again.
    hiddenBlockSymbols.resize(savedHiddenBlockSymbols);
    if (warningDiagnostics != nullptr) {
      warningDiagnostics->erase(warningDiagnostics->begin() +
                                    static_cast<std::ptrdiff_t>(savedWarnings),
                                warningDiagnostics->end());
    }
    return false;
  }
}

auto Typechecker::visit(const VarDecl* node) -> void {
  std::vector<Literal*> const names = node->getVarLiterals();
  for (Literal* name : names) {
    rejectModuleVariableNamedLikeOwnType(name->getValue(), name->getSpan());
  }
  if (names.size() > 1U) {
    Type* declTupleType = nullptr;
    if (node->getType() != nullptr) {
      declTupleType = resolveType(node->getType());
      if (declTupleType == nullptr || !declTupleType->is(BaseType::TY_TUPLE)) {
        throw TypeCheckError(
            node->getSpan(),
            "Destructuring declaration requires a tuple type or tuple initializer");
      }
      std::vector<Field*> const fields = declTupleType->getFields();
      if (fields.size() != names.size()) {
        throw TypeCheckError(node->getSpan(), "Tuple type has {} elements but {} names were given",
                             fields.size(), names.size());
      }
    }
    if (node->getValue() == nullptr) {
      throw TypeCheckError(node->getSpan(), "Destructuring declaration requires an initializer");
    }
    Type* initType = visitExprWithExpectedType(node->getValue(), declTupleType).type;
    if (initType == nullptr || !initType->is(BaseType::TY_TUPLE)) {
      throw TypeCheckError(node->getSpan(),
                           "Destructuring requires a tuple on the right-hand side, got {}",
                           initType != nullptr ? initType->toString() : "unknown");
    }
    if (declTupleType != nullptr && !initType->isEqual(declTupleType)) {
      throw TypeCheckError(node->getSpan(),
                           "Initializer type {} does not match declared tuple type {}",
                           initType->toString(), declTupleType->toString());
    }
    std::vector<Field*> const rhsFields = initType->getFields();
    if (rhsFields.size() != names.size()) {
      throw TypeCheckError(node->getSpan(), "Tuple has {} elements but {} names were given",
                           rhsFields.size(), names.size());
    }
    std::vector<Value*> resolved;
    resolved.reserve(names.size());
    const std::vector<Value*> earlier = node->getResolvedSymbols(); // copied: replaced below
    for (size_t i = 0; i < names.size(); ++i) {
      if (i < earlier.size() && keepVariableOfFirstPass(earlier[i], rhsFields[i]->type)) {
        resolved.push_back(earlier[i]);
        continue;
      }
      auto symbol = newStorageSymbol(names[i]->getValue(), rhsFields[i]->type,
                                     ValueDeclarationKind::VARIABLE, names[i]->getSpan());
      symbol->setMutable(node->getMutability());
      symbol->setExported(node->isExported());
      resolved.push_back(symbol.get());
      if (node->declaresLoopNames()) {
        // `for k, v in xs`: loop variables, which are neither reported unused nor as shadowing,
        // as a single one is not.
        symbol->setLoopVariable(true);
        symbol->setUsed(true);
      } else {
        warnShadowingFromEnclosing(names[i]->getValue(), names[i]->getSpan());
      }
      insertBlockLocalSymbol(std::move(symbol));
    }
    node->setResolvedSymbols(std::move(resolved));
    return;
  }

  Type* declType = nullptr;
  if (node->getType() != nullptr) {
    declType = resolveType(node->getType());
  }
  if (node->getValue() != nullptr) {
    if (const auto* lambda = llvm::dyn_cast<LambdaExpr>(node->getValue())) {
      lambda->setSelfName(node->getIdentifier()->getValue(), node->getMutability());
    }
    Type* initType = visitExprWithExpectedType(node->getValue(), declType).type;
    if (declType != nullptr) {
      if (!isLosslesslyAssignableTo(initType, declType)) {
        if (node->holdsDecoratedFunction()) {
          throw TypeCheckError(node->getSpan(),
                               "A decorator returns a function of the type it is given: {} "
                               "here, not {}",
                               callDiagnosticTypeName(declType), callDiagnosticTypeName(initType));
        }
        throw TypeCheckError(node->getSpan(),
                             "Variable initializer type {} is not assignable "
                             "to declared type {}{}",
                             initType->toString(), declType->toString(),
                             notAssignableHint(initType, declType));
      }
    } else {
      declType = initType;
    }
  }
  if (declType == nullptr) {
    throw TypeCheckError(node->getSpan(), "Variable {} has no type and no initializer",
                         node->getIdentifier()->getValue());
  }
  // A variable declared without a value is given one later: DefiniteAssignment checks that it
  // is before any use (the parser already rejects a `let` without one).
  if (keepVariableOfFirstPass(node->getResolvedSymbol(), declType)) {
    return;
  }
  // Typechecker does not allocate; we only register the symbol for lookup.
  auto symbol = newStorageSymbol(node->getIdentifier()->getValue(), declType,
                                 ValueDeclarationKind::VARIABLE, node->getIdentifier()->getSpan());
  symbol->setMutable(node->getMutability());
  symbol->setExported(node->isExported());
  if (auto* lam = llvm::dyn_cast_if_present<LambdaExpr>(node->getValue())) {
    symbol->setOriginLambdaExpr(lam);
  }
  node->setResolvedSymbol(symbol.get());
  warnShadowingFromEnclosing(node->getIdentifier()->getValue(), node->getIdentifier()->getSpan());
  insertBlockLocalSymbol(std::move(symbol));
}

auto Typechecker::keepVariableOfFirstPass(Value* declared, Type* type) -> bool {
  // Top-level code is checked in both passes: the second keeps the variable the first declared,
  // so its declaration and every use name one symbol.
  if (declared == nullptr || declarationPass || !scope->declares(declared)) {
    return false;
  }
  declared->setType(type);
  declareBlockLocalSymbol(declared);
  scope->unhideSymbol(declared); // a block of the first pass hid it when it ended
  return true;
}

auto Typechecker::visitBlockInOwnScope(const Compound* block) -> void {
  // If/else and while bodies share the function's scope (lambdas declared in them are looked up
  // there), so the names a body declares are hidden when it ends: a later block may declare the
  // same name with another type, and code after the block sees the outer binding again. What
  // reads these scopes after the check (the language server) finds the bindings by name, so
  // run() makes them visible again when checking is done.
  blockDeclarations.push_back(BlockDeclarations{.scope = scope});
  auto finish = [this]() -> void {
    BlockDeclarations done = std::move(blockDeclarations.back());
    blockDeclarations.pop_back();
    for (Value* declared : done.declared) {
      done.scope->hideSymbol(declared);
      hiddenBlockSymbols.emplace_back(done.scope, declared);
    }
    for (Value* shadowed : done.shadowed) {
      done.scope->unhideSymbol(shadowed);
    }
  };
  try {
    visit(block);
    finish();
  } catch (...) {
    finish();
    throw;
  }
}

auto Typechecker::insertBlockLocalSymbol(std::unique_ptr<Value> symbol) -> void {
  declareBlockLocalSymbol(symbol.get());
  scope->insertSymbol(std::move(symbol));
}

auto Typechecker::declareBlockLocalSymbol(Value* symbol) -> void {
  if (blockDeclarations.empty() || blockDeclarations.back().scope != scope) {
    return;
  }
  BlockDeclarations& block = blockDeclarations.back();
  // A redeclaration shadows the earlier binding (of this scope) until the block ends.
  for (Value* earlier : scope->visibleSymbolsNamed(symbol->getName())) {
    if (earlier != symbol &&
        std::ranges::find(block.declared, earlier) == block.declared.end() &&
        (earlier->getDeclarationKind() == ValueDeclarationKind::VARIABLE ||
         earlier->getDeclarationKind() == ValueDeclarationKind::PARAMETER)) {
      block.shadowed.push_back(earlier);
      scope->hideSymbol(earlier);
    }
  }
  block.declared.push_back(symbol);
}

void Typechecker::checkCondition(const Expression* cond) {
  try {
    ExprResult const value = evalExpr(cond);
    if (Type* type = value.type;
        type != nullptr && !type->is(BaseType::TY_BOOL) && !type->is(BaseType::TY_GENERIC)) {
      throw TypeCheckError(cond->getSpan(), "Condition must be Bool, got {}", type->toString());
    }
    warnIfTrivialBoolCondition(cond);
  } catch (const TypeCheckError& err) {
    recoverFromTypeError(err);
  }
}

void Typechecker::visitBranchBody(const Compound* block, const char* context) {
  try {
    warnIfEmptyCompoundBody(block, context);
    visitBlockInOwnScope(block);
  } catch (const TypeCheckError& err) {
    recoverFromTypeError(err);
  }
}

auto Typechecker::visit(const If* node) -> void {
  for (Expression* cond : node->getConds()) {
    checkCondition(cond);
  }
  std::vector<Compound*> const blocks = node->getBlocks();
  // What holds after the `if`: what every branch that falls through leaves narrowed (see
  // mergeNarrowingAfterIf). Each branch's state is taken where its block ends; the path that
  // skips every branch is known now, before the branches change anything.
  narrowingAfterIf.reset();
  std::optional<UnionNarrowingMap> const skipped = narrowingWhenIfIsSkipped(node);
  std::vector<UnionNarrowingMap> fallThroughStates;
  llvm::SaveAndRestore<const Compound*> const savedCaptureBlock(narrowingCaptureBlock, nullptr);
  llvm::SaveAndRestore<UnionNarrowingMap*> const savedCapture(narrowingCapture, nullptr);
  for (unsigned bi = 0; bi < blocks.size(); ++bi) {
    UnionNarrowingMap narrowMap;
    fillUnionNarrowingForIfBlock(node, bi, narrowMap);
    bool const pushedNarrowing = !narrowMap.empty();
    if (pushedNarrowing) {
      unionNarrowingStack.push_back(std::move(narrowMap));
    }
    UnionNarrowingMap endState;
    narrowingCaptureBlock = blocks[bi];
    narrowingCapture = &endState;
    visitBranchBody(blocks[bi], "if/else branch");
    narrowingCaptureBlock = nullptr;
    narrowingCapture = nullptr;
    if (pushedNarrowing) {
      unionNarrowingStack.pop_back();
    }
    if (blocks[bi] != nullptr && !statementsAlwaysExit(blocks[bi]->getChildren())) {
      fallThroughStates.push_back(std::move(endState));
    }
  }
  if (skipped.has_value()) {
    fallThroughStates.push_back(*skipped);
  }
  narrowingAfterIf = mergeNarrowingAfterIf(fallThroughStates);
}

auto Typechecker::visit(const While* node) -> void {
  // The condition and the body run again after the body: what it assigns is not narrowed here.
  forgetNarrowingAssignedInLoop(node->getBlock());
  checkCondition(node->getCond());
  visitBranchBody(node->getBlock(), "while body");
}

auto Typechecker::visit(const ForIn* node) -> void {
  Type* iterableType = evalExpr(node->getIterable()).type;
  llvm::SMRange const iterableSpan = node->getIterable()->getSpan();
  // An Iterable class that is only its __buffer (a list) iterates that buffer's elements by
  // index; any other goes through its iter().
  auto bufferOfIterable = [this](Type* type) -> Type* {
    while (type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr) {
      type = type->getElementType();
    }
    if (type == nullptr || !type->is(BaseType::TY_CLASS) || !classDeclaresTrait(type, "Iterable")) {
      return nullptr;
    }
    auto fields = type->getFields();
    return fields.size() == 1U && fields.front()->type != nullptr &&
                   fields.front()->type->is(BaseType::TY_ARRAY)
               ? fields.front()->type
               : nullptr;
  };
  Type* loopVarType = nullptr;
  VarDecl* destructure = node->getDestructure();
  node->setIteratedBuffer(nullptr);
  if (destructure != nullptr && isStdDictClassType(iterableType)) {
    // `for key, value in d` visits the entries, as `d.items()` lists them.
    Type* itemsType = resolveMethodReturnType(iterableType, "items", {}, node->getSpan());
    loopVarType = getStdListElementType(itemsType);
    node->setIteratesDictEntries(true);
    node->setIteratedBuffer(bufferOfIterable(itemsType));
  }
  if (loopVarType != nullptr) {
    // A dict's entries.
  } else if (iterableType != nullptr && iterableType->is(BaseType::TY_ARRAY) &&
             iterableType->getElementType() != nullptr) {
    loopVarType = iterableType->getElementType();
    node->setIteratedBuffer(iterableType);
  } else if (Type* bufferType = bufferOfIterable(iterableType);
             bufferType != nullptr && bufferType->getElementType() != nullptr) {
    loopVarType = bufferType->getElementType();
    node->setIteratedBuffer(bufferType);
  } else {
    Type* iteratorType = resolveMethodReturnType(iterableType, "iter", {}, node->getSpan());
    if (iteratorType == nullptr) {
      throw TypeCheckError(
          iterableSpan,
          "For-in requires an array type, an Iterable class of one __buffer field, "
          "or iter() returning Iterator (next), got {}",
          iterableType != nullptr ? iterableType->toString() : "unknown");
    }
    Type* nextType = resolveMethodReturnType(iteratorType, "next", {}, node->getSpan());
    if (nextType == nullptr) {
      throw TypeCheckError(iterableSpan, "For-in iterator must define next()");
    }
    node->setAwaitsNext(hasAwaitableOperation(iteratorType, "next", node->getSpan()));
    // The loop variable is next()'s payload: null ends the iteration.
    loopVarType = getOptionalPayloadType(nextType);
    if (loopVarType == nullptr) {
      throw TypeCheckError(iterableSpan,
                           "For-in iterator next() must return an optional item type");
    }
    if (isNullableType(loopVarType)) {
      throw TypeCheckError(iterableSpan,
                           "For-in iterator next() payload type {} cannot be nullable because nil "
                           "marks the end of iteration",
                           loopVarType->toString());
    }
  }

  SymbolTable* child = scope->createChildBlock();
  node->setBodyScope(child);
  llvm::SaveAndRestore<SymbolTable*> const outerScope(scope, child);
  auto symbol = std::make_unique<Value>(node->getIdentifier()->getValue(), loopVarType,
                                        SymbolState::INITIALIZED);
  symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  symbol->setLoopVariable(true);
  symbol->setMutable(false);
  symbol->setDeclarationSpan(node->getIdentifier()->getSpan());
  symbol->setDeclarationFilePath(mainFilePath);
  node->getIdentifier()->setResolvedSymbol(symbol.get());
  scope->insertSymbol(std::move(symbol));
  if (destructure != nullptr) {
    std::vector<Field*> const elements =
        loopVarType->is(BaseType::TY_TUPLE) ? loopVarType->getFields() : std::vector<Field*>{};
    if (elements.size() != destructure->getVarLiterals().size()) {
      throw TypeCheckError(destructure->getSpan(),
                           "`for` with {} names needs items that are tuples of {} elements, got {}",
                           destructure->getVarLiterals().size(),
                           destructure->getVarLiterals().size(), loopVarType->toString());
    }
    visit(destructure);
  }

  warnIfEmptyCompoundBody(node->getBlock(), "for-in body");
  forgetNarrowingAssignedInLoop(node->getBlock());
  visit(node->getBlock());
  checkUnusedBindingsInScope(child);
}

[[nodiscard]] auto Typechecker::cloneFieldForInheritance(Field* source) -> std::unique_ptr<Field> {
  std::unique_ptr<Field> nf;
  if (source->defaultValue != nullptr) {
    nf = std::make_unique<Field>(source->name, source->type,
                                 std::make_unique<Value>(*source->defaultValue));
  } else {
    nf = std::make_unique<Field>(source->name, source->type);
  }
  nf->setDeclarationSpan(source->getDeclarationSpan());
  nf->setDeclarationFilePath(source->getDeclarationFilePath());
  if (Value* declarationSymbol = source->getDeclarationSymbol()) {
    nf->setDeclarationSymbol(std::make_unique<Value>(*declarationSymbol));
  }
  return nf;
}

[[nodiscard]] auto Typechecker::findVarDeclWithName(const std::vector<VarDecl*>& fields,
                                                    const std::string& name) -> VarDecl* {
  for (VarDecl* v : fields) {
    if (v != nullptr && v->getIdentifier()->getValue() == name) {
      return v;
    }
  }
  return nullptr;
}

auto Typechecker::enterGenericParamScope(const std::vector<GenericParamDecl>& genericParams)
    -> SymbolTable* {
  scope = scope->createChildBlock();
  if (instantiating != nullptr) {
    return scope; // checkInstantiation bound the names to the instantiation's types
  }
  for (const GenericParamDecl& param : genericParams) {
    auto placeholder = std::make_unique<Type>(param.name);
    placeholder->setPack(param.isPack);
    currentGenericTypes[param.name] = cacheType(std::move(placeholder));
  }
  insertGenericParamSymbols(scope, genericParams, currentGenericTypes, mainFilePath);
  return scope;
}

auto Typechecker::traitBoundsOf(const std::vector<GenericParamDecl>& genericParams)
    -> std::unordered_map<std::string, std::vector<std::string>> {
  std::unordered_map<std::string, std::vector<std::string>> bounds;
  for (const GenericParamDecl& param : genericParams) {
    std::vector<std::string>& keys = bounds[param.name];
    for (const std::string& trait : param.traitBounds) {
      keys.push_back(traitKeyOfName(trait));
    }
  }
  return bounds;
}

auto Typechecker::traitBoundsOf(Type* genericType)
    -> std::unordered_map<std::string, std::vector<std::string>> {
  std::unordered_map<std::string, std::vector<std::string>> bounds;
  const auto& names = genericType->getGenericParams();
  const auto& written = genericType->getGenericParamTraitBounds();
  const auto& keys = genericType->getGenericParamTraitBoundKeys();
  for (size_t i = 0; i < names.size() && i < written.size(); ++i) {
    // Keys are recorded with the names; a type made without them names its traits by name.
    bounds[names[i]] =
        i < keys.size() && keys[i].size() == written[i].size() ? keys[i] : written[i];
  }
  return bounds;
}

auto Typechecker::setGenericSignature(Type* genericType,
                                      const std::vector<GenericParamDecl>& genericParams) -> void {
  std::vector<std::string> names;
  std::vector<std::vector<std::string>> traitBounds;
  std::vector<std::vector<std::string>> traitBoundKeys;
  names.reserve(genericParams.size());
  traitBounds.reserve(genericParams.size());
  traitBoundKeys.reserve(genericParams.size());
  for (const GenericParamDecl& param : genericParams) {
    names.push_back(param.name);
    traitBounds.push_back(param.traitBounds);
    std::vector<std::string>& keys = traitBoundKeys.emplace_back();
    for (const std::string& trait : param.traitBounds) {
      keys.push_back(traitKeyOfName(trait));
    }
  }
  genericType->setGenericParams(std::move(names));
  genericType->setGenericParamTraitBounds(std::move(traitBounds));
  genericType->setGenericParamTraitBoundKeys(std::move(traitBoundKeys));
}

auto Typechecker::newStorageSymbol(const std::string& name, Type* type, ValueDeclarationKind kind,
                                   llvm::SMRange span) -> std::unique_ptr<Value> {
  auto symbol = std::make_unique<Value>(name, type);
  symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  symbol->setDeclarationKind(kind);
  symbol->setDeclarationSpan(span);
  symbol->setDeclarationFilePath(mainFilePath);
  return symbol;
}

auto Typechecker::declareParameterSymbols(const std::vector<Parameter*>& params,
                                          const std::vector<Type*>& paramTypes, size_t firstType,
                                          bool /*storesFunctionValues*/, bool warnShadowing) -> void {
  for (size_t i = 0; i < params.size(); ++i) {
    Parameter* param = params[i];
    Type* paramType = paramTypes[firstType + i];
    auto paramSymbol =
        newStorageSymbol(param->name, paramType, ValueDeclarationKind::PARAMETER, param->nameSpan);
    Value* const declared = paramSymbol.get();
    param->setResolvedSymbol(declared);
    if (warnShadowing) {
      warnShadowingFromEnclosing(param->name, param->nameSpan);
    }
    scope->insertSymbol(std::move(paramSymbol));
    if (param->inout) {
      // What the function assigns to it is what the caller's place gets back: assigning it is
      // using it.
      declared->setMutable(true);
      declared->setUsed(true);
    }
  }
}

auto Typechecker::visit(const FuncDecl* node) -> void {
  auto savedGenerics = currentGenericTypes;
  llvm::SaveAndRestore<unsigned> const savedUnsafe(unsafeDepth, 0U);
  // Set for the declaration checkInstantiation asked for, not for functions declared in its body.
  FunctionInstantiation* const instantiation = instantiating;
  SymbolTable* const genericScope = enterGenericParamScope(node->getGenericParamDecls());
  // The bounds of its own type parameters and of its class's or enum's hold in its signature and
  // body: `x.name()` and `inner(x)` for a `T: Named`.
  std::unordered_map<std::string, std::vector<std::string>> bounds;
  if (Type* const owner = currentClassType != nullptr ? currentClassType : currentEnumType) {
    bounds = traitBoundsOf(templateOrSelf(owner));
  }
  for (auto& [name, keys] : traitBoundsOf(node->getGenericParamDecls())) {
    bounds[name] = std::move(keys);
  }
  llvm::SaveAndRestore<decltype(currentGenericParamTraitBounds)> const savedBounds(
      currentGenericParamTraitBounds, std::move(bounds));
  llvm::SaveAndRestore<std::unordered_map<std::string, Type*>> const outerErrorParams(
      currentErrorParams);
  // `throws E` of a function argument: in the template a type parameter of its own (usable as a
  // type in the body, `ThrowingTask<T, E>`); an instantiation has it bound to what the argument
  // throws (`void` for nothing).
  std::vector<GenericParamDecl> errorParamDecls;
  for (const std::string& name : node->getErrorParams()) {
    if (instantiation != nullptr && boundTypeParameters.contains(name)) {
      continue;
    }
    currentErrorParams[name] = cacheType(std::make_unique<Type>(name));
    if (instantiation == nullptr) {
      currentGenericTypes[name] = currentErrorParams[name];
      errorParamDecls.push_back(GenericParamDecl{.name = name});
    }
  }
  if (!errorParamDecls.empty()) {
    insertGenericParamSymbols(scope, errorParamDecls, currentGenericTypes, mainFilePath);
  }
  instantiating = nullptr;
  if (instantiation == nullptr) {
    node->setGenericScope(genericScope);
  }
  if (node->getIsStatic() && node->getName() == "new") {
    throw TypeCheckError(node->getNameSpan(), "Constructor `new` cannot be declared `static`");
  }
  // A signature error is reported, and the part it concerns becomes `any`, so the function is
  // still declared: otherwise every call reported "Function not found" (and a method's error
  // dropped its whole class) on top of the real error.
  bool signatureHadError = false;
  auto reportSignatureError = [this, &signatureHadError](const TypeCheckError& err) {
    signatureHadError = true;
    recoverFromTypeError(err);
  };
  auto typeOrAnyOnError = [this, &reportSignatureError](const TypeExpr* typeExpr) -> Type* {
    try {
      return resolveType(typeExpr);
    } catch (const TypeCheckError& err) {
      reportSignatureError(err);
      return types.primitive(BaseType::TY_ANY);
    }
  };
  Type* returnType = wrapReturnTypeIfNominal(typeOrAnyOnError(node->getReturnType()));
  // The class or enum this function is a method of (null for a free function).
  Type* const memberOwner = currentClassType != nullptr ? currentClassType : currentEnumType;
  std::vector<std::unique_ptr<Field>> paramFields;
  std::vector<Type*> paramTypes;
  if (memberOwner != nullptr && !node->getIsStatic()) {
    Type* selfType = currentClassType != nullptr ? types.pointerTo(currentClassType) : memberOwner;
    paramFields.push_back(std::make_unique<Field>("self", selfType));
    paramTypes.push_back(selfType);
  }
  size_t const paramOffset = paramTypes.size();
  validateParameterDefaultOrdering(node->getSpan(), node->getParameters());
  for (Parameter* param : node->getParameters()) {
    Type* nominalParamType = nullptr;
    if (param->type != nullptr) {
      nominalParamType = typeOrAnyOnError(param->type.get());
    }
    if (Type* element = param->variadic ? getStdListElementType(nominalParamType) : nullptr;
        element != nullptr && element->is(BaseType::TY_GENERIC) && element->isPack()) {
      reportSignatureError(TypeCheckError(
          param->type->getSpan(),
          "A pack parameter (`{}: {}...`) is only allowed on a lambda; a named function takes "
          "the pack's values as a function value (`f: func({}...) -> R`)",
          param->name, element->getGenericName(), element->getGenericName()));
    }
    Type* defaultType = nullptr;
    // With the type written out, the default is checked in the definition pass, when everything
    // the file declares later (`s: Shape = Shape(2)` before `class Shape`) is known.
    bool const deferDefault =
        declarationPass && param->defaultVal != nullptr && nominalParamType != nullptr;
    if (param->defaultVal != nullptr && !deferDefault) {
      try {
        if (nominalParamType != nullptr) {
          defaultType = visitExprWithExpectedType(param->defaultVal.get(), nominalParamType).type;
        } else {
          defaultType = evalExpr(param->defaultVal.get()).type;
          nominalParamType = defaultType;
        }
      } catch (const TypeCheckError& err) {
        reportSignatureError(err);
        nominalParamType =
            nominalParamType != nullptr ? nominalParamType : types.primitive(BaseType::TY_ANY);
      }
    } else if (nominalParamType == nullptr) {
      throw TypeCheckError(node->getSpan(), "Parameter {} has no type and no default value",
                           param->name);
    }
    Type* paramType = typeAsPtrIfClassForOverload(nominalParamType);
    if (defaultType != nullptr && !isLosslesslyAssignableTo(defaultType, paramType)) {
      reportSignatureError(TypeCheckError(
          param->defaultVal->getSpan(),
          "Default value type {} is not assignable to parameter type {}{}", defaultType->toString(),
          paramType->toString(), notAssignableHint(defaultType, paramType)));
    }
    // `x: inout T`: in the body `x` is a `T`; callers see `inout T`, which only `&place` gives.
    paramTypes.push_back(paramType);
    paramFields.push_back(
        parameterField(param, param->inout ? types.inoutOf(paramType) : paramType));
  }
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(returnType);
  funcType->setVarArgs(node->getVarArgs());
  funcType->setVariadic(node->takesVariadic());
  if (instantiation != nullptr && node->getResolvedSymbol() != nullptr) {
    // An instantiation throws what its template does, with the type arguments bound.
    funcType->setThrowsSpec(substituteThrowsSpec(
        node->getResolvedSymbol()->getType()->getThrowsSpec(), boundTypeParameters));
  } else if (declarationPass) {
    try {
      funcType->setThrowsSpec(functionThrowsSpec(node));
    } catch (const TypeCheckError& err) {
      reportSignatureError(err);
      funcType->setThrowsSpec(declaredThrowsSpec(true, nullptr, false));
    }
  }
  Type* funcTypePtr = cacheType(std::move(funcType));
  if (instantiation == nullptr) {
    setGenericSignature(funcTypePtr, node->getGenericParamDecls());
  }
  SymbolTable* insertScope =
      currentMethodInsertScope != nullptr ? currentMethodInsertScope : scope->getParent();
  Value* funcSymbol = declarationPass ? nullptr : node->getResolvedSymbol();
  if (instantiation != nullptr) {
    // An instantiation is a function of its own, which no scope names: callers reach it
    // through the template and the type arguments.
    const Value* declared = node->getResolvedSymbol();
    auto instantiated = std::make_unique<Value>(node->getName(), funcTypePtr);
    instantiated->setCategory(ValueCategory::CALLABLE_SYMBOL);
    if (declared != nullptr) {
      instantiated->setDeclarationKind(declared->getDeclarationKind());
      instantiated->setExported(declared->isExported());
      instantiated->setPrivateMember(declared->isPrivateMember());
      instantiated->setDeclarationSpan(declared->getDeclarationSpan());
      instantiated->setDeclarationFilePath(declared->getDeclarationFilePath());
    }
    if (memberOwner != nullptr) {
      instantiated->setMemberDeclaredInClass(memberOwner);
    }
    instantiated->setStaticMethod(node->getIsStatic());
    instantiated->setAttributes(node->getAttributes());
    instantiated->setBodyScope(scope->createChildBlock());
    {
      llvm::SaveAndRestore<SymbolTable*> const inBody(scope, instantiated->getBodyScope());
      declareParameterSymbols(node->getParameters(), paramTypes, paramOffset, true, false);
    }
    funcSymbol = instantiated.get();
    instantiation->symbol = funcSymbol;
    instantiatedFunctions.push_back(std::move(instantiated));
  } else if (funcSymbol == nullptr) {
    funcSymbol = insertScope->lookupFunction(node->getName(), paramTypes,
                                             FunctionLookupKind::OVERLOAD_IDENTITY, nullptr,
                                             nullptr, node->getGenericParams().size());
    // Same name and parameters is not the same function when another class (or none) declares
    // it: a free `make(v: int)` beside a `static func make(v: int)` is a separate function.
    Type* const foundOwner =
        funcSymbol != nullptr ? funcSymbol->getMemberDeclaredInClass() : nullptr;
    if (funcSymbol != nullptr && ((memberOwner == nullptr) != (foundOwner == nullptr) ||
                                  (memberOwner != nullptr && !foundOwner->isEqual(memberOwner)))) {
      funcSymbol = nullptr;
    }
  }

  if (declarationPass && instantiation == nullptr) {
    rejectDuplicateFunction(node, funcTypePtr, funcSymbol, insertScope);
    // This exact overload (a lookup could find a same-signature function of another owner).
    if (funcSymbol == nullptr) {
      auto declaredFunc = std::make_unique<Value>(node->getName(), funcTypePtr);
      declaredFunc->setCategory(ValueCategory::CALLABLE_SYMBOL);
      funcSymbol = declaredFunc.get();
      insertScope->insertSymbol(std::move(declaredFunc));
    } else {
      funcSymbol->setType(funcTypePtr);
    }
    funcSymbol->setDeclarationKind(memberOwner != nullptr ? ValueDeclarationKind::METHOD
                                                          : ValueDeclarationKind::FUNCTION);
    funcSymbol->setExported(memberOwner != nullptr ? currentClassExported : node->isExported());
    if (memberOwner != nullptr) {
      funcSymbol->setPrivateMember(node->getIsPrivate());
      funcSymbol->setMemberDeclaredInClass(memberOwner);
    }
    funcSymbol->setStaticMethod(node->getIsStatic());
    funcSymbol->setAttributes(node->getAttributes());
    funcSymbol->setDeclarationSpan(node->getNameSpan());
    funcSymbol->setDeclarationFilePath(mainFilePath);
    funcSymbol->setFunctionDeclaration(node);
    node->setResolvedSymbol(funcSymbol);
    if (signatureHadError) {
      functionsWithSignatureErrors.insert(funcSymbol);
    }
    if (funcSymbol->getBodyScope() == nullptr) {
      SymbolTable* child = scope->createChildBlock();
      funcSymbol->setBodyScope(child);
      llvm::SaveAndRestore<SymbolTable*> const inBody(scope, child);
      declareParameterSymbols(node->getParameters(), paramTypes, paramOffset, true, true);
    }
  } else {
    currentFunction = funcSymbol;
    if (currentFunction == nullptr) {
      throw TypeCheckError(node->getSpan(), "Function not found during definition pass: {}",
                           node->getName());
    }
    if (instantiation == nullptr) {
      node->setResolvedSymbol(currentFunction);
    }
    scope = currentFunction->getBodyScope();
    functionScopeStack.push_back(scope);
    inTopLevel = false;
    // A function whose code comes from its module's object: its body is neither generated nor
    // checked (generic code is instantiated by the program, so it is).
    bool const skipBody =
        node->isBodySkipped() || (skipsOwnBodies && node->getBody() != nullptr &&
                                  instantiation == nullptr && currentGenericTypes.empty());
    if (skipBody) {
      skippedFunctionBodies = true;
    }
    // With a broken signature the body would only repeat errors about the `any` stand-ins.
    bool const checkBody = !skipBody && node->getBody() != nullptr &&
                           !functionsWithSignatureErrors.contains(currentFunction);
    if (checkBody) {
      const std::shared_ptr<ThrowsSpec>& throwsSpec = currentFunction->getType()->getThrowsSpec();
      if (throwsSpec != nullptr && instantiation == nullptr) {
        checkDeclaredErrorsAreErrors(node, *throwsSpec);
      }
      size_t const throwScope =
          enterThrowScope(ThrowScope::Kind::FUNCTION, throwsSpec, node->getName());
      llvm::scope_exit const leaveScope([this, throwScope] { (void) leaveThrowScope(throwScope); });
      llvm::SaveAndRestore<unsigned> const notCovered(tryDepth, 0U);
      llvm::SaveAndRestore<bool> const failable(inFailableConstructor, node->isFailable());
      visit(node->getBody());
      if (throwsSpec != nullptr && throwsSpec->inferred && instantiation == nullptr) {
        inferredThrows.push_back(
            InferredThrows{.spec = throwsSpec, .sites = leaveThrowScope(throwScope)});
      }
      checkUnusedBindingsInScope(scope);
    }
    Type* funcReturnType = currentFunction->getType()->getReturnType();
    if (checkBody && funcReturnType != nullptr && !funcReturnType->is(BaseType::TY_VOID) &&
        !blockAlwaysReturns(node->getBody())) {
      throw TypeCheckError(node->getSpan(), "Non-void function may reach end without returning");
    }
    scope = scope->getParent();
    currentFunction = nullptr;
    functionScopeStack.pop_back();
    inTopLevel = true;
  }
  scope = scope->getParent(); // pop generics scope so generic param names are not visible to outer
                              // lookups
  currentGenericTypes = std::move(savedGenerics);
}

auto Typechecker::parameterField(const Parameter* param, Type* paramType)
    -> std::unique_ptr<Field> {
  // A parameter with a default carries a placeholder default value: calls may omit it.
  return std::make_unique<Field>(param->name, paramType,
                                 param->defaultVal != nullptr ? std::make_unique<Value>(paramType)
                                                              : nullptr);
}

auto Typechecker::visit(const ExternFuncDecl* node) -> void {
  if (!declarationPass) {
    return;
  }
  auto savedGenerics = currentGenericTypes;
  node->setGenericScope(enterGenericParamScope(node->getGenericParamDecls()));
  Type* returnType = wrapReturnTypeIfNominal(resolveType(node->getReturnType()));
  std::vector<std::unique_ptr<Field>> paramFields;
  std::vector<Type*> paramTypes;
  validateParameterDefaultOrdering(node->getSpan(), node->getParameters());
  for (Parameter* param : node->getParameters()) {
    Type* nominalParamType = nullptr;
    if (param->type != nullptr) {
      nominalParamType = resolveType(param->type.get());
    }
    Type* defaultType = nullptr;
    if (param->defaultVal != nullptr) {
      if (nominalParamType != nullptr) {
        // Match codegen: extern params use pointer-to-class; defaults must check against that type
        // so overload resolution agrees with how the function is called.
        defaultType =
            visitExprWithExpectedType(param->defaultVal.get(),
                                      typeAsPtrIfClassForOverload(nominalParamType))
                .type;
      } else {
        defaultType = evalExpr(param->defaultVal.get()).type;
        nominalParamType = defaultType;
      }
    } else if (nominalParamType == nullptr) {
      throw TypeCheckError(node->getSpan(), "Parameter {} has no type and no default value",
                           param->name);
    }
    Type* paramType = typeAsPtrIfClassForOverload(nominalParamType);
    if (param->defaultVal != nullptr && !isLosslesslyAssignableTo(defaultType, paramType)) {
      throw TypeCheckError(param->defaultVal->getSpan(),
                           "Default value type {} is not assignable to parameter type {}{}",
                           defaultType->toString(), paramType->toString(),
                           notAssignableHint(defaultType, paramType));
    }
    paramTypes.push_back(paramType);
    paramFields.push_back(parameterField(param, paramType));
  }
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(returnType);
  funcType->setVarArgs(node->getVarArgs());
  Type* funcTypePtr = cacheType(std::move(funcType));
  setGenericSignature(funcTypePtr, node->getGenericParamDecls());
  // Declared in the enclosing scope, not the generics scope.
  SymbolTable* const enclosing = scope->getParent();
  Value* declared = enclosing->lookupFunction(node->getName(), paramTypes);
  bool const isNew = declared == nullptr;
  if (isNew) {
    auto funcSymbol = std::make_unique<Value>(node->getName(), funcTypePtr);
    funcSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
    declared = funcSymbol.get();
    enclosing->insertSymbol(std::move(funcSymbol));
  } else {
    declared->setType(funcTypePtr);
  }
  declared->setDeclarationKind(ValueDeclarationKind::FUNCTION);
  declared->setExported(node->isExported());
  declared->setDeclarationSpan(node->getNameSpan());
  declared->setDeclarationFilePath(mainFilePath);
  declared->setExternDeclaration(node);
  if (Value* existingFunc =
          isNew ? enclosing->lookupFunction(node->getName(), paramTypes) : declared) {
    node->setResolvedSymbol(existingFunc);
    if (existingFunc->getBodyScope() == nullptr) {
      SymbolTable* child = scope->createChildBlock();
      existingFunc->setBodyScope(child);
      llvm::SaveAndRestore<SymbolTable*> const inBody(scope, child);
      declareParameterSymbols(node->getParameters(), paramTypes, 0, false, false);
    }
  }
  scope = enclosing; // pop generics scope
  currentGenericTypes = std::move(savedGenerics);
}

auto Typechecker::compoundToBinaryOp(TokenType op) -> std::optional<TokenType> {
  switch (op) {
  case TokenType::PLUS_EQUAL:
    return TokenType::PLUS;
  case TokenType::MINUS_EQUAL:
    return TokenType::MINUS;
  case TokenType::STAR_EQUAL:
    return TokenType::STAR;
  case TokenType::SLASH_EQUAL:
    return TokenType::SLASH;
  case TokenType::MOD_EQUAL:
    return TokenType::MOD;
  case TokenType::POWER_EQUAL:
    return TokenType::POWER;
  case TokenType::AMPERSAND_EQUAL:
    return TokenType::AMPERSAND;
  case TokenType::PIPE_EQUAL:
    return TokenType::PIPE;
  case TokenType::XOR_EQUAL:
    return TokenType::XOR;
  case TokenType::SHIFT_LEFT_EQUAL:
    return TokenType::SHIFT_LEFT;
  case TokenType::SHIFT_RIGHT_EQUAL:
    return TokenType::SHIFT_RIGHT;
  default:
    return std::nullopt;
  }
}

void Typechecker::validateNullCoalesceAssignment(const Assignment* node, Type* targetType,
                                                 Type* rhsType, std::string_view targetKind) {
  Type* payloadType = getOptionalPayloadType(targetType);
  if (payloadType == nullptr) {
    throw TypeCheckError(node->getSpan(),
                         "Null-coalescing assignment requires {} to have an "
                         "optional type",
                         targetKind);
  }
  if (rhsType == nullptr || !isAssignableTo(rhsType, payloadType) ||
      isLossyImplicitConversion(rhsType, payloadType)) {
    throw TypeCheckError(node->getSpan(),
                         "Null-coalescing assignment value type {} is not assignable to {} "
                         "optional payload type {}",
                         rhsType != nullptr ? rhsType->toString() : "void", targetKind,
                         payloadType->toString());
  }
}

auto Typechecker::checkAssignmentToStorage(const Assignment* node, const Expression* rhs,
                                           Type* targetType, const AssignmentTarget& target)
    -> Type* {
  TokenType const assignOp = node->getOperator();
  std::optional<TokenType> const binaryOp = compoundToBinaryOp(assignOp);
  Type* rhsExpectedType = targetType;
  if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
    rhsExpectedType = getOptionalPayloadType(targetType);
    if (rhsExpectedType == nullptr && !target.variableName.empty()) {
      throw TypeCheckError(node->getSpan(),
                           "Null-coalescing assignment requires variable {} to have an optional "
                           "type",
                           target.variableName);
    }
    if (rhsExpectedType == nullptr) {
      throw TypeCheckError(node->getSpan(), std::string(target.notOptionalMessage));
    }
  }
  Type* rhsType = visitExprWithExpectedType(rhs, rhsExpectedType).type;
  if (binaryOp.has_value()) {
    Value* binOverload = nullptr;
    Type* resultType =
        typecheckBinaryOpResult(*binaryOp, targetType, rhsType, node->getSpan(), &binOverload);
    node->setOperatorMethod(binOverload);
    if (!isLosslesslyAssignableTo(resultType, targetType)) {
      throw TypeCheckError(
          node->getSpan(), "Compound assignment result type {} is not assignable to {} {}",
          resultType->toString(), target.compoundDescription, targetType->toString());
    }
  } else if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
    validateNullCoalesceAssignment(node, targetType, rhsType, target.kind);
  } else if (assignOp != TokenType::EQUAL) {
    throw TypeCheckError(node->getSpan(), "Unsupported assignment operator: {}",
                         NAMEOF_ENUM(assignOp));
  } else if (!isLosslesslyAssignableTo(rhsType, targetType)) {
    throw TypeCheckError(node->getSpan(), "Cannot assign type {} {} {}{}",
                         rhsType != nullptr ? rhsType->toString() : "void", target.description,
                         targetType->toString(), notAssignableHint(rhsType, targetType));
  }
  return rhsType;
}

auto Typechecker::visit(const Assignment* node) -> void {
  if (node->assignsSeveral()) {
    checkParallelAssignment(node);
    return;
  }
  checkAssignment(node, node->getLeftHandSide(), node->getRightHandSide());
  // `total += x` through an operator that throws, `a[i] = v` through a `[]=` that does.
  const auto* subscript = llvm::dyn_cast<SubscriptOp>(node->getLeftHandSide());
  for (const Value* method :
       {static_cast<const Value*>(node->getOperatorMethod()),
        static_cast<const Value*>(subscript != nullptr ? subscript->getSetterMethod() : nullptr)}) {
    noteAssignmentMayThrow(node, method);
  }
}

auto Typechecker::checkParallelAssignment(const Assignment* node) -> void {
  // `a, b = b, a`: the values make a tuple, evaluated first; each target is then assigned from
  // a hidden variable holding its value, as `target = value` would be.
  std::vector<Expression*> const targets = node->getTargets();
  Type* valuesType = visitExprWithExpectedType(node->getRightHandSide(), nullptr).type;
  std::vector<Field*> const values = valuesType != nullptr && valuesType->is(BaseType::TY_TUPLE)
                                         ? valuesType->getFields()
                                         : std::vector<Field*>{};
  if (values.size() != targets.size()) {
    throw TypeCheckError(node->getRightHandSide()->getSpan(),
                         "Assigning to {} targets needs {} values (or a tuple of {}), got {}",
                         targets.size(), targets.size(), targets.size(),
                         valuesType != nullptr ? valuesType->toString() : "void");
  }
  SymbolTable* valueScope = scope->createChildBlock();
  llvm::SaveAndRestore<SymbolTable*> const outerScope(scope, valueScope);
  std::vector<Literal*> const valueNames = node->getValueNames();
  for (size_t i = 0; i < targets.size(); ++i) {
    auto value = std::make_unique<Value>(valueNames[i]->getValue(), values[i]->type,
                                         SymbolState::INITIALIZED);
    value->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    value->setMutable(false);
    valueScope->insertSymbol(std::move(value));
    checkAssignment(node, targets[i], valueNames[i]);
  }
}

auto Typechecker::checkAssignment(const Assignment* node, Expression* lhs, const Expression* rhs)
    -> void {
  node->setOperatorMethod(nullptr);
  const auto* const subscriptTarget = llvm::dyn_cast_if_present<SubscriptOp>(lhs);
  if (subscriptTarget != nullptr) {
    subscriptTarget->setSetterMethod(nullptr);
  }
  TokenType assignOp = node->getOperator();
  std::optional<TokenType> binaryOp = compoundToBinaryOp(assignOp);

  if (auto* lit = llvm::dyn_cast_if_present<Literal>(lhs)) {
    Value* sym = scope->lookupValue(lit->getValue());
    if (sym == nullptr) {
      throw TypeCheckError(node->getSpan(), "Variable not found: {}", lit->getValue());
    }
    if (!sym->getMutability()) {
      throw TypeCheckError(node->getSpan(), "Cannot assign to immutable variable {}",
                           lit->getValue());
    }
    // A top-level variable assigned inside a function or lambda lives in module storage, as when
    // it is read there.
    noteModuleVariableUse(lit->getValue(), sym);
    // An enclosing function's variable assigned inside a lambda is captured (the lambda writes
    // the variable's shared box, see Value::needsSharedBox).
    if (binaryOp.has_value()) {
      markValueRead(sym);
    }
    if (Value* shadow = lambdaCaptureShadowFor(sym, lit->getValue(), node->getSpan())) {
      sym = shadow;
    }
    sym->getCaptureOrigin()->setReassigned(true);
    lit->setResolvedSymbol(sym);
    Type* rhsType = checkAssignmentToStorage(node, rhs, sym->getType(),
                                             {.kind = "variable",
                                              .description = "to variable of type",
                                              .compoundDescription = "variable of type",
                                              .variableName = lit->getValue()});
    invalidateUnionNarrowingForSymbol(sym);
    narrowAfterAssignment(lit->getValue(), sym, assignOp, rhsType);
    return;
  }
  if (auto* dotLhs = llvm::dyn_cast_if_present<DotOp>(lhs);
      dotLhs != nullptr && isPointeeAccess(dotLhs)) {
    // `p.pointee = v`.
    checkStoreThroughPointer(node, rhs, dotLhs->getLeft(), dotLhs->getSpan());
    return;
  }
  if (auto* dotLhs = llvm::dyn_cast_if_present<DotOp>(lhs)) {
    // `module.name = v` on a module's exported `let`.
    auto* leftLit = llvm::dyn_cast_if_present<Literal>(dotLhs->getLeft());
    auto* rightLit = llvm::dyn_cast_if_present<Literal>(dotLhs->getRight());
    auto aliasIt = leftLit != nullptr && leftLit->getType() == TokenType::IDENTIFIER
                       ? importAliasToPath.find(leftLit->getValue())
                       : importAliasToPath.end();
    if (aliasIt != importAliasToPath.end() && rightLit != nullptr &&
        rightLit->getType() == TokenType::IDENTIFIER) {
      SymbolTable* imp = getOrTypecheckImport(aliasIt->second);
      Value* globalSym = imp != nullptr ? imp->lookup(rightLit->getValue()) : nullptr;
      if (globalSym != nullptr &&
          globalSym->getDeclarationKind() == ValueDeclarationKind::VARIABLE &&
          globalSym->isExported() && !globalSym->getMutability()) {
        throw TypeCheckError(node->getSpan(), "Cannot assign to immutable variable {}",
                             rightLit->getValue());
      }
    }
    Type* lhsType = evalExpr(lhs).type;
    rejectImmutableFieldAssignment(node, dotLhs);
    Type* targetType = assignmentStorageTypeForDotLhs(dotLhs, lhsType);
    (void) checkAssignmentToStorage(node, rhs, targetType,
                                    {.kind = "field",
                                     .description = "to field of type",
                                     .compoundDescription = "field of type",
                                     .notOptionalMessage = "Null-coalescing assignment requires "
                                                           "field target to have an optional "
                                                           "type"});
    invalidateUnionNarrowingForSymbol(rootStorageSymbolForAssignmentLhs(lhs));
    markStorageRootReassigned(lhs);
    return;
  }
  if (auto* subscript = llvm::dyn_cast_if_present<SubscriptOp>(lhs)) {
    if (auto* baseLit = llvm::dyn_cast_if_present<Literal>(subscript->getLeft())) {
      Value* sym = scope->lookupValue(baseLit->getValue());
      // A `let` pointer still points where it did when `p[i] = v` stores through it.
      bool const pointer = sym != nullptr && sym->getType() != nullptr &&
                           sym->getType()->is(BaseType::TY_PTR) && sym->getType()->isRawPointer();
      if (!pointer && bindingForbidsContentMutation(sym)) {
        throw TypeCheckError(node->getSpan(), "Cannot assign through immutable variable {}",
                             baseLit->getValue());
      }
    }
    Type* baseType = evalExpr(subscript->getLeft()).type;
    Type* indexType = evalExpr(subscript->getIndex()).type;
    if (baseType != nullptr && baseType->is(BaseType::TY_PTR) && baseType->isRawPointer()) {
      // `p[i] = v`: the i-th value from where `p` points.
      if (indexType == nullptr || !indexType->is(BaseType::TY_INT)) {
        throw TypeCheckError(subscript->getIndex()->getSpan(), "Pointer index must be int, got {}",
                             indexType != nullptr ? indexType->toString() : "unknown");
      }
      checkStoreThroughPointer(node, rhs, subscript->getLeft(), subscript->getSpan());
      return;
    }
    if (baseType != nullptr && baseType->is(BaseType::TY_ARRAY) &&
        baseType->getElementType() != nullptr) {
      (void) evalExpr(lhs);
      (void) checkAssignmentToStorage(node, rhs, baseType->getElementType(),
                                      {.kind = "list element",
                                       .description = "to list element of type",
                                       .compoundDescription = "list element type",
                                       .notOptionalMessage = "Null-coalescing assignment requires "
                                                             "list element type to be optional"});
      invalidateUnionNarrowingForSymbol(rootStorageSymbolForAssignmentLhs(lhs));
      markStorageRootReassigned(lhs);
      return;
    }

    // A user-defined `operator []` / `operator []=`.
    auto requireGetter = [&]() -> Type* {
      Type* lhsType = resolveMethodReturnType(
          baseType, std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexType}, node->getSpan());
      if (lhsType == nullptr) {
        throw TypeCheckError(node->getSpan(), "Operator [] not found for assignment target");
      }
      return lhsType;
    };
    auto hasSetter = [&](Type* valueType) {
      ResolvedMethodCallInfo info = resolveMethodWithTraitEnv(
          baseType, std::string{OperatorUtils::SUBSCRIPT_SET_NAME}, {indexType, valueType},
          node->getSpan());
      if (subscriptTarget != nullptr) {
        subscriptTarget->setSetterMethod(info.returnType != nullptr ? info.method : nullptr);
      }
      return info.returnType != nullptr;
    };
    bool setterFound = true;
    if (binaryOp.has_value()) {
      Type* lhsType = requireGetter();
      Type* rhsType = visitExprWithExpectedType(rhs, lhsType).type;
      Value* binOverload = nullptr;
      Type* resultType =
          typecheckBinaryOpResult(*binaryOp, lhsType, rhsType, node->getSpan(), &binOverload);
      node->setOperatorMethod(binOverload);
      setterFound = hasSetter(resultType);
    } else if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
      Type* lhsType = requireGetter();
      Type* payloadType = getOptionalPayloadType(lhsType);
      if (payloadType == nullptr) {
        throw TypeCheckError(node->getSpan(),
                             "Null-coalescing assignment requires subscript target to have an "
                             "optional type");
      }
      Type* rhsType = visitExprWithExpectedType(rhs, payloadType).type;
      validateNullCoalesceAssignment(node, lhsType, rhsType, "subscript target");
      auto setterAccepts = [&](Type* valueType) {
        try {
          return hasSetter(valueType);
        } catch (const TypeCheckError&) {
          return false;
        }
      };
      setterFound = setterAccepts(rhsType) || setterAccepts(lhsType);
    } else if (assignOp != TokenType::EQUAL) {
      throw TypeCheckError(node->getSpan(), "Unsupported assignment operator: {}",
                           NAMEOF_ENUM(assignOp));
    } else {
      // `counts["a"] = 2` for a `dict<str, uint8>`: a number literal takes the element type, which
      // is what `[]` returns when the type has one.
      Type* elementType = nullptr;
      if (numericLiteralOf(rhs) != nullptr) {
        try {
          elementType =
              resolveMethodReturnType(baseType, std::string{OperatorUtils::SUBSCRIPT_GET_NAME},
                                      {indexType}, node->getSpan());
        } catch (const TypeCheckError&) {
          elementType = nullptr;
        }
      }
      // `doc["tags"] = ["a", 1]` with `operator []=(key: str, item: JsonValue)`: a list or dict
      // literal takes a setter's value type when it fits none as written.
      bool typed = false;
      Type* rhsType = nullptr;
      if (llvm::isa_and_present<ListLiteral, DictLiteral>(rhs)) {
        try {
          rhsType = visitExprWithExpectedType(rhs, elementType).type;
          typed = hasSetter(rhsType);
        } catch (const TypeCheckError&) {
          typed = false;
        }
        Type* receiver = templateOrSelf(pointeeOrSelf(baseType));
        for (Value* setter :
             typed ? std::vector<Value*>{}
                   : methodsNamed(std::string{OperatorUtils::SUBSCRIPT_SET_NAME}, receiver)) {
          std::vector<Field*> const params = setter->getType()->getFields();
          if (params.size() != 3U || params[2]->type == nullptr) {
            continue;
          }
          try {
            rhsType = visitExprWithExpectedType(rhs, params[2]->type).type;
          } catch (const TypeCheckError&) {
            continue;
          }
          if (hasSetter(rhsType)) {
            typed = true;
            break;
          }
        }
      }
      if (!typed) {
        rhsType = visitExprWithExpectedType(rhs, elementType).type;
      }
      setterFound = hasSetter(rhsType);
    }
    if (!setterFound) {
      throw TypeCheckError(node->getSpan(), "Operator []= not found for assignment target");
    }
    invalidateUnionNarrowingForSymbol(rootStorageSymbolForAssignmentLhs(lhs));
    return;
  }
  if (auto* deref = llvm::dyn_cast_if_present<UnaryOp>(lhs);
      deref != nullptr && deref->getOperator() == TokenType::STAR) {
    typecheckStoreThroughPointer(node, rhs, deref);
    return;
  }
  throw TypeCheckError(node->getSpan(), "Invalid assignment target");
}

auto Typechecker::rejectImmutableFieldAssignment(const Assignment* node, const DotOp* lhs) const
    -> void {
  auto* rightLit = llvm::dyn_cast_if_present<Literal>(lhs->getRight());
  Value* field = rightLit != nullptr ? rightLit->getResolvedSymbol() : nullptr;
  if (field == nullptr || field->getDeclarationKind() != ValueDeclarationKind::PROPERTY ||
      field->getMutability()) {
    return;
  }
  Type* owner = field->getMemberDeclaredInClass();
  Field* staticField =
      owner != nullptr ? TypeUtils::findStaticFieldInClass(owner, rightLit->getValue()) : nullptr;
  if (staticField != nullptr && staticField->getDeclarationSymbol() == field) {
    throw TypeCheckError(node->getSpan(),
                         "Cannot assign to immutable static field {}: it gets its value where it "
                         "is declared",
                         rightLit->getValue());
  }
  // A `let` field gets its value once: from its default, or from a constructor of its class
  // through `self` (not from a lambda written there, which may run later).
  auto* receiver = llvm::dyn_cast_if_present<Literal>(lhs->getLeft());
  bool const inConstructor = currentClassType != nullptr && currentFunction != nullptr &&
                             currentFunction->getName() == "new";
  if (inConstructor && receiver != nullptr && receiver->getType() == TokenType::IDENTIFIER &&
      receiver->getValue() == "self") {
    return;
  }
  throw TypeCheckError(node->getSpan(),
                       "Cannot assign to immutable field {}: a `let` field can only be set by "
                       "its class's constructor, through `self`",
                       rightLit->getValue());
}

auto Typechecker::typecheckStoreThroughPointer(const Assignment* node, const Expression* rhs,
                                               const UnaryOp* deref) -> void {
  checkStoreThroughPointer(node, rhs, deref->getExpression(), deref->getSpan());
}

auto Typechecker::checkStoreThroughPointer(const Assignment* node, const Expression* rhs,
                                           const Expression* pointer, llvm::SMRange span)
    -> void {
  Type* pointerType = evalExpr(pointer).type;
  if (pointerType == nullptr || !pointerType->is(BaseType::TY_PTR) ||
      !pointerType->isRawPointer()) {
    throw TypeCheckError(span, "Storing through a pointer requires a `Pointer<T>`, got {}",
                         pointerType != nullptr ? pointerType->toString() : "void");
  }
  requireUnsafe(span, "Writing through a pointer");
  // Raw memory holds plain values: a managed value (str, list, class, ...) stored there would
  // escape reference counting.
  Type* targetType = pointerType->getElementType();
  bool const plainPointee = targetType->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT,
                                                 BaseType::TY_FLOAT32, BaseType::TY_BOOL}) ||
                            targetType->isRawPointer();
  if (!plainPointee) {
    throw TypeCheckError(span,
                         "Cannot store through a pointer to {}: only integer, float, bool and "
                         "pointer values can be stored through a pointer",
                         targetType->toString());
  }
  if (node->getOperator() == TokenType::NULL_COALESCE_EQUAL) {
    throw TypeCheckError(node->getSpan(),
                         "Null-coalescing assignment requires an optional target, got {}",
                         targetType->toString());
  }
  (void) checkAssignmentToStorage(
      node, rhs, targetType,
      {.description = "through a pointer to", .compoundDescription = "pointee type"});
}

// Break targets are not tracked here; codegen enforces them.
auto Typechecker::visit(const Break* /*node*/) -> void {}

auto Typechecker::visit(const Continue* /*node*/) -> void {}

auto Typechecker::visit(const Return* node) -> void {
  if (currentFunction == nullptr) {
    throw TypeCheckError(node->getSpan(), "Return not allowed outside function");
  }
  Type* expected = currentFunction->getType()->getReturnType();
  // `return null` in a `func new?`: no object.
  if (const auto* nil = llvm::dyn_cast_if_present<Literal>(node->getValue());
      inFailableConstructor && lambdaStack.empty() && nil != nullptr &&
      nil->getType() == TokenType::NIL) {
    (void) evalExpr(nil);
    return;
  }
  if (node->getValue() == nullptr) {
    if (expected == nullptr || !expected->is(BaseType::TY_VOID)) {
      throw TypeCheckError(node->getSpan(), "Return type does not match: expected {}, got void",
                           expected != nullptr ? expected->toString() : "?");
    }
    return;
  }
  Type* actual = visitExprWithExpectedType(node->getValue(), expected).type;
  if (!isLosslesslyAssignableTo(actual, expected)) {
    throw TypeCheckError(node->getSpan(), "Return type does not match: expected {}, got {}{}",
                         expected->toString(), actual->toString(),
                         notAssignableHint(actual, expected));
  }
}

auto Typechecker::visit(const Defer* node) -> void { checkStmt(node->getStatement()); }

auto Typechecker::visit(const UnimplementedStatement* node) -> void {
  emitWarning(node->getSpan(), std::string("Unimplemented: ") + node->getMessage());
  throw TypeCheckError(node->getSpan(), "{}", node->getMessage());
}

auto Typechecker::visit(const ExpressionStatement* node) -> void {
  if (const auto* tryExpr = llvm::dyn_cast<TryExpr>(node->getExpression())) {
    tryExpr->setValueDiscarded(!node->isProgramResult());
  }
  ExprResult const value = evalExpr(node->getExpression());
  if (node->isProgramResult()) {
    checkProgramResult(node, value.type);
    return;
  }
  noteUnusedResult(node);
}

auto Typechecker::checkProgramResult(const ExpressionStatement* node, Type* type) -> void {
  // A module's top-level code runs when it is imported, so only the program's own file can say
  // where the program starts. A sub-typechecker for an import has no registry of its own.
  if (ownedProgramImports == nullptr) {
    throw TypeCheckError(node->getSpan(),
                         "`@main` marks where the program starts, so it belongs in the program's "
                         "own file, not in an imported module");
  }
  if (type != nullptr && !type->isOneOf({BaseType::TY_INT, BaseType::TY_VOID})) {
    throw TypeCheckError(node->getSpan(),
                         "A `@main` function returns the program's exit code, an `int`, or "
                         "nothing; this one returns `{}`",
                         callDiagnosticTypeName(type));
  }
}

auto Typechecker::visit(const LambdaExpr* node) -> ExprResult {
  auto savedGenerics = currentGenericTypes;
  SymbolTable* const enclosing = scope;
  // checkLambdaInstantiation bound this lambda's type parameters: it is a concrete lambda.
  bool const generic = !node->getGenericParamDecls().empty() && instantiatingLambda != node;
  if (generic) {
    genericLambdaContexts[node] = GenericLambdaContext{
        .scope = scope,
        .function = currentFunction,
        .functionScopes = functionScopeStack,
        .lambdas = lambdaStack,
        .inTopLevel = inTopLevel,
        .classType = currentClassType,
        .enumType = currentEnumType,
        .genericTypes = currentGenericTypes,
        .traitBounds = currentGenericParamTraitBounds,
        .boundTypeParameters = boundTypeParameters,
        .unsafeDepth = unsafeDepth,
    };
    enterGenericParamScope(node->getGenericParamDecls());
  }

  std::vector<std::unique_ptr<Field>> paramFields;
  std::vector<Type*> paramTypes;
  validateParameterDefaultOrdering(node->getSpan(), node->getParameters());
  for (Parameter* param : node->getParameters()) {
    if (param->type == nullptr && param->defaultVal == nullptr) {
      throw TypeCheckError(param->nameSpan, "Lambda parameter {} requires an explicit type",
                           param->name);
    }
    Type* paramType = nullptr;
    if (param->type != nullptr) {
      paramType = typeAsPtrIfClassForOverload(resolveType(param->type.get()));
    }
    if (paramType != nullptr && paramType->isPackSpread()) {
      // `args: A...`: the lambda takes the pack's parameters; in its body `args` is their tuple.
      auto pack = currentGenericTypes.find(paramType->getGenericName());
      paramTypes.push_back(pack != currentGenericTypes.end() ? pack->second : paramType);
      paramFields.push_back(std::make_unique<Field>(param->name, paramType));
      continue;
    }
    if (param->type != nullptr && param->type->isSpread() && paramType != nullptr &&
        paramType->is(BaseType::TY_TUPLE)) {
      // In an instantiation the pack is a tuple: the lambda takes its elements one by one, and
      // in its body `args` is the tuple of them.
      paramTypes.push_back(paramType);
      size_t element = 0;
      for (Type* elementType : TypeUtils::packParameterTypes(
               paramType, [this](Type* cls) { return types.pointerTo(cls); })) {
        paramFields.push_back(std::make_unique<Field>(
            TypeUtils::packParameterName(param->name, element++), elementType));
      }
      continue;
    }
    if (param->defaultVal == nullptr) {
      paramTypes.push_back(paramType);
      paramFields.push_back(std::make_unique<Field>(param->name, paramType));
      continue;
    }
    // A default is checked where the lambda is written and evaluated at each call that leaves
    // the argument out, as a named function's is.
    Type* defaultType = visitExprWithExpectedType(param->defaultVal.get(), paramType).type;
    if (paramType == nullptr) {
      paramType = typeAsPtrIfClassForOverload(defaultType);
    } else if (!isLosslesslyAssignableTo(defaultType, paramType)) {
      throw TypeCheckError(param->defaultVal->getSpan(),
                           "Default value type {} is not assignable to parameter type {}{}",
                           defaultType->toString(), paramType->toString(),
                           notAssignableHint(defaultType, paramType));
    }
    paramTypes.push_back(paramType);
    auto field =
        std::make_unique<Field>(param->name, paramType, std::make_unique<Value>(paramType));
    field->defaultExpression = param->defaultVal.get();
    paramFields.push_back(std::move(field));
  }

  Type* returnType = nullptr;
  if (node->getReturnType() != nullptr) {
    returnType = wrapReturnTypeIfNominal(resolveType(node->getReturnType()));
  }

  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(returnType);
  Type* funcTypePtr = cacheType(std::move(funcType));
  if (generic) {
    setGenericSignature(funcTypePtr, node->getGenericParamDecls());
  }

  auto lambdaName = fmt::format("__lambda_{}", lambdaCounter++);
  auto lambdaSymbol = std::make_unique<Value>(lambdaName, funcTypePtr);
  lambdaSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
  lambdaSymbol->setDeclarationKind(ValueDeclarationKind::FUNCTION);
  lambdaSymbol->setDeclarationSpan(node->getSpan());
  lambdaSymbol->setDeclarationFilePath(mainFilePath);
  SymbolTable* lambdaBodyScope = scope->createChildBlock();
  lambdaSymbol->setBodyScope(lambdaBodyScope);
  lambdaSymbol->clearClosureCaptureOuters();
  Value* const lambdaSymbolPtr = lambdaSymbol.get();
  enclosing->insertSymbol(std::move(lambdaSymbol));
  node->setResolvedSymbol(lambdaSymbolPtr);

  scope = lambdaBodyScope;
  declareParameterSymbols(node->getParameters(), paramTypes, 0, true, false);
  if (const std::string& selfName = node->getSelfName();
      !selfName.empty() && lambdaBodyScope->lookupShallow(selfName) == nullptr) {
    // `let f = func(...) { f(...) }`: inside the body `f` is this lambda (the variable has no
    // value until the lambda exists).
    auto self =
        newStorageSymbol(selfName, funcTypePtr, ValueDeclarationKind::VARIABLE, node->getSpan());
    self->setLambdaSelfReference(true);
    if (!node->getGenericParamDecls().empty()) {
      // Its calls specialize the lambda, as the variable's do; in an instantiation it is still
      // the generic lambda, of the type the variable has.
      self->setOriginLambdaExpr(node);
      if (!generic) {
        if (Value* variable = enclosing->lookupValue(selfName);
            variable != nullptr && variable->getOriginLambdaExpr() == node) {
          self->setType(variable->getType());
        }
      }
    }
    self->setMutable(node->isSelfNameMutable());
    self->setUsed(true);
    lambdaBodyScope->insertSymbol(std::move(self));
  }

  Value* savedFunction = currentFunction;
  bool const savedTopLevel = inTopLevel;
  currentFunction = lambdaSymbolPtr;
  functionScopeStack.push_back(scope);
  lambdaStack.push_back(lambdaSymbolPtr);
  inTopLevel = false;
  // A lambda sees the enclosing function's bounds (`x.encode()` on its T: Codec); its own type
  // parameters shadow them.
  auto savedTraitBounds = currentGenericParamTraitBounds;
  if (generic) {
    for (auto& [name, keys] : traitBoundsOf(node->getGenericParamDecls())) {
      currentGenericParamTraitBounds[name] = std::move(keys);
    }
  }
  // A lambda throws what its body lets out; a `try` around the lambda does not cover its body.
  size_t const throwScope = enterThrowScope(ThrowScope::Kind::LAMBDA, nullptr, lambdaName);
  llvm::scope_exit const leaveScope([this, throwScope] { (void) leaveThrowScope(throwScope); });
  llvm::SaveAndRestore<unsigned> const notCovered(tryDepth, 0U);
  if (node->isExpressionBody()) {
    // Without a declared return type, the expected type is not the lambda's own (function) type
    // but none: the body's type is the return type.
    Type* bodyType = visitExprWithExpectedType(node->getExpressionBody(), returnType).type;
    if (returnType == nullptr) {
      returnType = wrapReturnTypeIfNominal(bodyType);
      funcTypePtr->setReturnType(returnType);
    }
  } else if (!declarationPass && node->getBlockBody() != nullptr) {
    if (returnType == nullptr) {
      returnType = types.primitive(BaseType::TY_VOID);
      funcTypePtr->setReturnType(returnType);
    }
    // Statements in the body are not checked against the lambda's own (function) type.
    expectedTypes.push_back(nullptr);
    visit(node->getBlockBody());
    expectedTypes.pop_back();
    if (!returnType->is(BaseType::TY_VOID) && !blockAlwaysReturns(node->getBlockBody())) {
      throw TypeCheckError(node->getSpan(), "Non-void lambda may reach end without returning");
    }
  } else if (returnType == nullptr) {
    funcTypePtr->setReturnType(types.primitive(BaseType::TY_VOID));
  }

  funcTypePtr->setThrowsSpec(lambdaThrowsSpec(leaveThrowScope(throwScope)));
  currentGenericParamTraitBounds = std::move(savedTraitBounds);
  functionScopeStack.pop_back();
  lambdaStack.pop_back();
  currentFunction = savedFunction;
  inTopLevel = savedTopLevel;
  scope = enclosing;
  if (generic) {
    currentGenericTypes = std::move(savedGenerics);
  }
  return ExprResult::fromSymbol(lambdaSymbolPtr);
}

auto Typechecker::collectionLiteralComparedWith(TokenType op, Type* leftType,
                                                const Expression* right) -> Type* {
  if ((op != TokenType::EQUAL_EQUAL && op != TokenType::BANG_EQUAL) || leftType == nullptr ||
      !llvm::isa_and_present<ListLiteral, DictLiteral>(right)) {
    return nullptr;
  }
  if (Type* payload = getOptionalPayloadType(leftType); payload != nullptr) {
    leftType = payload;
  }
  bool const isList = llvm::isa<ListLiteral>(right);
  if (isList ? isStdListClassType(leftType) : stdDictTypeArg(leftType, "K") != nullptr) {
    return leftType;
  }
  return nullptr;
}

auto Typechecker::visit(const BinaryOp* node) -> ExprResult {
  node->setUsesThrowingOperator(false);
  if (Type* constant = node->getConstantIntegerType()) {
    return ExprResult::of(constant);
  }
  node->setOperatorMethod(nullptr);
  TokenType const op = node->getOperator();
  ExprResult left = evalExpr(node->getLeft());
  bool pushedConditionNarrowing = false;
  if (op == TokenType::AND || op == TokenType::OR) {
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>
        conditionNarrowing;
    collectUnionNarrowingForConditionAssumption(node->getLeft(), op == TokenType::AND,
                                                conditionNarrowing);
    if (!conditionNarrowing.empty()) {
      unionNarrowingStack.push_back(std::move(conditionNarrowing));
      pushedConditionNarrowing = true;
    }
  }
  ExprResult right;
  if (Type* payload =
          op == TokenType::NULL_COALESCE ? getOptionalPayloadType(left.type) : nullptr;
      payload != nullptr) {
    // `find(k) ?? []`: the default is typed by the optional's payload, as an initializer is by a
    // declared type.
    right = visitExprWithExpectedType(node->getRight(), payload);
  } else if (Type* collection = collectionLiteralComparedWith(op, left.type, node->getRight());
             collection != nullptr) {
    // `xs == []`: the literal takes the list's type, as a `match` pattern takes the scrutinee's.
    right = visitExprWithExpectedType(node->getRight(), collection);
  } else {
    right = evalExpr(node->getRight());
  }
  if (pushedConditionNarrowing) {
    unionNarrowingStack.pop_back();
  }
  // `x * 0.5` with `x: float32`: the literal is a `float32` too, so the result stays one.
  Type* const float32Type = types.primitive(BaseType::TY_FLOAT32);
  auto isFloat32 = [](const ExprResult& v) {
    return v.valid() && v.type->is(BaseType::TY_FLOAT32);
  };
  if (numericLiteralOf(node->getRight()) != nullptr && isFloat32(left)) {
    right = visitExprWithExpectedType(node->getRight(), float32Type);
  } else if (numericLiteralOf(node->getLeft()) != nullptr && isFloat32(right)) {
    left = visitExprWithExpectedType(node->getLeft(), float32Type);
  } else if (Type* expectedFloat = floatTypeForNumericLiteral(currentExpectedType());
             expectedFloat != nullptr && expectedFloat->is(BaseType::TY_FLOAT32) &&
             llvm::is_contained({TokenType::PLUS, TokenType::MINUS, TokenType::STAR,
                                 TokenType::SLASH, TokenType::MOD, TokenType::POWER},
                                op)) {
    // `let third: float32 = 1.0 / 3.0`: float literals in arithmetic whose result is a `float32`
    // are `float32`s.
    auto asFloat32 = [&](const Expression* operand, ExprResult& value) {
      if (const Literal* literal = numericLiteralOf(operand);
          literal != nullptr && literal->getType() == TokenType::DOUBLE) {
        value = visitExprWithExpectedType(operand, float32Type);
      }
    };
    asFloat32(node->getLeft(), left);
    asFloat32(node->getRight(), right);
  }
  adaptIntegerLiteralOperand(op, node->getLeft(), left, node->getRight(), right);
  Type* leftTypeForCheck = left.type;
  Type* rightTypeForCheck = right.type;
  // `x == null` where flow narrowing proved `x` not null: checked against `x`'s nullable storage
  // type, with a warning that the result is known.
  auto isNil = [](const Expression* expr) {
    auto const* lit = llvm::dyn_cast_if_present<Literal>(expr);
    return lit != nullptr && lit->getType() == TokenType::NIL;
  };
  auto nullableStorageType = [this](const Expression* expr, Type* currentType) -> Type* {
    if (expr == nullptr || currentType == nullptr || isNullableType(currentType)) {
      return nullptr;
    }
    if (Value* root = rootStorageSymbolForAssignmentLhs(const_cast<Expression*>(expr));
        root != nullptr && root->getType() != nullptr && isNullableType(root->getType())) {
      return root->getType();
    }
    auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr);
    Type* storageType =
        dot != nullptr ? assignmentStorageTypeForDotLhs(dot, currentType) : nullptr;
    return storageType != nullptr && isNullableType(storageType) ? storageType : nullptr;
  };
  Type* knownNullComparison = nullptr;
  if (op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL) {
    if (isNil(node->getRight())) {
      knownNullComparison = nullableStorageType(node->getLeft(), left.type);
      leftTypeForCheck = knownNullComparison != nullptr ? knownNullComparison : leftTypeForCheck;
    } else if (isNil(node->getLeft())) {
      knownNullComparison = nullableStorageType(node->getRight(), right.type);
      rightTypeForCheck = knownNullComparison != nullptr ? knownNullComparison : rightTypeForCheck;
    }
  }
  Value* binOverload = nullptr;
  bool negateOverload = false;
  Type* resultType = typecheckBinaryOpResult(op, leftTypeForCheck, rightTypeForCheck,
                                             node->getSpan(), &binOverload, &negateOverload);
  node->setOperatorMethod(binOverload, negateOverload);
  if (knownNullComparison != nullptr) {
    emitWarning(node->getSpan(), op == TokenType::EQUAL_EQUAL
                                     ? "Comparison is always false after flow narrowing"
                                     : "Comparison is always true after flow narrowing");
  }
  bool const concreteOperands = left.valid() && right.valid() &&
                                !left.type->is(BaseType::TY_GENERIC) &&
                                !right.type->is(BaseType::TY_GENERIC);
  if ((op == TokenType::SLASH || op == TokenType::MOD) && concreteOperands) {
    auto* zeroLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
    if (zeroLit != nullptr && zeroLit->getType() == TokenType::INTEGER) {
      auto const z = parseLesmaIntegerLiteral(zeroLit->getValue());
      Type* unified = z == 0 ? getExtendedType(left.type, right.type) : nullptr;
      if (unified != nullptr && unified->is(BaseType::TY_INT)) {
        throw TypeCheckError(node->getSpan(), "Division or remainder by zero");
      }
    }
  }
  if ((op == TokenType::SHIFT_LEFT || op == TokenType::SHIFT_RIGHT) && concreteOperands &&
      resultType != nullptr && resultType->is(BaseType::TY_INT) &&
      isIntegerLiteral(node->getRight())) {
    // A constant count (`x << 3`, `x >> -1`) must be within the integer's width.
    const Expression* count = node->getRight();
    auto const* unary = llvm::dyn_cast<UnaryOp>(count);
    auto const* lit = llvm::cast<Literal>(unary != nullptr ? unary->getExpression() : count);
    std::optional<long long> value = parseLesmaIntegerLiteral(lit->getValue());
    if (!value.has_value()) {
      throw TypeCheckError(count->getSpan(), "Invalid shift count literal");
    }
    long long const shift = unary != nullptr ? -*value : *value;
    if (shift < 0 || static_cast<unsigned long long>(shift) >= resultType->getIntWidth()) {
      throw TypeCheckError(node->getSpan(), "Shift count {} is out of range for {}-bit integer",
                           shift, resultType->getIntWidth());
    }
  }
  return ExprResult::of(resultType);
}

auto Typechecker::nonNegativeIndexLiteral(const Expression* index, bool tuple)
    -> std::optional<size_t> {
  auto* idxLit = llvm::dyn_cast_if_present<Literal>(index);
  if (idxLit == nullptr || idxLit->getType() != TokenType::INTEGER) {
    return std::nullopt;
  }
  std::optional<long long> const value = parseLesmaIntegerLiteral(idxLit->getValue());
  if (!value.has_value()) {
    throw TypeCheckError(index->getSpan(), std::string(tuple ? "Invalid tuple index literal"
                                                             : "Invalid list index literal"));
  }
  if (*value < 0) {
    throw TypeCheckError(index->getSpan(), std::string(tuple ? "Tuple index must be non-negative"
                                                             : "List index must be non-negative"));
  }
  return static_cast<size_t>(*value);
}

auto Typechecker::visit(const SubscriptOp* node) -> ExprResult {
  node->setUsesThrowingOperator(false);
  node->setLspFlowSensitiveType(nullptr);
  node->setOperatorMethod(nullptr);
  Type* baseType = evalExpr(node->getLeft()).type;
  Type* indexType = evalExpr(node->getIndex()).type;
  auto requireIntIndex = [node, indexType](const char* kind) {
    if (indexType == nullptr || !indexType->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getIndex()->getSpan(), "{} index must be int, got {}", kind,
                           indexType != nullptr ? indexType->toString() : "unknown");
    }
  };
  Type* elementType = nullptr;
  if (baseType != nullptr && baseType->is(BaseType::TY_TUPLE)) {
    std::optional<size_t> const idx = nonNegativeIndexLiteral(node->getIndex(), true);
    if (!idx.has_value()) {
      throw TypeCheckError(node->getIndex()->getSpan(),
                           "Tuple index must be a non-negative integer literal");
    }
    std::vector<Field*> const fields = baseType->getFields();
    if (*idx >= fields.size()) {
      throw TypeCheckError(node->getSpan(), "Invalid index on type {}", baseType->toString());
    }
    requireIntIndex("Tuple");
    elementType = fields[*idx]->type;
  } else if (baseType != nullptr && baseType->is(BaseType::TY_PTR) && baseType->isRawPointer()) {
    requireIntIndex("Pointer"); // `p[i]`: the i-th value from where `p` points
    requireUnsafe(node->getSpan(), "Reading through a pointer");
    elementType = baseType->getElementType();
  } else if (baseType != nullptr && baseType->is(BaseType::TY_ARRAY) &&
             baseType->getElementType() != nullptr) {
    requireIntIndex("List");
    (void) nonNegativeIndexLiteral(node->getIndex(), false);
    elementType = baseType->getElementType();
  } else {
    ResolvedMethodCallInfo info = resolveMethodWithTraitEnv(
        baseType, std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexType}, node->getSpan());
    elementType = info.returnType;
    if (elementType == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Subscript requires an array type or operator [], got {}",
                           baseType != nullptr ? baseType->toString() : "unknown");
    }
    node->setOperatorMethod(info.method);
  }
  ExprResult out = ExprResult::of(elementType);
  if (Type* narrowed = lookupUnionNarrowedType(node)) {
    out.type = narrowed;
    node->setLspFlowSensitiveType(narrowed);
  }
  return out;
}

void Typechecker::declareMatchPatternBindings(const MatchPattern& pattern,
                                              const EnumVariant* variant, bool warnShadowing) {
  for (size_t i = 0; i < pattern.bindings.size(); ++i) {
    const std::string& name = pattern.bindings[i];
    if (name == "_") {
      continue;
    }
    if (warnShadowing) {
      warnShadowingFromEnclosing(name, pattern.span);
    }
    scope->insertSymbol(newStorageSymbol(name, variant->payloadTypes[i],
                                         ValueDeclarationKind::VARIABLE, pattern.span));
  }
}

auto Typechecker::checkMatchValuePattern(const MatchPattern& pattern, Type* scrutineeType)
    -> Type* {
  Type* patternType = visitExprWithExpectedType(pattern.valueExpr.get(), scrutineeType).type;
  if (patternType == nullptr) {
    throw TypeCheckError(pattern.span, "Match pattern value has unknown type");
  }
  Value* equality = nullptr;
  (void) typecheckBinaryOpResult(TokenType::EQUAL_EQUAL, scrutineeType, patternType,
                                 pattern.valueExpr->getSpan(), &equality);
  // The arm compares with `==`, which may throw: the `match` is then inside a `try`.
  std::shared_ptr<ThrowsSpec> const thrown = equality != nullptr && equality->getType() != nullptr
                                                 ? equality->getType()->getThrowsSpec()
                                                 : equalityThrowsSpec(scrutineeType);
  noteImplicitCallMayThrow(thrown, pattern.valueExpr->getSpan(), "This pattern's `==`",
                           "`try match ...`");
  return patternType;
}

auto Typechecker::visit(const MatchExpr* node) -> ExprResult {
  // What the match is expected to give says nothing about what it matches on: in
  // `return match parse(t) { ... }` of a function returning `Result<T, E>`, the call was
  // specialized as a `Result<T, E>` too, so `Ok(doc)` bound `doc` as a `T`.
  Type* scrutineeType = visitExprWithExpectedType(node->getScrutinee(), nullptr).type;
  if (scrutineeType == nullptr) {
    throw TypeCheckError(node->getSpan(), "match requires a scrutinee with a known type");
  }
  bool const enumScrutinee = scrutineeType->is(BaseType::TY_ENUM);
  std::string enumBaseName;
  if (enumScrutinee) {
    enumBaseName = templateOrSelf(scrutineeType)->getDisplayName();
    if (enumBaseName.empty()) {
      enumBaseName = scrutineeType->getDisplayName();
    }
    if (size_t anglePos = enumBaseName.find('<'); anglePos != std::string::npos) {
      enumBaseName = enumBaseName.substr(0, anglePos);
    }
  }

  const auto& arms = node->getArms();
  if (arms.empty()) {
    throw TypeCheckError(node->getSpan(), "match requires at least one arm");
  }

  std::vector<EnumVariant*> const variants =
      enumScrutinee ? scrutineeType->getEnumVariants() : std::vector<EnumVariant*>{};
  std::vector<bool> seenVariants(variants.size(), false);
  bool catchAllSeen = false;
  bool usesEnumDispatch = enumScrutinee;
  Type* expectedType = currentExpectedType();
  Type* matchResultType = nullptr;
  for (size_t armIndex = 0; armIndex < arms.size(); ++armIndex) {
    const MatchArm& arm = arms[armIndex];
    Type* armType = nullptr;
    {
      arm.bodyScope = scope->createChildBlock();
      llvm::SaveAndRestore<SymbolTable*> const armScope(scope, arm.bodyScope);

      const MatchPattern& pattern = arm.pattern;
      if (catchAllSeen) {
        throw TypeCheckError(pattern.span, "No match arms are allowed after a catch-all arm");
      }

      if (pattern.kind == MatchPatternKind::WILDCARD || pattern.kind == MatchPatternKind::ELSE_) {
        if (!pattern.bindings.empty()) {
          throw TypeCheckError(pattern.span, "Wildcard match arm cannot bind payload names");
        }
        if (pattern.valueExpr != nullptr) {
          throw TypeCheckError(pattern.span, "Catch-all match arm cannot have a value pattern");
        }
        if (armIndex + 1U != arms.size()) {
          throw TypeCheckError(pattern.span, "Catch-all match arm must be the final arm");
        }
        catchAllSeen = true;
      } else if (pattern.kind == MatchPatternKind::VARIANT) {
        if (!enumScrutinee) {
          throw TypeCheckError(pattern.span, "Enum variant patterns require an enum scrutinee");
        }
        if (!pattern.enumName.empty() && pattern.enumName != enumBaseName) {
          throw TypeCheckError(pattern.span, "Match arm enum {} does not match scrutinee enum {}",
                               pattern.enumName, enumBaseName);
        }
        // `OS.MacOS =>` names the enum: an import of it (`from platform import OS`) is used.
        if (!pattern.enumName.empty()) {
          markValueRead(scope->lookupImportModuleSymbol(pattern.enumName));
        }
        int variantIndex = TypeUtils::findIndexInEnumVariants(scrutineeType, pattern.variantName);
        if (variantIndex < 0) {
          throw TypeCheckError(pattern.span, "Unknown enum variant {} for {}", pattern.variantName,
                               scrutineeType->toString());
        }
        if (seenVariants[static_cast<size_t>(variantIndex)]) {
          throw TypeCheckError(pattern.span, "Duplicate match arm for variant {}",
                               pattern.variantName);
        }
        seenVariants[static_cast<size_t>(variantIndex)] = true;
        EnumVariant* variant = variants[static_cast<size_t>(variantIndex)];
        if (variant == nullptr) {
          throw TypeCheckError(pattern.span, "Invalid enum variant {}", pattern.variantName);
        }
        if (pattern.bindings.size() != variant->payloadTypes.size()) {
          throw TypeCheckError(
              pattern.span, "Match arm for variant {} expects {} payload binding(s), got {}",
              pattern.variantName, variant->payloadTypes.size(), pattern.bindings.size());
        }
        declareMatchPatternBindings(pattern, variant, true);
        pattern.resolvedEnumType = scrutineeType;
        pattern.resolvedVariantIndex = static_cast<unsigned>(variantIndex);
      } else {
        usesEnumDispatch = false;
        if (!pattern.bindings.empty()) {
          throw TypeCheckError(pattern.span, "Value match arms cannot bind payload names");
        }
        if (pattern.valueExpr == nullptr) {
          throw TypeCheckError(pattern.span, "Value match arm is missing its pattern expression");
        }
        pattern.resolvedValueType = checkMatchValuePattern(pattern, scrutineeType);
      }

      armType = visitExprWithExpectedType(arm.body.get(), expectedType).type;
    }
    bool const armFallsThrough = expressionFallsThrough(arm.body.get());
    arm.fallsThrough = armFallsThrough;
    // An arm that always leaves (returns, breaks, exits) yields no value, so it does not
    // constrain the match's type.
    if (!armFallsThrough) {
      continue;
    }
    if (armType == nullptr) {
      throw TypeCheckError(arm.body->getSpan(), "Match arm has unknown result type");
    }
    if (expectedType == nullptr) {
      if (matchResultType == nullptr) {
        matchResultType = armType;
      } else if (Type* unified = getExtendedType(matchResultType, armType); unified != nullptr) {
        matchResultType = unified;
      } else if (isAssignableTo(armType, matchResultType)) {
        // Keep accumulated matchResultType (armType is assignable to it).
      } else if (isAssignableTo(matchResultType, armType)) {
        matchResultType = armType;
      } else {
        throw TypeCheckError(arm.body->getSpan(),
                             "Match arms must have a common type, got {} and {}",
                             matchResultType->toString(), armType->toString());
      }
    } else {
      if (!isAssignableTo(armType, expectedType)) {
        throw TypeCheckError(arm.body->getSpan(),
                             "Match arm type {} is not assignable to expected type {}",
                             armType->toString(), expectedType->toString());
      }
      matchResultType = expectedType;
    }
  }

  // Without a type the context expects, the arms' common type widens to a variant's payload
  // type that holds it (`Some(x) => x` beside `None => 0`).
  if (enumScrutinee && matchResultType != nullptr && expectedType == nullptr) {
    for (const MatchArm& arm : arms) {
      if (arm.pattern.kind != MatchPatternKind::VARIANT) {
        continue;
      }
      EnumVariant* v = variants[arm.pattern.resolvedVariantIndex];
      if (v == nullptr || v->payloadTypes.size() != 1U) {
        continue;
      }
      Type* payloadT = v->payloadTypes[0];
      if (payloadT != nullptr && !payloadT->is(BaseType::TY_GENERIC) &&
          !matchResultType->is(BaseType::TY_GENERIC) && isAssignableTo(matchResultType, payloadT)) {
        matchResultType = payloadT;
        break;
      }
    }
  }

  if (enumScrutinee && usesEnumDispatch && !catchAllSeen) {
    for (size_t i = 0; i < seenVariants.size(); ++i) {
      if (!seenVariants[i]) {
        EnumVariant* variant = variants[i];
        throw TypeCheckError(node->getSpan(), "Non-exhaustive match; missing variant {}",
                             variant != nullptr ? variant->name : "<unknown>");
      }
    }
  } else if (!catchAllSeen) {
    throw TypeCheckError(node->getSpan(), "Non-exhaustive match requires an else arm");
  }

  if (matchResultType == nullptr) {
    // No arm yields a value (each returns, breaks or exits): the match is never used, so it has
    // whatever type its context expects (`return match x { ... }`).
    matchResultType = expectedType != nullptr ? expectedType : types.primitive(BaseType::TY_VOID);
  }

  if (!matchResultType->is(BaseType::TY_VOID)) {
    for (const MatchArm& arm : arms) {
      // The arm body is checked again here, so codegen must use this scope's symbols.
      arm.bodyScope = scope->createChildBlock();
      llvm::SaveAndRestore<SymbolTable*> const armScope(scope, arm.bodyScope);
      const MatchPattern& pattern = arm.pattern;
      if (pattern.kind == MatchPatternKind::VARIANT) {
        EnumVariant* variant = variants[pattern.resolvedVariantIndex];
        if (variant == nullptr) {
          throw TypeCheckError(pattern.span, "Invalid enum variant {}", pattern.variantName);
        }
        declareMatchPatternBindings(pattern, variant, false);
      } else if (pattern.kind != MatchPatternKind::WILDCARD &&
                 pattern.kind != MatchPatternKind::ELSE_) {
        (void) checkMatchValuePattern(pattern, scrutineeType);
      }
      (void) visitExprWithExpectedType(arm.body.get(), matchResultType);
    }
  }

  node->setUsesEnumDispatch(usesEnumDispatch);
  node->setResolvedType(matchResultType);
  return ExprResult::of(matchResultType);
}

auto Typechecker::requireUnsafe(llvm::SMRange span, std::string_view what) -> void {
  if (unsafeDepth == 0U && !mainFileIsStdlib()) {
    throw TypeCheckError(span, "{} is unsafe: write it inside an `unsafe {{ ... }}` block", what);
  }
}

auto Typechecker::visit(const BlockExpr* node) -> ExprResult {
  llvm::SaveAndRestore<unsigned> const savedUnsafe(unsafeDepth,
                                                   unsafeDepth + (node->isUnsafe() ? 1U : 0U));
  if (node->getBody() != nullptr) {
    // Only the tail expression produces the block's value: the statements before it (a `for`
    // iterable, a `let` initializer) must not be checked against the match's expected type.
    expectedTypes.push_back(nullptr);
    visit(node->getBody());
    expectedTypes.pop_back();
  }
  Type* const voidType = types.primitive(BaseType::TY_VOID);
  if (node->getTailExpr() == nullptr) {
    node->setResolvedType(voidType);
    return ExprResult::of(voidType);
  }
  bool const bodyFallsThrough =
      node->getBody() == nullptr || pathLeadsToEndWithoutReturn(node->getBody()->getChildren(), 0);
  Type* tailTy = visitExprWithExpectedType(node->getTailExpr(), currentExpectedType()).type;
  // A body that always leaves (returns, exits) never yields its tail's value.
  node->setResolvedType(bodyFallsThrough ? tailTy : voidType);
  return ExprResult::of(tailTy);
}

auto Typechecker::visit(const UnaryOp* node) -> ExprResult {
  node->setUsesThrowingOperator(false);
  if (Type* constant = node->getConstantIntegerType()) {
    return ExprResult::of(constant);
  }
  node->setOperatorMethod(nullptr);
  Type* operand = evalExpr(node->getExpression()).type;
  // The operator's result when \p operandFits, else a user-defined unary operator's.
  auto builtinOrOverload = [this, node, operand](bool operandFits, Type* builtinResult,
                                                 const char* requirement) {
    if (operandFits) {
      return ExprResult::of(builtinResult);
    }
    auto operatorName = OperatorUtils::getUnaryOperatorName(node->getOperator());
    if (operatorName.has_value()) {
      ResolvedMethodCallInfo info =
          resolveMethodWithTraitEnv(operand, std::string{*operatorName}, {}, node->getSpan());
      if (info.returnType != nullptr) {
        node->setOperatorMethod(info.method);
        return ExprResult::of(info.returnType);
      }
    }
    throw TypeCheckError(node->getSpan(), std::string(requirement));
  };
  bool const generic = operand != nullptr && operand->is(BaseType::TY_GENERIC);
  switch (node->getOperator()) {
  case TokenType::MINUS:
    if (!generic && operand != nullptr && operand->is(BaseType::TY_INT) &&
        node->isNegatedInt64MinLiteral()) {
      // `-9223372036854775808` is INT64_MIN, although its magnitude alone is a uint64.
      return ExprResult::of(types.integer(64, true));
    }
    return builtinOrOverload(generic || (operand != nullptr && (operand->is(BaseType::TY_INT) ||
                                                                operand->isFloatingPoint())),
                             operand, "Unary minus requires numeric type");
  case TokenType::BANG:
  case TokenType::NOT:
    return builtinOrOverload(generic || (operand != nullptr && operand->is(BaseType::TY_BOOL)),
                             types.primitive(BaseType::TY_BOOL), "Unary not requires Bool type");
  case TokenType::TILDE:
    return builtinOrOverload(generic || (operand != nullptr && operand->is(BaseType::TY_INT)),
                             operand, "Bitwise not requires integer type");
  case TokenType::AMPERSAND:
    if (operand == nullptr) {
      throw TypeCheckError(node->getSpan(), "Address-of requires a value");
    }
    if (node->isCallArgument()) {
      // `f(&place)`: the call may change the place, as `place = ...` would.
      const auto* name = llvm::dyn_cast<Literal>(node->getExpression());
      if (!llvm::isa<DotOp, SubscriptOp>(node->getExpression()) &&
          (name == nullptr || name->getType() != TokenType::IDENTIFIER)) {
        throw TypeCheckError(node->getSpan(),
                             "`&` passes a place the function may change: a variable, a field or "
                             "an element (`&x`, `&obj.count`, `&items[i]`)");
      }
      checkAssignment(node->placeAssignmentNode(), node->getExpression(), node->getExpression());
      return ExprResult::of(types.inoutOf(typeAsPtrIfClassForOverload(operand)));
    }
    // `&x` as a value: a pointer to the variable. Whatever is written through it is an assignment
    // to the variable.
    requireUnsafe(node->getSpan(), "A pointer to a variable (`&x` outside a call's arguments)");
    if (!isPlainPointee(operand) && !mainFileIsStdlib()) {
      throw TypeCheckError(node->getSpan(),
                           "A pointer points at plain data (a number, a `bool`, a `cstr` or "
                           "another pointer), not at {}",
                           operand->toString());
    }
    markStorageRootReassigned(node->getExpression());
    return ExprResult::of(types.pointerTo(operand));
  case TokenType::STAR:
    if (operand == nullptr || !operand->is(BaseType::TY_PTR)) {
      throw TypeCheckError(node->getSpan(), "Dereference requires pointer type");
    }
    if (operand->getElementType() == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot dereference pointer without a known pointee type");
    }
    return ExprResult::of(operand->getElementType());
  default:
    throw TypeCheckError(node->getSpan(), "Unsupported unary operator: {}",
                         NAMEOF_ENUM(node->getOperator()));
  }
}

auto Typechecker::specializePreludeCollection(const char* className,
                                              std::unordered_map<std::string, Type*> env,
                                              llvm::SMRange span) -> Type* {
  SymbolTable* preludeScope = getOrTypecheckImport(Stdlib::preludePath());
  if (preludeScope == nullptr) {
    throw TypeCheckError(span, "Unable to load stdlib {} class", className);
  }
  Value* classSymbol = preludeScope->lookupStruct(className);
  Type* classTemplate = materializeImportedType(
      classSymbol != nullptr ? classSymbol->getType() : preludeScope->lookupType(className));
  if (classTemplate == nullptr || !classTemplate->is(BaseType::TY_CLASS)) {
    throw TypeCheckError(span, "Stdlib {} class not found", className);
  }
  return getOrCreateSpecializedClassType(classTemplate, classTemplate->getGenericParams(), env);
}

auto Typechecker::expectedCollectionShape(Type* expected,
                                          llvm::function_ref<bool(Type*)> isCollection) -> Type* {
  // Return contexts wrap nominal types (`list<T>` arrives as ptr list<T>); the literal resolves to
  // the class itself (`return [a, b]` failed in codegen otherwise).
  auto unwrapNominal = [](Type* t) -> Type* {
    while (t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
           t->getElementType()->is(BaseType::TY_CLASS)) {
      t = t->getElementType();
    }
    return t;
  };
  Type* shape = unwrapNominal(expected);
  if (shape == nullptr || isCollection(shape)) {
    return shape;
  }
  if (!shape->is(BaseType::TY_UNION)) {
    return nullptr;
  }
  // `list<int>?`: the one collection member of the union.
  Type* resolved = nullptr;
  for (Type* member : shape->getUnionMembers()) {
    member = unwrapNominal(member);
    if (member != nullptr && isCollection(member)) {
      if (resolved != nullptr) {
        return nullptr;
      }
      resolved = member;
    }
  }
  return resolved;
}

auto Typechecker::visit(const ListLiteral* node) -> ExprResult {
  Type* expectedType = currentExpectedType();
  Type* listExpectedShape = expectedCollectionShape(expectedType, [this](Type* type) {
    return type->is(BaseType::TY_ARRAY) || getStdListElementType(type) != nullptr;
  });
  Type* expectedElementType = nullptr;
  if (listExpectedShape != nullptr) {
    expectedElementType = listExpectedShape->is(BaseType::TY_ARRAY)
                              ? listExpectedShape->getElementType()
                              : getStdListElementType(listExpectedShape);
  }
  std::vector<Expression*> elements = node->getElements();
  if (elements.empty()) {
    if (listExpectedShape == nullptr || expectedElementType == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Empty list literal requires an explicit list<T> context");
    }
    node->setResolvedType(listExpectedShape);
    return ExprResult::of(listExpectedShape);
  }

  Type* elementType = expectedElementType;
  for (Expression* element : elements) {
    // An element holds an object as a class value (`list<str>`), also when it comes from a call,
    // whose result is the object's reference (`*str`).
    Type* current =
        classPointeeOrSelf(visitExprWithExpectedType(element, expectedElementType).type);
    if (current == nullptr) {
      throw TypeCheckError(element->getSpan(), "List element has unknown type");
    }
    if (expectedElementType != nullptr) {
      if (!isLosslesslyAssignableTo(current, expectedElementType)) {
        throw TypeCheckError(element->getSpan(),
                             "List element type {} is not assignable to expected type {}",
                             current->toString(), expectedElementType->toString());
      }
      continue;
    }
    if (elementType == nullptr) {
      elementType = current;
      continue;
    }
    if (Type* unified = getExtendedType(elementType, current); unified != nullptr) {
      elementType = unified;
    } else if (!current->isEqual(elementType)) {
      throw TypeCheckError(element->getSpan(),
                           "List elements must have a common type, got {} and {}",
                           elementType->toString(), current->toString());
    }
  }

  if (expectedType != nullptr && listExpectedShape == nullptr) {
    throw TypeCheckError(node->getSpan(), "List literal is not compatible with expected type {}",
                         expectedType->toString());
  }
  Type* listType = listExpectedShape != nullptr
                       ? listExpectedShape
                       : specializePreludeCollection("list", {{"T", elementType}}, node->getSpan());
  node->setResolvedType(listType);
  return ExprResult::of(listType);
}

auto Typechecker::stdDictTypeArg(Type* type, const char* param) const -> Type* {
  if (type == nullptr || !type->is(BaseType::TY_CLASS)) {
    return nullptr;
  }
  const std::string& displayName = templateOrSelf(type)->getDisplayName();
  if (displayName != "dict<K, V>" && displayName != "dict") {
    return nullptr;
  }
  const auto* env = specializationEnvOf(type);
  if (env == nullptr) {
    return nullptr;
  }
  auto it = env->find(param);
  return it != env->end() ? it->second : nullptr;
}

auto Typechecker::visit(const DictLiteral* node) -> ExprResult {
  Type* expectedType = currentExpectedType();
  Type* dictExpectedShape = expectedCollectionShape(expectedType, [this](Type* type) {
    return stdDictTypeArg(type, "K") != nullptr && stdDictTypeArg(type, "V") != nullptr;
  });
  Type* expectedKeyType = stdDictTypeArg(dictExpectedShape, "K");
  Type* expectedValueType = stdDictTypeArg(dictExpectedShape, "V");

  std::vector<Expression*> const keys = node->getKeys();
  std::vector<Expression*> const values = node->getValues();
  if (keys.empty()) {
    if (dictExpectedShape == nullptr || expectedKeyType == nullptr ||
        expectedValueType == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Empty dict literal requires an explicit dict<K, V> context");
    }
    node->setResolvedType(dictExpectedShape);
    return ExprResult::of(dictExpectedShape);
  }
  if (keys.size() != values.size()) {
    throw TypeCheckError(node->getSpan(), "Dict literal key/value count mismatch");
  }

  // Checks \p expr against \p expected, or widens \p inferred by its type.
  auto checkEntry = [this](Expression* expr, Type* expected, Type*& inferred, const char* part) {
    // An object as a class value (`dict<str, str>`), also from a call (`*str`), as in a list.
    Type* type = classPointeeOrSelf(visitExprWithExpectedType(expr, expected).type);
    if (type == nullptr) {
      throw TypeCheckError(expr->getSpan(), "Dict {} has unknown type", part);
    }
    if (expected != nullptr) {
      if (!isLosslesslyAssignableTo(type, expected)) {
        throw TypeCheckError(expr->getSpan(),
                             "Dict {} type {} is not assignable to expected type {}", part,
                             type->toString(), expected->toString());
      }
    } else {
      inferred = mergeLiteralInferredType(inferred, type);
    }
  };
  Type* keyType = expectedKeyType;
  Type* valueType = expectedValueType;
  for (size_t i = 0; i < keys.size(); ++i) {
    checkEntry(keys[i], expectedKeyType, keyType, "key");
    checkEntry(values[i], expectedValueType, valueType, "value");
  }

  if (expectedType != nullptr && dictExpectedShape == nullptr) {
    throw TypeCheckError(node->getSpan(), "Dict literal is not compatible with expected type {}",
                         expectedType->toString());
  }
  Type* dictTy = dictExpectedShape != nullptr
                     ? dictExpectedShape
                     : specializePreludeCollection("dict", {{"K", keyType}, {"V", valueType}},
                                                   node->getSpan());
  node->setResolvedType(dictTy);
  return ExprResult::of(dictTy);
}

auto Typechecker::visit(const TupleLiteral* node) -> ExprResult {
  Type* expectedType = currentExpectedType();
  std::vector<Field*> const expectedFields =
      expectedType != nullptr && expectedType->is(BaseType::TY_TUPLE) ? expectedType->getFields()
                                                                      : std::vector<Field*>{};
  std::vector<Expression*> const els = node->getElements();
  std::vector<std::unique_ptr<Field>> fields;
  std::string displayName = "tuple<";
  for (size_t i = 0; i < els.size(); ++i) {
    // An element holds an object as a class value (`(int, str)`), also when it comes from a
    // call, whose result is the object's reference (`*str`).
    Type* t = classPointeeOrSelf(
        visitExprWithExpectedType(els[i],
                                  i < expectedFields.size() ? expectedFields[i]->type : nullptr)
            .type);
    if (t == nullptr) {
      throw TypeCheckError(els[i]->getSpan(), "Tuple element has unknown type");
    }
    displayName += (i > 0 ? ", " : "") + t->toString();
    fields.push_back(std::make_unique<Field>("_" + std::to_string(i), t));
  }
  displayName += ">";
  auto tup = std::make_unique<Type>(BaseType::TY_TUPLE, nullptr, std::move(fields));
  tup->setDisplayName(displayName);
  Type* cached = cacheType(std::move(tup));
  if (expectedType != nullptr && expectedType->is(BaseType::TY_TUPLE)) {
    if (expectedFields.size() != els.size()) {
      throw TypeCheckError(node->getSpan(),
                           "Tuple literal type {} is not compatible with expected {}",
                           cached->toString(), expectedType->toString());
    }
    std::vector<Field*> const elemFields = cached->getFields();
    bool converts = false;
    for (size_t i = 0; i < elemFields.size(); ++i) {
      Type* toElem = expectedFields[i]->type;
      if (toElem == nullptr) {
        continue;
      }
      if (!isAssignableTo(elemFields[i]->type, toElem)) {
        throw TypeCheckError(els[i]->getSpan(), "Tuple element type {} is not assignable to {}",
                             elemFields[i]->type->toString(), toElem->toString());
      }
      converts = converts || !elemFields[i]->type->isEqual(classPointeeOrSelf(toElem));
    }
    // Each element becomes the expected one (`(Sq(1.0), "a")` for `(Shape, str)`, `5` for
    // `int | str`): the literal builds the expected tuple, converting as an assignment would.
    if (converts) {
      cached = expectedType;
    }
  } else if (expectedType != nullptr && !isLosslesslyAssignableTo(cached, expectedType)) {
    throw TypeCheckError(node->getSpan(),
                         "Tuple literal type {} is not compatible with expected {}",
                         cached->toString(), expectedType->toString());
  }
  node->setResolvedType(cached);
  return ExprResult::of(cached);
}

auto Typechecker::stringLiteralType(llvm::SMRange span) -> Type* {
  Type* expected = currentExpectedType();
  if (expected != nullptr && expected->is(BaseType::TY_STRING)) {
    return types.primitive(BaseType::TY_STRING);
  }
  if (expected != nullptr && isStdStrClassType(expected)) {
    return pointeeOrSelf(expected);
  }
  return getStdStrType(span);
}

auto Typechecker::visit(const Literal* node) -> ExprResult {
  switch (node->getType()) {
  case TokenType::INTEGER: {
    if (Type* floatType = node->getFloatLiteralType()) {
      return ExprResult::of(floatType);
    }
    if (Type* integerType = node->getIntegerLiteralType()) {
      return ExprResult::of(integerType);
    }
    // A literal is an `int` unless its value only fits in 64 unsigned bits (`0xcbf29ce484222325`):
    // then it is a `uint64` with exactly those bits.
    if (!parseLesmaIntegerLiteralBits(node->getValue()).has_value()) {
      throw TypeCheckError(node->getSpan(),
                           "Integer literal {} does not fit in 64 bits (the largest is "
                           "18446744073709551615, a uint64)",
                           node->getValue());
    }
    bool const isSigned = !integerLiteralNeedsUnsigned64(node->getValue());
    return ExprResult::of(types.integer(64, isSigned));
  }
  case TokenType::DOUBLE:
    if (Type* floatType = node->getFloatLiteralType()) {
      return ExprResult::of(floatType);
    }
    return ExprResult::of(types.primitive(BaseType::TY_FLOAT));
  case TokenType::STRING: {
    // A `cstr` where one is expected, else a `str` (the expected specialization of it, if any).
    Type* type = stringLiteralType(node->getSpan());
    node->setResolvedStrClassType(type->is(BaseType::TY_STRING) ? nullptr : type);
    return ExprResult::of(type);
  }
  case TokenType::BOOL:
  case TokenType::TRUE_:
  case TokenType::FALSE_:
    return ExprResult::of(types.primitive(BaseType::TY_BOOL));
  case TokenType::NIL:
    return ExprResult::of(types.primitive(BaseType::TY_NULL));
  case TokenType::IDENTIFIER:
    return visitIdentifier(node);
  default:
    throw TypeCheckError(node->getSpan(), "Unsupported literal type: {}",
                         NAMEOF_ENUM(node->getType()));
  }
}

auto Typechecker::visitIdentifier(const Literal* node) -> ExprResult {
  const std::string& name = node->getValue();
  // A variable named like a type is the value here; the type stays usable in type positions.
  Value* sym = scope->lookupValue(name);
  if (sym == nullptr) {
    throw TypeCheckError(node->getSpan(), "Unknown name: {}", name);
  }
  noteModuleVariableUse(name, sym);
  node->setLspFlowSensitiveType(nullptr);
  // Bare `ErrMsg` after `return`: same as `PairOrErr<int, str>.ErrMsg` when the expected type is
  // a matching specialized enum and the variant has no payload (constructors are registered as
  // zero-arg callables, so lookup would otherwise yield a function value).
  if (Type* ctorEnum = sym->getMemberDeclaredInClass();
      sym->getDeclarationKind() == ValueDeclarationKind::METHOD && sym->isStaticMethod() &&
      ctorEnum != nullptr && ctorEnum->is(BaseType::TY_ENUM) && sym->getType() != nullptr &&
      sym->getType()->is(BaseType::TY_FUNCTION) && sym->getType()->getFields().empty()) {
    Type* shape = expectedShape();
    if (shape != nullptr && shape->is(BaseType::TY_ENUM) &&
        templateOrSelf(shape)->isEqual(ctorEnum)) {
      const EnumVariant* variant = TypeUtils::findEnumVariant(shape, name);
      Field* variantField = variant != nullptr && variant->payloadTypes.empty()
                                ? TypeUtils::findFieldInFields(shape, name)
                                : nullptr;
      if (variantField != nullptr && variantField->getDeclarationSymbol() != nullptr) {
        node->setResolvedSymbol(variantField->getDeclarationSymbol());
        markValueRead(variantField->getDeclarationSymbol());
        return ExprResult::of(shape);
      }
    }
  }
  checkLambdaSelfReferenceUse(sym, name, node->getSpan());
  Value* resolved = lambdaCaptureShadowFor(sym, name, node->getSpan());
  markValueRead(sym);
  noteDeprecatedUse(node->getSpan(), sym);
  Value* target = resolved != nullptr ? resolved : sym;
  if (Type* function = target->getType();
      target->getCategory() == ValueCategory::CALLABLE_SYMBOL && function != nullptr &&
      function->is(BaseType::TY_FUNCTION) &&
      llvm::any_of(function->getFields(), [](Field* field) {
        return field->type != nullptr && field->type->is(BaseType::TY_INOUT);
      })) {
    throw TypeCheckError(node->getSpan(),
                         "`{}` has an `inout` parameter, so it can only be called (`{}(&x)`), not "
                         "used as a value",
                         name, name);
  }
  node->setResolvedSymbol(target);
  ExprResult out = ExprResult::fromSymbol(target);
  if (Type* narrowed = lookupUnionNarrowedType(node)) {
    out.type = narrowed;
    node->setLspFlowSensitiveType(narrowed);
  }
  return out;
}

auto Typechecker::isAllowedStringInterpolationExprType(Type* t, bool allowOptional) -> bool {
  if (t == nullptr) {
    return false;
  }
  if (t->is(BaseType::TY_UNION)) {
    // The text of the member it holds (`int | str`); `T?` writes "null" for null.
    return llvm::all_of(t->getUnionMembers(), [&](Type* member) -> bool {
      return member != nullptr &&
             (member->is(BaseType::TY_NULL) ? allowOptional
                                            : isAllowedStringInterpolationExprType(member, false));
    });
  }
  if (t->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    return traitExistentialBaseName(t->toString()) == "Display";
  }
  if (t->is(BaseType::TY_ARRAY)) {
    return isAllowedStringInterpolationExprType(t->getElementType()); // `list.str()`: `[1, 2]`
  }
  if (t->is(BaseType::TY_TUPLE)) {
    return llvm::all_of(t->getFields(), [this](Field* field) -> bool {
      return field != nullptr && isAllowedStringInterpolationExprType(field->type);
    }); // `(1, "a")`
  }
  // Generic code (`list<T>.str()`): each specialization is checked when it is compiled, and one
  // whose type has no text becomes an error if it is called.
  if (t->isOneOf({BaseType::TY_GENERIC, BaseType::TY_STRING, BaseType::TY_INT, BaseType::TY_FLOAT,
                  BaseType::TY_FLOAT32, BaseType::TY_BOOL})) {
    return true;
  }
  if (Type* nominal = t->is(BaseType::TY_PTR) ? t->getElementType() : t;
      nominal != nullptr && nominal->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) &&
      !isStdStrClassType(nominal) && classDeclaresTrait(nominal, "Display")) {
    return true; // its `str()`
  }
  return isStdStrClassType(t);
}

auto Typechecker::visit(const StringInterpolation* node) -> ExprResult {
  const auto& chunks = node->getChunks();
  const std::vector<Expression*> exprs = node->getExprs();
  if (chunks.size() != exprs.size() + 1U) {
    throw TypeCheckError(node->getSpan(),
                         "Malformed string interpolation: expected {} literal segment(s) for {} "
                         "embedded expression(s), got {} segment(s)",
                         exprs.size() + 1, exprs.size(), chunks.size());
  }
  node->clearInterpolatedExprTypes();
  for (Expression* e : exprs) {
    // Any value is written as text: what the string is expected to be says nothing about it.
    Type* t = visitExprWithExpectedType(e, nullptr).type;
    if (!isAllowedStringInterpolationExprType(t)) {
      throw TypeCheckError(e->getSpan(), "Unsupported type in string interpolation: {}",
                           t != nullptr ? t->toString() : "?");
    }
    node->pushInterpolatedExprType(t);
  }
  Type* type = stringLiteralType(node->getSpan());
  node->setResolvedStrClassType(type->is(BaseType::TY_STRING) ? nullptr : type);
  return ExprResult::of(type);
}

} // namespace lesma
