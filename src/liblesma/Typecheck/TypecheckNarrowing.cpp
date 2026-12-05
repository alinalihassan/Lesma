// Typechecker: flow-sensitive union narrowing (`is` checks, conditions, assignments).
#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"

#include "Typechecker.h"
#include "fmt/format.h"
#include "nameof.hpp"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {

auto Typechecker::isSupportedUnionMemberType(Type* t) -> bool {
  if (t == nullptr) {
    return false;
  }
  return t->is(BaseType::TY_INT) || t->isFloatingPoint() || t->is(BaseType::TY_BOOL) ||
         t->is(BaseType::TY_CLASS) || t->is(BaseType::TY_ENUM) || t->is(BaseType::TY_ANY) ||
         t->is(BaseType::TY_NULL);
}

auto Typechecker::lookupUnionNarrowedType(Value* sym) const -> Type* {
  if (sym == nullptr) {
    return nullptr;
  }
  const UnionNarrowingStableKey key = unionNarrowingStableKeyForSymbol(sym);
  if (!key.declarationSpan.isValid() && key.fallbackAnchor == nullptr) {
    return nullptr;
  }
  for (auto it = unionNarrowingStack.rbegin(); it != unionNarrowingStack.rend(); ++it) {
    auto j = it->find(key);
    if (j != it->end()) {
      return j->second;
    }
  }
  return nullptr;
}

auto Typechecker::lookupUnionNarrowedType(const Expression* expr) const -> Type* {
  auto key = tryGetUnionNarrowingKey(expr);
  if (!key.has_value() || (!key->declarationSpan.isValid() && key->fallbackAnchor == nullptr)) {
    return nullptr;
  }
  for (auto it = unionNarrowingStack.rbegin(); it != unionNarrowingStack.rend(); ++it) {
    if (auto jt = it->find(*key); jt != it->end()) {
      return jt->second;
    }
  }
  return nullptr;
}

auto Typechecker::resolvedTypeIgnoringFlowNarrowing(std::unique_ptr<lesma::Value>& result,
                                                    const Expression* expr) -> Type* {
  if (expr == nullptr) {
    return nullptr;
  }
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
    Value* const resolvedSymbol = lit->getResolvedSymbol();
    return resolvedSymbol != nullptr ? resolvedSymbol->getType() : nullptr;
  }
  if (auto const* sip = llvm::dyn_cast_if_present<StringInterpolation>(expr)) {
    return sip->getResolvedStrClassType();
  }
  if (auto const* typeExpr = llvm::dyn_cast_if_present<TypeExpr>(expr)) {
    Value* const resolvedSymbol = typeExpr->getResolvedSymbol();
    return resolvedSymbol != nullptr ? resolvedSymbol->getType() : nullptr;
  }
  if (auto const* call = llvm::dyn_cast_if_present<FuncCall>(expr)) {
    Value* const resolvedSymbol = call->getResolvedSymbol();
    return resolvedSymbol != nullptr && resolvedSymbol->getType() != nullptr
               ? resolvedSymbol->getType()->getReturnType()
               : nullptr;
  }
  if (auto const* lambda = llvm::dyn_cast_if_present<LambdaExpr>(expr)) {
    Value* const resolvedSymbol = lambda->getResolvedSymbol();
    return resolvedSymbol != nullptr ? resolvedSymbol->getType() : nullptr;
  }
  if (auto const* castOp = llvm::dyn_cast_if_present<CastOp>(expr)) {
    return resolveType(result, castOp->getType());
  }
  if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    Type* baseType = resolvedTypeIgnoringFlowNarrowing(result, dot->getLeft());
    if (baseType == nullptr) {
      return nullptr;
    }
    if (baseType->is(BaseType::TY_PTR) && baseType->getElementType() != nullptr) {
      baseType = baseType->getElementType();
    }
    if (auto const* rightCall = llvm::dyn_cast_if_present<FuncCall>(dot->getRight())) {
      Value* const resolvedSymbol = rightCall->getResolvedSymbol();
      return resolvedSymbol != nullptr && resolvedSymbol->getType() != nullptr
                 ? resolvedSymbol->getType()->getReturnType()
                 : nullptr;
    }
    auto const* rightLit = llvm::dyn_cast_if_present<Literal>(dot->getRight());
    if (rightLit == nullptr || rightLit->getType() != TokenType::IDENTIFIER ||
        !baseType->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      return nullptr;
    }
    return TypeUtils::findTypeInFields(baseType, rightLit->getValue());
  }
  return nullptr;
}

void Typechecker::invalidateUnionNarrowingForSymbol(Value* sym) {
  if (sym == nullptr) {
    return;
  }
  const UnionNarrowingStableKey rootKey = unionNarrowingStableRootKeyForSymbol(sym);
  if (!rootKey.declarationSpan.isValid() && rootKey.fallbackAnchor == nullptr) {
    return;
  }
  for (auto& frame : unionNarrowingStack) {
    for (auto it = frame.begin(); it != frame.end();) {
      if (unionNarrowingSameRoot(it->first, rootKey)) {
        it = frame.erase(it);
      } else {
        ++it;
      }
    }
  }
}

auto Typechecker::isStableSubscriptNarrowingIndex(const Expression* expr) const -> bool {
  auto const* lit = llvm::dyn_cast_if_present<Literal>(expr);
  if (lit == nullptr) {
    return false;
  }
  return lit->getType() != TokenType::IDENTIFIER;
}

auto Typechecker::rootStorageSymbolForAssignmentLhs(Expression* lhs) -> Value* {
  if (lhs == nullptr) {
    return nullptr;
  }
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(lhs)) {
    if (lit->getType() != TokenType::IDENTIFIER) {
      return nullptr;
    }
    if (Value* rs = lit->getResolvedSymbol()) {
      return rs;
    }
    return scope->lookup(lit->getValue());
  }
  if (auto* dot = llvm::dyn_cast_if_present<DotOp>(lhs)) {
    return rootStorageSymbolForAssignmentLhs(dot->getLeft());
  }
  if (auto* sub = llvm::dyn_cast_if_present<SubscriptOp>(lhs)) {
    return rootStorageSymbolForAssignmentLhs(sub->getLeft());
  }
  return nullptr;
}

auto Typechecker::assignmentStorageTypeForDotLhs(std::unique_ptr<lesma::Value>& result,
                                                 const DotOp* lhs, Type* fallbackType) -> Type* {
  if (lhs == nullptr) {
    return fallbackType;
  }
  auto* rightLit = llvm::dyn_cast_if_present<Literal>(lhs->getRight());
  if (rightLit == nullptr || rightLit->getType() != TokenType::IDENTIFIER) {
    return fallbackType;
  }
  if (Value* resolved = rightLit->getResolvedSymbol()) {
    return resolved->getType();
  }

  result = lhs->getLeft()->accept(*this);
  bool dotLeftDenotesTypeName =
      result != nullptr && result->getCategory() == ValueCategory::TYPE_SYMBOL;
  Type* base = result != nullptr ? result->getType() : nullptr;
  tryPeelDotReceiverFromNamedImportStub(result, lhs, base, dotLeftDenotesTypeName);
  if (base == nullptr) {
    return fallbackType;
  }
  if (base->is(BaseType::TY_PTR) && base->getElementType() != nullptr) {
    base = base->getElementType();
  }
  if (!base->is(BaseType::TY_CLASS) && !base->is(BaseType::TY_ENUM)) {
    return fallbackType;
  }

  Field* staticPart = nullptr;
  if (base->is(BaseType::TY_CLASS) && dotLeftDenotesTypeName) {
    staticPart = TypeUtils::findStaticFieldInClass(base, rightLit->getValue());
  }
  Field* field =
      staticPart != nullptr ? staticPart : TypeUtils::findFieldInFields(base, rightLit->getValue());
  return field != nullptr && field->type != nullptr ? field->type : fallbackType;
}

auto Typechecker::normalizeUnionNarrowingIntegerLiteral(const std::string& value) -> std::string {
  if (auto v = parseLesmaIntegerLiteral(value)) {
    return fmt::format("{}", *v);
  }
  return value;
}

auto Typechecker::normalizeUnionNarrowingFloatLiteral(const std::string& value) -> std::string {
  try {
    return fmt::format("{:.17g}", std::stod(value));
  } catch (...) {
    return value;
  }
}

auto Typechecker::appendUnionNarrowingLiteralKey(std::string& out, const Literal* lit) -> bool {
  if (lit == nullptr) {
    return false;
  }
  switch (lit->getType()) {
  case TokenType::IDENTIFIER:
    out += "$" + lit->getValue();
    return true;
  case TokenType::INTEGER:
    out += "#i:" + normalizeUnionNarrowingIntegerLiteral(lit->getValue());
    return true;
  case TokenType::DOUBLE:
    out += "#d:" + normalizeUnionNarrowingFloatLiteral(lit->getValue());
    return true;
  case TokenType::STRING:
    out += fmt::format("#s:{}:{}", lit->getValue().size(), lit->getValue());
    return true;
  case TokenType::BOOL:
  case TokenType::TRUE_:
    out += "#b:true";
    return true;
  case TokenType::FALSE_:
    out += "#b:false";
    return true;
  case TokenType::NIL:
    out += "#n:nil";
    return true;
  default:
    return false;
  }
}

auto Typechecker::appendUnionNarrowingExprKey(std::string& out, const Expression* expr) const
    -> bool {
  if (expr == nullptr) {
    return false;
  }
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
    return appendUnionNarrowingLiteralKey(out, lit);
  }
  if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    auto const* right = llvm::dyn_cast_if_present<Literal>(dot->getRight());
    if (right == nullptr || right->getType() != TokenType::IDENTIFIER ||
        !appendUnionNarrowingExprKey(out, dot->getLeft())) {
      return false;
    }
    out += "." + right->getValue();
    return true;
  }
  if (auto const* sub = llvm::dyn_cast_if_present<SubscriptOp>(expr)) {
    if (!appendUnionNarrowingExprKey(out, sub->getLeft())) {
      return false;
    }
    std::string indexKey;
    if (!appendUnionNarrowingExprKey(indexKey, sub->getIndex())) {
      return false;
    }
    out += "[" + indexKey + "]";
    return true;
  }
  return false;
}

auto Typechecker::tryGetUnionNarrowingKey(const Expression* expr) const
    -> std::optional<UnionNarrowingStableKey> {
  if (expr == nullptr) {
    return std::nullopt;
  }
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
    if (lit->getType() != TokenType::IDENTIFIER) {
      return std::nullopt;
    }
    Value* root = lit->getResolvedSymbol();
    if (root == nullptr) {
      root = scope->lookup(lit->getValue());
    }
    if (root == nullptr) {
      return std::nullopt;
    }
    return unionNarrowingStableKeyForSymbol(root);
  }
  if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    auto key = tryGetUnionNarrowingKey(dot->getLeft());
    auto const* right = llvm::dyn_cast_if_present<Literal>(dot->getRight());
    if (!key.has_value() || right == nullptr || right->getType() != TokenType::IDENTIFIER) {
      return std::nullopt;
    }
    key->accessPath += "." + right->getValue();
    return key;
  }
  if (auto const* sub = llvm::dyn_cast_if_present<SubscriptOp>(expr)) {
    auto key = tryGetUnionNarrowingKey(sub->getLeft());
    if (!key.has_value()) {
      return std::nullopt;
    }
    if (!isStableSubscriptNarrowingIndex(sub->getIndex())) {
      return std::nullopt;
    }
    std::string indexKey;
    if (!appendUnionNarrowingExprKey(indexKey, sub->getIndex())) {
      return std::nullopt;
    }
    key->accessPath += "[" + indexKey + "]";
    return key;
  }
  return std::nullopt;
}

auto Typechecker::tryGetIsOpUnionNarrowingKey(const IsOp* is) const
    -> std::optional<UnionNarrowingStableKey> {
  if (is == nullptr) {
    return std::nullopt;
  }
  return tryGetUnionNarrowingKey(is->getLeft());
}

auto Typechecker::narrowUnionByExcludingMembers(Type* unionTy, const std::vector<Type*>& toExclude)
    -> Type* {
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    return nullptr;
  }
  std::vector<Type*> remainder = unionTy->getUnionMembers();
  unsigned removed = 0U;
  for (Type* ex : toExclude) {
    if (ex == nullptr) {
      continue;
    }
    auto it =
        std::ranges::find_if(remainder, [ex](Type* m) { return m != nullptr && m->isEqual(ex); });
    if (it != remainder.end()) {
      remainder.erase(it);
      ++removed;
    }
  }
  if (removed == 0U || remainder.empty()) {
    return nullptr;
  }
  auto [canonical, displayName] = TypeUtils::canonicalizeUnionMembers(std::move(remainder));
  if (canonical.size() == 1U) {
    return canonical.front();
  }
  if (canonical.empty()) {
    return nullptr;
  }
  auto u = std::make_unique<Type>(BaseType::TY_UNION);
  u->setDisplayName(displayName);
  u->setUnionMembers(std::move(canonical));
  u->setDeclarationSpan(unionTy->getDeclarationSpan());
  u->setDeclarationFilePath(unionTy->getDeclarationFilePath());
  return cacheType(std::move(u));
}

auto Typechecker::rhsTypeIsUnionMember(Type* unionTy, Type* rhs) -> bool {
  if (rhs == nullptr || unionTy == nullptr) {
    return false;
  }
  return std::ranges::any_of(unionTy->getUnionMembers(),
                             [rhs](Type* m) -> bool { return m->isEqual(rhs); });
}

auto Typechecker::unionCanSatisfyIsCheck(Type* unionTy, Type* rhs) -> bool {
  if (rhsTypeIsUnionMember(unionTy, rhs)) {
    return true;
  }
  if (rhs == nullptr || unionTy == nullptr || rhs->is(BaseType::TY_VOID)) {
    return false;
  }
  return std::ranges::any_of(unionTy->getUnionMembers(), [](Type* member) -> bool {
    return member != nullptr && (member->is(BaseType::TY_ANY) || member->toString() == "any");
  });
}

void Typechecker::appendExcludedTypesFromPriorIsArms(std::unique_ptr<lesma::Value>& result,
                                                     const If* node, unsigned blockIndex,
                                                     const UnionNarrowingStableKey& key,
                                                     Type* unionTy, std::vector<Type*>& excluded) {
  for (unsigned i = 0; i < blockIndex; ++i) {
    const auto* isPrev = llvm::dyn_cast_if_present<IsOp>(node->getConds()[i]);
    if (isPrev == nullptr || isPrev->getOperator() != TokenType::IS) {
      continue;
    }
    auto prevKey = tryGetIsOpUnionNarrowingKey(isPrev);
    if (!prevKey.has_value() || *prevKey != key) {
      continue;
    }
    Type* rhsPrev = nullptr;
    try {
      rhsPrev = resolveType(result, isPrev->getRight());
    } catch (const TypeCheckError&) {
      continue;
    }
    if (rhsTypeIsUnionMember(unionTy, rhsPrev)) {
      excluded.push_back(rhsPrev);
    }
  }
}

auto Typechecker::fillUnionNarrowingForIfBlock(
    std::unique_ptr<lesma::Value>& result, const If* node, unsigned blockIndex,
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>& out) -> void {
  if (blockIndex >= node->getBlocks().size()) {
    return;
  }
  Expression* cond = node->getConds()[blockIndex];
  if (llvm::dyn_cast_if_present<Else>(cond) != nullptr) {
    if (blockIndex == 0) {
      return;
    }
    const auto* is0 = llvm::dyn_cast_if_present<IsOp>(node->getConds()[0]);
    if (is0 == nullptr) {
      if (blockIndex == 1U) {
        // `if cond {...} else {...}`: the else branch runs when `cond` was false.
        collectUnionNarrowingForConditionAssumption(result, node->getConds()[0], false, out);
      }
      return;
    }
    auto key = tryGetIsOpUnionNarrowingKey(is0);
    if (!key.has_value()) {
      return;
    }
    result = is0->getLeft()->accept(*this);
    Type* unionTy = result != nullptr ? result->getType() : nullptr;
    if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
      return;
    }
    std::vector<Type*> excluded;
    appendExcludedTypesFromPriorIsArms(result, node, blockIndex, *key, unionTy, excluded);
    if (!excluded.empty()) {
      Type* narrowed = narrowUnionByExcludingMembers(unionTy, excluded);
      if (narrowed != nullptr) {
        if (key->declarationSpan.isValid() || key->fallbackAnchor != nullptr) {
          out[*key] = narrowed;
        }
      }
      return;
    }
    Type* rhsTy = nullptr;
    try {
      rhsTy = resolveType(result, is0->getRight());
    } catch (const TypeCheckError&) {
      return;
    }
    if (is0->getOperator() == TokenType::IS_NOT && unionCanSatisfyIsCheck(unionTy, rhsTy)) {
      if (key->declarationSpan.isValid() || key->fallbackAnchor != nullptr) {
        out[*key] = rhsTy;
      }
    }
    return;
  }
  const auto* is = llvm::dyn_cast_if_present<IsOp>(cond);
  if (is == nullptr) {
    collectUnionNarrowingForConditionAssumption(result, cond, true, out);
    return;
  }
  auto key = tryGetIsOpUnionNarrowingKey(is);
  if (!key.has_value()) {
    collectUnionNarrowingForConditionAssumption(result, cond, true, out);
    return;
  }
  result = is->getLeft()->accept(*this);
  Type* unionTy = result != nullptr ? result->getType() : nullptr;
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    collectUnionNarrowingForConditionAssumption(result, cond, true, out);
    return;
  }
  Type* rhsTy = nullptr;
  try {
    rhsTy = resolveType(result, is->getRight());
  } catch (const TypeCheckError&) {
    return;
  }
  if (is->getOperator() == TokenType::IS) {
    if (unionCanSatisfyIsCheck(unionTy, rhsTy)) {
      if (key->declarationSpan.isValid() || key->fallbackAnchor != nullptr) {
        out[*key] = rhsTy;
      }
    }
  } else if (is->getOperator() == TokenType::IS_NOT) {
    std::vector<Type*> excluded;
    appendExcludedTypesFromPriorIsArms(result, node, blockIndex, *key, unionTy, excluded);
    if (rhsTypeIsUnionMember(unionTy, rhsTy)) {
      excluded.push_back(rhsTy);
    }
    if (!excluded.empty()) {
      Type* narrowed = narrowUnionByExcludingMembers(unionTy, excluded);
      if (narrowed != nullptr) {
        if (key->declarationSpan.isValid() || key->fallbackAnchor != nullptr) {
          out[*key] = narrowed;
        }
      }
    }
  }
}

auto Typechecker::fillUnionNarrowingForFollowingStatements(
    std::unique_ptr<lesma::Value>& result, const If* node,
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>& out) -> void {
  if (node == nullptr || node->getConds().empty() ||
      node->getConds().size() != node->getBlocks().size()) {
    return;
  }
  Compound* thenBlock = node->getBlocks()[0];
  if (thenBlock == nullptr) {
    return;
  }
  bool const thenExits = statementsAlwaysExit(thenBlock->getChildren());
  if (node->getBlocks().size() == 1U) {
    // `if cond { return }`: what follows runs only when `cond` was false.
    if (thenExits) {
      collectUnionNarrowingForConditionAssumption(result, node->getConds()[0], false, out);
    }
    return;
  }
  if (node->getBlocks().size() != 2U ||
      llvm::dyn_cast_if_present<Else>(node->getConds()[1]) == nullptr ||
      node->getBlocks()[1] == nullptr) {
    return;
  }
  bool const elseExits = statementsAlwaysExit(node->getBlocks()[1]->getChildren());
  if (thenExits == elseExits) {
    return;
  }
  // Exactly one branch falls through, so what follows sees that branch's assumption, minus
  // whatever that branch assigned.
  std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                     UnionNarrowingStableKeyEq>
      assumed;
  collectUnionNarrowingForConditionAssumption(result, node->getConds()[0], elseExits, assumed);
  eraseNarrowingAssignedIn(node->getBlocks()[elseExits ? 0 : 1]->getChildren(), assumed);
  for (auto& [key, narrowed] : assumed) {
    out[key] = narrowed;
  }
}

auto Typechecker::eraseNarrowingAssignedIn(
    const std::vector<Statement*>& statements,
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>& narrowing) -> void {
  for (Statement* stmt : statements) {
    if (narrowing.empty()) {
      return;
    }
    if (auto* assign = llvm::dyn_cast_if_present<Assignment>(stmt)) {
      Value* root = rootStorageSymbolForAssignmentLhs(assign->getLeftHandSide());
      if (root == nullptr) {
        narrowing.clear(); // unknown storage: keep nothing
        return;
      }
      const UnionNarrowingStableKey rootKey = unionNarrowingStableRootKeyForSymbol(root);
      std::erase_if(narrowing, [&rootKey](const auto& entry) {
        return unionNarrowingSameRoot(entry.first, rootKey);
      });
    } else if (auto* comp = llvm::dyn_cast_if_present<Compound>(stmt)) {
      eraseNarrowingAssignedIn(comp->getChildren(), narrowing);
    } else if (auto* ifStmt = llvm::dyn_cast_if_present<If>(stmt)) {
      for (Compound* block : ifStmt->getBlocks()) {
        if (block != nullptr) {
          eraseNarrowingAssignedIn(block->getChildren(), narrowing);
        }
      }
    } else if (auto* loop = llvm::dyn_cast_if_present<While>(stmt)) {
      if (loop->getBlock() != nullptr) {
        eraseNarrowingAssignedIn(loop->getBlock()->getChildren(), narrowing);
      }
    } else if (auto* forIn = llvm::dyn_cast_if_present<ForIn>(stmt)) {
      if (forIn->getBlock() != nullptr) {
        eraseNarrowingAssignedIn(forIn->getBlock()->getChildren(), narrowing);
      }
    }
  }
}

auto Typechecker::statementsAlwaysExit(const std::vector<Statement*>& statements) -> bool {
  if (!pathLeadsToEndWithoutReturn(statements, 0)) {
    return true; // every path returns or calls `exit`
  }
  for (Statement* stmt : statements) {
    if (llvm::isa_and_present<Break, Continue>(stmt)) {
      return true;
    }
    if (auto* comp = llvm::dyn_cast_if_present<Compound>(stmt);
        comp != nullptr && statementsAlwaysExit(comp->getChildren())) {
      return true;
    }
    if (auto* ifStmt = llvm::dyn_cast_if_present<If>(stmt)) {
      const auto& conds = ifStmt->getConds();
      bool const hasElse =
          !conds.empty() && llvm::dyn_cast_if_present<Else>(conds.back()) != nullptr;
      if (hasElse && std::ranges::all_of(ifStmt->getBlocks(), [this](Compound* block) {
            return block != nullptr && statementsAlwaysExit(block->getChildren());
          })) {
        return true;
      }
    }
  }
  return false;
}

auto Typechecker::nullComparisonSubject(const Expression* cond, bool& subjectIsNotNull)
    -> const Expression* {
  const auto* binary = llvm::dyn_cast_if_present<BinaryOp>(cond);
  if (binary == nullptr || (binary->getOperator() != TokenType::EQUAL_EQUAL &&
                            binary->getOperator() != TokenType::BANG_EQUAL)) {
    return nullptr;
  }
  auto isNullLiteral = [](const Expression* e) -> bool {
    const auto* lit = llvm::dyn_cast_if_present<Literal>(e);
    return lit != nullptr && lit->getType() == TokenType::NIL;
  };
  subjectIsNotNull = binary->getOperator() == TokenType::BANG_EQUAL;
  if (isNullLiteral(binary->getRight()) && !isNullLiteral(binary->getLeft())) {
    return binary->getLeft();
  }
  if (isNullLiteral(binary->getLeft()) && !isNullLiteral(binary->getRight())) {
    return binary->getRight();
  }
  return nullptr;
}

auto Typechecker::collectUnionNarrowingForNullComparison(
    std::unique_ptr<lesma::Value>& result, const Expression* subject, bool assumeNotNull,
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>& out) -> bool {
  auto key = tryGetUnionNarrowingKey(subject);
  if (!key.has_value() || (!key->declarationSpan.isValid() && key->fallbackAnchor == nullptr)) {
    return false;
  }
  try {
    result = subject->accept(*this);
  } catch (const TypeCheckError&) {
    return false;
  }
  Type* unionTy = result != nullptr ? result->getType() : nullptr;
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    return false;
  }
  Type* nullTy = types.primitive(BaseType::TY_NULL);
  if (!rhsTypeIsUnionMember(unionTy, nullTy)) {
    return false;
  }
  Type* narrowed = assumeNotNull ? narrowUnionByExcludingMembers(unionTy, {nullTy}) : nullTy;
  if (narrowed == nullptr) {
    return false;
  }
  out[*key] = narrowed;
  return true;
}

auto Typechecker::collectUnionNarrowingForConditionAssumption(
    std::unique_ptr<lesma::Value>& result, const Expression* cond, bool assumeTrue,
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>& out) -> bool {
  if (cond == nullptr) {
    return false;
  }
  bool subjectIsNotNull = false;
  if (const Expression* subject = nullComparisonSubject(cond, subjectIsNotNull);
      subject != nullptr) {
    return collectUnionNarrowingForNullComparison(result, subject, subjectIsNotNull == assumeTrue,
                                                  out);
  }
  if (auto const* binary = llvm::dyn_cast_if_present<BinaryOp>(cond)) {
    bool const propagateChildren = (binary->getOperator() == TokenType::AND && assumeTrue) ||
                                   (binary->getOperator() == TokenType::OR && !assumeTrue);
    if (!propagateChildren) {
      return false;
    }
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>
        leftMap;
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>
        rightMap;
    bool const leftCollected =
        collectUnionNarrowingForConditionAssumption(result, binary->getLeft(), assumeTrue, leftMap);
    bool pushedLeft = !leftMap.empty();
    if (pushedLeft) {
      unionNarrowingStack.push_back(leftMap);
    }
    bool const rightCollected = collectUnionNarrowingForConditionAssumption(
        result, binary->getRight(), assumeTrue, rightMap);
    if (pushedLeft) {
      unionNarrowingStack.pop_back();
    }
    auto mergeNarrowMap =
        [this](std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                                  UnionNarrowingStableKeyEq>& dst,
               const std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                                        UnionNarrowingStableKeyEq>& src) -> bool {
      for (const auto& [key, narrowed] : src) {
        auto it = dst.find(key);
        if (it == dst.end() || it->second == nullptr) {
          dst[key] = narrowed;
          continue;
        }
        if (narrowed == nullptr || it->second->isEqual(narrowed)) {
          continue;
        }
        if (isAssignableTo(narrowed, it->second)) {
          it->second = narrowed;
          continue;
        }
        if (isAssignableTo(it->second, narrowed)) {
          continue;
        }
        return false;
      }
      return true;
    };
    if (!mergeNarrowMap(out, leftMap) || !mergeNarrowMap(out, rightMap)) {
      return false;
    }
    return leftCollected || rightCollected;
  }

  const auto* is = llvm::dyn_cast_if_present<IsOp>(cond);
  if (is == nullptr) {
    return false;
  }
  auto key = tryGetIsOpUnionNarrowingKey(is);
  if (!key.has_value() || (!key->declarationSpan.isValid() && key->fallbackAnchor == nullptr)) {
    return false;
  }
  try {
    result = is->getLeft()->accept(*this);
  } catch (const TypeCheckError&) {
    return false;
  }
  Type* unionTy = result != nullptr ? result->getType() : nullptr;
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    return false;
  }
  Type* rhsTy = nullptr;
  try {
    rhsTy = resolveType(result, is->getRight());
  } catch (const TypeCheckError&) {
    return false;
  }
  if (is->getOperator() == TokenType::IS && assumeTrue) {
    if (!unionCanSatisfyIsCheck(unionTy, rhsTy)) {
      return false;
    }
    out[*key] = rhsTy;
    return true;
  }
  if (is->getOperator() == TokenType::IS && !assumeTrue) {
    if (!rhsTypeIsUnionMember(unionTy, rhsTy)) {
      return false;
    }
    Type* narrowed = narrowUnionByExcludingMembers(unionTy, {rhsTy});
    if (narrowed == nullptr) {
      return false;
    }
    out[*key] = narrowed;
    return true;
  }
  if (is->getOperator() == TokenType::IS_NOT && assumeTrue) {
    if (!rhsTypeIsUnionMember(unionTy, rhsTy)) {
      return false;
    }
    Type* narrowed = narrowUnionByExcludingMembers(unionTy, {rhsTy});
    if (narrowed == nullptr) {
      return false;
    }
    out[*key] = narrowed;
    return true;
  }
  if (is->getOperator() == TokenType::IS_NOT && !assumeTrue &&
      unionCanSatisfyIsCheck(unionTy, rhsTy)) {
    out[*key] = rhsTy;
    return true;
  }
  return false;
}

auto Typechecker::visit(const CastOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* from = (result = node->getExpression()->accept(*this))->getType();
  Type* to = (result = node->getType()->accept(*this))->getType();
  Type* warningFrom = from;
  if (node->getExpression()->getLspFlowSensitiveType() != nullptr) {
    if (Type* nonFlowType = resolvedTypeIgnoringFlowNarrowing(result, node->getExpression());
        nonFlowType != nullptr) {
      warningFrom = nonFlowType;
    }
  }
  if (warningFrom != nullptr && to != nullptr && warningFrom->isEqual(to)) {
    emitWarning(node->getSpan(),
                fmt::format("Redundant cast: expression already has type {}", to->toString()));
  }
  if (!isAssignableTo(from, to) &&
      !(from != nullptr && from->is(BaseType::TY_ANY) && to != nullptr &&
        !to->is(BaseType::TY_VOID)) &&
      !isRawPointerCast(from, to)) {
    throw TypeCheckError(node->getSpan(), "Cannot cast from {} to {}",
                         from != nullptr ? from->toString() : "<unknown>",
                         to != nullptr ? to->toString() : "<unknown>");
  }
  result = std::make_unique<Value>(to);
  return result;
}

auto Typechecker::isRawPointerCast(Type* from, Type* to) -> bool {
  if (from == nullptr || to == nullptr) {
    return false;
  }
  auto isWord = [](Type* t) -> bool { return t->is(BaseType::TY_INT) && t->getIntWidth() == 64U; };
  return (from->isRawPointer() && (to->isRawPointer() || isWord(to))) ||
         (isWord(from) && to->isRawPointer());
}

auto Typechecker::visit(const IsOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* lhsTy = (result = node->getLeft()->accept(*this))->getType();
  Type* rhsTy = resolveType(result, node->getRight());
  node->setResolvedRhsType(rhsTy);
  if (lhsTy != nullptr && lhsTy->is(BaseType::TY_ANY)) {
    if (rhsTy != nullptr && rhsTy->is(BaseType::TY_VOID)) {
      throw TypeCheckError(node->getSpan(), "`is` cannot test `any` against void");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
    return result;
  }
  if (lhsTy != nullptr && lhsTy->is(BaseType::TY_UNION)) {
    if (!unionCanSatisfyIsCheck(lhsTy, rhsTy)) {
      emitWarning(node->getSpan(), node->getOperator() == TokenType::IS
                                       ? "Type test is always false"
                                       : "Type test is always true");
      result = std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
      return result;
    }
  }
  if (lhsTy != nullptr && rhsTy != nullptr && !lhsTy->is(BaseType::TY_ANY) &&
      !lhsTy->is(BaseType::TY_UNION)) {
    Type* lhsCmp = lhsTy;
    Type* rhsCmp = rhsTy;
    if (lhsCmp->is(BaseType::TY_PTR) && lhsCmp->getElementType() != nullptr &&
        lhsCmp->getElementType()->is(BaseType::TY_CLASS)) {
      lhsCmp = lhsCmp->getElementType();
    }
    if (rhsCmp->is(BaseType::TY_PTR) && rhsCmp->getElementType() != nullptr &&
        rhsCmp->getElementType()->is(BaseType::TY_CLASS)) {
      rhsCmp = rhsCmp->getElementType();
    }
    bool satisfiable = lhsCmp->isEqual(rhsCmp);
    if (!satisfiable) {
      emitWarning(node->getSpan(), node->getOperator() == TokenType::IS
                                       ? "Type test is always false"
                                       : "Type test is always true");
    }
  }
  result = std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
  return result;
}

} // namespace lesma
