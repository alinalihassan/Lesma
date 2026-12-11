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

#include "llvm/ADT/STLExtras.h"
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
  return t != nullptr &&
         (t->isFloatingPoint() ||
          t->isOneOf({BaseType::TY_INT, BaseType::TY_BOOL, BaseType::TY_CLASS, BaseType::TY_ENUM,
                      BaseType::TY_ANY, BaseType::TY_NULL, BaseType::TY_TRAIT_EXISTENTIAL,
                      BaseType::TY_FUNCTION}));
}

auto Typechecker::lookupUnionNarrowedType(const UnionNarrowingStableKey& key) const -> Type* {
  for (const auto& frame : llvm::reverse(unionNarrowingStack)) {
    if (auto it = frame.find(key); it != frame.end()) {
      return it->second;
    }
  }
  return nullptr;
}

auto Typechecker::lookupUnionNarrowedType(Value* sym) const -> Type* {
  return sym != nullptr ? lookupUnionNarrowedType(unionNarrowingStableKeyForSymbol(sym)) : nullptr;
}

auto Typechecker::lookupUnionNarrowedType(const Expression* expr) const -> Type* {
  auto key = tryGetUnionNarrowingKey(expr);
  return key.has_value() ? lookupUnionNarrowedType(*key) : nullptr;
}

auto Typechecker::resolvedTypeIgnoringFlowNarrowing(const Expression* expr) -> Type* {
  auto typeOf = [](const Value* symbol) -> Type* {
    return symbol != nullptr ? symbol->getType() : nullptr;
  };
  auto returnTypeOf = [&](const FuncCall* call) -> Type* {
    Type* const calleeType = typeOf(call->getResolvedSymbol());
    return calleeType != nullptr ? calleeType->getReturnType() : nullptr;
  };
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
    return typeOf(lit->getResolvedSymbol());
  }
  if (auto const* sip = llvm::dyn_cast_if_present<StringInterpolation>(expr)) {
    return sip->getResolvedStrClassType();
  }
  if (auto const* typeExpr = llvm::dyn_cast_if_present<TypeExpr>(expr)) {
    return typeOf(typeExpr->getResolvedSymbol());
  }
  if (auto const* call = llvm::dyn_cast_if_present<FuncCall>(expr)) {
    return returnTypeOf(call);
  }
  if (auto const* lambda = llvm::dyn_cast_if_present<LambdaExpr>(expr)) {
    return typeOf(lambda->getResolvedSymbol());
  }
  if (auto const* castOp = llvm::dyn_cast_if_present<CastOp>(expr)) {
    return resolveType(castOp->getType());
  }
  if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    Type* baseType = resolvedTypeIgnoringFlowNarrowing(dot->getLeft());
    if (baseType == nullptr) {
      return nullptr;
    }
    if (baseType->is(BaseType::TY_PTR) && baseType->getElementType() != nullptr) {
      baseType = baseType->getElementType();
    }
    if (auto const* rightCall = llvm::dyn_cast_if_present<FuncCall>(dot->getRight())) {
      return returnTypeOf(rightCall);
    }
    auto const* rightLit = llvm::dyn_cast_if_present<Literal>(dot->getRight());
    if (rightLit == nullptr || rightLit->getType() != TokenType::IDENTIFIER ||
        !baseType->isNominal()) {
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
  for (auto& frame : unionNarrowingStack) {
    std::erase_if(frame, [&rootKey](const auto& entry) -> bool {
      return UnionNarrowingStableKey::rootsEqual(entry.first, rootKey);
    });
  }
}

auto Typechecker::flattenedUnionNarrowing() const -> UnionNarrowingMap {
  UnionNarrowingMap flat;
  for (const auto& frame : unionNarrowingStack) {
    for (const auto& [key, type] : frame) {
      flat[key] = type;
    }
  }
  return flat;
}

auto Typechecker::narrowAfterAssignment(const std::string& name, Value* sym, TokenType assignOp,
                                        Type* valueType) -> void {
  Type* storage = sym != nullptr ? sym->getType() : nullptr;
  if (storage == nullptr || !storage->is(BaseType::TY_UNION) || unionNarrowingStack.empty() ||
      (sym->getDeclarationKind() != ValueDeclarationKind::VARIABLE &&
       sym->getDeclarationKind() != ValueDeclarationKind::PARAMETER)) {
    return;
  }
  // Only a function's own locals and parameters: a module variable may be changed by any call,
  // and a variable a lambda assigns (it lives in a shared box) by calling that lambda.
  if ((rootScope != nullptr && rootScope->lookup(name) == sym) ||
      sym->getCaptureOrigin()->needsSharedBox()) {
    return;
  }
  Type* narrowed = nullptr;
  if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
    // `x ??= v`: `x` held a value, or now holds `v`.
    narrowed = narrowUnionByExcludingMembers(storage, {types.primitive(BaseType::TY_NULL)});
  } else if (assignOp == TokenType::EQUAL && valueType != nullptr) {
    Type* value = classPointeeOrSelf(valueType);
    for (Type* member : storage->getUnionMembers()) {
      if (member != nullptr && !member->is(BaseType::TY_NULL) && member->isEqual(value)) {
        narrowed = member;
        break;
      }
    }
  }
  if (narrowed != nullptr && !narrowed->isEqual(storage)) {
    unionNarrowingStack.back()[unionNarrowingStableKeyForSymbol(sym)] = narrowed;
  }
}

auto Typechecker::narrowingWhenIfIsSkipped(const If* node) -> std::optional<UnionNarrowingMap> {
  std::vector<Expression*> const conds = node->getConds();
  if (!conds.empty() && llvm::isa_and_present<Else>(conds.back())) {
    return std::nullopt;
  }
  UnionNarrowingMap skipped = flattenedUnionNarrowing();
  for (Expression* cond : conds) {
    UnionNarrowingMap assumed;
    collectUnionNarrowingForConditionAssumption(cond, false, assumed);
    for (auto& [key, type] : assumed) {
      skipped[key] = type;
    }
  }
  return skipped;
}

auto Typechecker::mergeNarrowingAfterIf(const std::vector<UnionNarrowingMap>& fallThroughStates)
    -> UnionNarrowingMap {
  UnionNarrowingMap merged;
  if (fallThroughStates.empty()) {
    return merged; // nothing falls through
  }
  // Only plain variables: a field or element may be changed through another reference.
  for (const auto& [key, type] : fallThroughStates.front()) {
    if (!key.accessPath.empty() || type == nullptr) {
      continue;
    }
    if (std::ranges::all_of(fallThroughStates, [&](const UnionNarrowingMap& state) {
          auto it = state.find(key);
          return it != state.end() && it->second != nullptr && it->second->isEqual(type);
        })) {
      merged[key] = type;
    }
  }
  return merged;
}

auto Typechecker::applyNarrowingAfterIf(UnionNarrowingMap& frame) -> void {
  if (!narrowingAfterIf.has_value()) {
    return;
  }
  for (auto& [key, type] : *narrowingAfterIf) {
    frame[key] = type;
  }
  narrowingAfterIf.reset();
}

auto Typechecker::forgetNarrowingAssignedInLoop(const Compound* body) -> void {
  if (body == nullptr) {
    return;
  }
  std::vector<Value*> roots;
  collectAssignedRoots(body->getChildren(), roots);
  for (Value* root : roots) {
    invalidateUnionNarrowingForSymbol(root);
  }
}

auto Typechecker::collectAssignedRoots(const std::vector<Statement*>& statements,
                                       std::vector<Value*>& roots) -> void {
  for (Statement* stmt : statements) {
    collectAssignedRoots(stmt, roots);
  }
}

auto Typechecker::collectAssignedRoots(const AST* node, std::vector<Value*>& roots) -> void {
  if (node == nullptr) {
    return;
  }
  // A name not in scope yet is declared in the body itself: nothing outside it is narrowed.
  auto rootOf = [&](Expression* target) -> void {
    if (Value* root = rootStorageSymbolForAssignmentLhs(target); root != nullptr) {
      roots.push_back(root);
    }
  };
  if (const auto* assign = llvm::dyn_cast<Assignment>(node)) {
    for (Expression* target : assign->getTargets()) {
      rootOf(target);
    }
    collectAssignedRoots(assign->getRightHandSide(), roots);
  } else if (const auto* comp = llvm::dyn_cast<Compound>(node)) {
    collectAssignedRoots(comp->getChildren(), roots);
  } else if (const auto* ifStmt = llvm::dyn_cast<If>(node)) {
    for (Compound* block : ifStmt->getBlocks()) {
      collectAssignedRoots(block, roots);
    }
  } else if (const auto* loop = llvm::dyn_cast<While>(node)) {
    collectAssignedRoots(loop->getBlock(), roots);
  } else if (const auto* forIn = llvm::dyn_cast<ForIn>(node)) {
    collectAssignedRoots(forIn->getBlock(), roots);
  } else if (const auto* exprStmt = llvm::dyn_cast<ExpressionStatement>(node)) {
    collectAssignedRoots(exprStmt->getExpression(), roots);
  } else if (const auto* decl = llvm::dyn_cast<VarDecl>(node)) {
    collectAssignedRoots(decl->getValue(), roots);
  } else if (const auto* ret = llvm::dyn_cast<Return>(node)) {
    collectAssignedRoots(ret->getValue(), roots);
  } else if (const auto* defer = llvm::dyn_cast<Defer>(node)) {
    collectAssignedRoots(defer->getStatement(), roots);
  } else if (const auto* match = llvm::dyn_cast<MatchExpr>(node)) {
    for (const MatchArm& arm : match->getArms()) {
      collectAssignedRoots(arm.body.get(), roots);
    }
  } else if (const auto* block = llvm::dyn_cast<BlockExpr>(node)) {
    collectAssignedRoots(block->getBody(), roots);
  } else if (const auto* thrown = llvm::dyn_cast<Throw>(node)) {
    collectAssignedRoots(thrown->getValue(), roots);
  } else if (const auto* tryExpr = llvm::dyn_cast<TryExpr>(node)) {
    collectAssignedRoots(tryExpr->getOperand(), roots);
    for (const CatchClause& clause : tryExpr->getClauses()) {
      collectAssignedRoots(clause.body.get(), roots);
    }
  } else if (const auto* lambda = llvm::dyn_cast<LambdaExpr>(node)) {
    collectAssignedRoots(lambda->getBlockBody(), roots);
  }
}

auto Typechecker::isStableSubscriptNarrowingIndex(const Expression* expr) const -> bool {
  auto const* lit = llvm::dyn_cast_if_present<Literal>(expr);
  return lit != nullptr && lit->getType() != TokenType::IDENTIFIER;
}

auto Typechecker::rootStorageSymbolForAssignmentLhs(Expression* lhs) -> Value* {
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(lhs)) {
    if (lit->getType() != TokenType::IDENTIFIER) {
      return nullptr;
    }
    Value* resolved = lit->getResolvedSymbol();
    return resolved != nullptr ? resolved : scope->lookupValue(lit->getValue());
  }
  if (auto* dot = llvm::dyn_cast_if_present<DotOp>(lhs)) {
    return rootStorageSymbolForAssignmentLhs(dot->getLeft());
  }
  if (auto* sub = llvm::dyn_cast_if_present<SubscriptOp>(lhs)) {
    return rootStorageSymbolForAssignmentLhs(sub->getLeft());
  }
  return nullptr;
}

auto Typechecker::markStorageRootReassigned(Expression* lhs) -> void {
  // `t.x = v` changes a value held in the variable itself: an assignment to it, for the lambdas
  // that share it. Through a reference (an object, a list) the variable is unchanged.
  Value* root = rootStorageSymbolForAssignmentLhs(lhs);
  if (root == nullptr || !root->getMutability() || root->getType() == nullptr ||
      (!llvm::isa<Literal>(lhs) &&
       (TypeUtils::isArcReferenceType(root->getType()) || root->getType()->is(BaseType::TY_PTR)))) {
    return;
  }
  root->getCaptureOrigin()->setReassigned(true);
}

auto Typechecker::assignmentStorageTypeForDotLhs(const DotOp* lhs, Type* fallbackType) -> Type* {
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

  ExprResult const left = evalExpr(lhs->getLeft());
  bool dotLeftDenotesTypeName = left.valid() && left.category == ValueCategory::TYPE_SYMBOL;
  Type* base = left.type;
  tryPeelDotReceiverFromNamedImportStub(left, lhs, base, dotLeftDenotesTypeName);
  if (base == nullptr) {
    return fallbackType;
  }
  if (base->is(BaseType::TY_PTR) && base->getElementType() != nullptr) {
    base = base->getElementType();
  }
  if (!base->isNominal()) {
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
    if (!sub->hasSingleIndex() || !appendUnionNarrowingExprKey(out, sub->getLeft())) {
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
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
    if (lit->getType() != TokenType::IDENTIFIER) {
      return std::nullopt;
    }
    Value* root = lit->getResolvedSymbol();
    if (root == nullptr) {
      root = scope->lookupValue(lit->getValue());
    }
    return root != nullptr ? std::optional(unionNarrowingStableKeyForSymbol(root)) : std::nullopt;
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
    std::string indexKey;
    if (!key.has_value() || !sub->hasSingleIndex() ||
        !isStableSubscriptNarrowingIndex(sub->getIndex()) ||
        !appendUnionNarrowingExprKey(indexKey, sub->getIndex())) {
      return std::nullopt;
    }
    key->accessPath += "[" + indexKey + "]";
    return key;
  }
  return std::nullopt;
}

auto Typechecker::tryGetIsOpUnionNarrowingKey(const IsOp* is) const
    -> std::optional<UnionNarrowingStableKey> {
  return is != nullptr ? tryGetUnionNarrowingKey(is->getLeft()) : std::nullopt;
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
  return TypeUtils::makeUnionType(
      std::move(remainder), unionTy,
      [this](std::unique_ptr<Type> u) { return cacheType(std::move(u)); });
}

auto Typechecker::rhsTypeIsUnionMember(Type* unionTy, Type* rhs) -> bool {
  if (rhs == nullptr || unionTy == nullptr) {
    return false;
  }
  return std::ranges::any_of(unionTy->getUnionMembers(),
                             [rhs](Type* m) -> bool { return m->isEqual(rhs); });
}

auto Typechecker::traitOfValueType(Type* type) -> Type* {
  if (type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr) {
    type = type->getElementType();
  }
  return type != nullptr && type->is(BaseType::TY_TRAIT_EXISTENTIAL) ? type : nullptr;
}

auto Typechecker::classImplementsTraitOfValue(Type* traitType, Type* candidate) -> bool {
  Type* cls = classPointeeOrSelf(candidate);
  if (cls == nullptr || !cls->is(BaseType::TY_CLASS)) {
    return false;
  }
  for (Type* base = cls; base != nullptr; base = base->getClassSuperclass()) {
    if (classImplementsTraitType(base, traitType)) {
      return true;
    }
  }
  return false;
}

auto Typechecker::unionCanSatisfyIsCheck(Type* unionTy, Type* rhs) -> bool {
  if (Type* trait = traitOfValueType(unionTy); trait != nullptr) {
    return classImplementsTraitOfValue(trait, rhs);
  }
  if (unionTy != nullptr && unionTy->is(BaseType::TY_CLASS)) {
    Type* sub = classPointeeOrSelf(rhs);
    return sub != nullptr && sub->is(BaseType::TY_CLASS) && TypeUtils::isSubclassOf(sub, unionTy);
  }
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

void Typechecker::appendExcludedTypesFromPriorIsArms(const If* node, unsigned blockIndex,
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
      rhsPrev = resolveType(isPrev->getRight());
    } catch (const TypeCheckError&) {
      continue;
    }
    if (rhsTypeIsUnionMember(unionTy, rhsPrev)) {
      excluded.push_back(rhsPrev);
    }
  }
}

auto Typechecker::resolveIsTestOnUnion(const IsOp* is, bool recoverFromSubjectError)
    -> std::optional<IsTestOnUnion> {
  auto key = tryGetIsOpUnionNarrowingKey(is);
  if (!key.has_value()) {
    return std::nullopt;
  }
  ExprResult subject;
  try {
    subject = evalExpr(is->getLeft());
  } catch (const TypeCheckError&) {
    if (!recoverFromSubjectError) {
      throw;
    }
    return std::nullopt;
  }
  Type* unionTy = subject.type;
  // A trait value is narrowed like a union whose members are the classes implementing the
  // trait: `if e is IoError { e.path }`. Only the positive side: what is left is not a type.
  if (unionTy != nullptr && traitOfValueType(unionTy) != nullptr) {
    return IsTestOnUnion{std::move(*key), traitOfValueType(unionTy)};
  }
  // An object of a class with subclasses: `if error is NotFound { error.path }`.
  if (Type* cls = classPointeeOrSelf(unionTy); cls != nullptr && cls->is(BaseType::TY_CLASS)) {
    return IsTestOnUnion{std::move(*key), cls};
  }
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    return std::nullopt;
  }
  return IsTestOnUnion{std::move(*key), unionTy};
}

auto Typechecker::fillUnionNarrowingForIfBlock(const If* node, unsigned blockIndex,
                                               UnionNarrowingMap& out) -> void {
  if (blockIndex >= node->getBlocks().size()) {
    return;
  }
  Expression* cond = node->getConds()[blockIndex];
  const bool isElse = llvm::isa_and_present<Else>(cond);
  if (isElse && blockIndex == 0) {
    return;
  }
  // An `else` block is narrowed by the `if`'s first condition, assumed false.
  const auto* is = llvm::dyn_cast_if_present<IsOp>(isElse ? node->getConds()[0] : cond);
  auto test = is != nullptr ? resolveIsTestOnUnion(is, false) : std::nullopt;
  if (!test.has_value()) {
    if (!isElse) {
      collectUnionNarrowingForConditionAssumption(cond, true, out);
    } else if (is == nullptr && blockIndex == 1U) {
      // `if cond {...} else {...}`: the else branch runs when `cond` was false.
      collectUnionNarrowingForConditionAssumption(node->getConds()[0], false, out);
    }
    return;
  }
  std::vector<Type*> excluded;
  auto narrowByExcluded = [&]() -> void {
    if (Type* narrowed = narrowUnionByExcludingMembers(test->unionType, excluded)) {
      out[test->key] = narrowed;
    }
  };
  if (isElse) {
    appendExcludedTypesFromPriorIsArms(node, blockIndex, test->key, test->unionType, excluded);
    if (!excluded.empty()) {
      narrowByExcluded();
      return;
    }
  }
  Type* rhsTy = nullptr;
  try {
    rhsTy = resolveType(is->getRight());
  } catch (const TypeCheckError&) {
    return;
  }
  // The block runs when the subject is the tested type: `is` holds, or `is not` failed (else).
  if (is->getOperator() == (isElse ? TokenType::IS_NOT : TokenType::IS)) {
    if (unionCanSatisfyIsCheck(test->unionType, rhsTy)) {
      out[test->key] = rhsTy;
    }
  } else if (!isElse && is->getOperator() == TokenType::IS_NOT) {
    appendExcludedTypesFromPriorIsArms(node, blockIndex, test->key, test->unionType, excluded);
    if (rhsTypeIsUnionMember(test->unionType, rhsTy)) {
      excluded.push_back(rhsTy);
    }
    if (!excluded.empty()) {
      narrowByExcluded();
    }
  }
}

auto Typechecker::fillUnionNarrowingForFollowingStatements(const If* node, UnionNarrowingMap& out)
    -> void {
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
      collectUnionNarrowingForConditionAssumption(node->getConds()[0], false, out);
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
  UnionNarrowingMap assumed;
  collectUnionNarrowingForConditionAssumption(node->getConds()[0], elseExits, assumed);
  eraseNarrowingAssignedIn(node->getBlocks()[elseExits ? 0 : 1]->getChildren(), assumed);
  for (auto& [key, narrowed] : assumed) {
    out[key] = narrowed;
  }
}

auto Typechecker::eraseNarrowingAssignedIn(const std::vector<Statement*>& statements,
                                           UnionNarrowingMap& narrowing) -> void {
  for (Statement* stmt : statements) {
    if (narrowing.empty()) {
      return;
    }
    if (auto* assign = llvm::dyn_cast_if_present<Assignment>(stmt)) {
      for (Expression* target : assign->getTargets()) {
        Value* root = rootStorageSymbolForAssignmentLhs(target);
        if (root == nullptr) {
          narrowing.clear(); // unknown storage: keep nothing
          return;
        }
        const UnionNarrowingStableKey rootKey = unionNarrowingStableRootKeyForSymbol(root);
        std::erase_if(narrowing, [&rootKey](const auto& entry) {
          return UnionNarrowingStableKey::rootsEqual(entry.first, rootKey);
        });
      }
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

auto Typechecker::collectUnionNarrowingForNullComparison(const Expression* subject,
                                                         bool assumeNotNull, UnionNarrowingMap& out)
    -> bool {
  auto key = tryGetUnionNarrowingKey(subject);
  if (!key.has_value()) {
    return false;
  }
  ExprResult evaluated;
  try {
    evaluated = evalExpr(subject);
  } catch (const TypeCheckError&) {
    return false;
  }
  Type* unionTy = evaluated.type;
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

auto Typechecker::collectUnionNarrowingForConditionAssumption(const Expression* cond,
                                                              bool assumeTrue,
                                                              UnionNarrowingMap& out) -> bool {
  if (cond == nullptr) {
    return false;
  }
  bool subjectIsNotNull = false;
  if (const Expression* subject = nullComparisonSubject(cond, subjectIsNotNull);
      subject != nullptr) {
    return collectUnionNarrowingForNullComparison(subject, subjectIsNotNull == assumeTrue, out);
  }
  if (auto const* binary = llvm::dyn_cast_if_present<BinaryOp>(cond)) {
    bool const propagateChildren = (binary->getOperator() == TokenType::AND && assumeTrue) ||
                                   (binary->getOperator() == TokenType::OR && !assumeTrue);
    if (!propagateChildren) {
      return false;
    }
    UnionNarrowingMap leftMap;
    UnionNarrowingMap rightMap;
    bool const leftCollected =
        collectUnionNarrowingForConditionAssumption(binary->getLeft(), assumeTrue, leftMap);
    bool pushedLeft = !leftMap.empty();
    if (pushedLeft) {
      unionNarrowingStack.push_back(leftMap);
    }
    bool const rightCollected =
        collectUnionNarrowingForConditionAssumption(binary->getRight(), assumeTrue, rightMap);
    if (pushedLeft) {
      unionNarrowingStack.pop_back();
    }
    auto mergeNarrowMap = [this](UnionNarrowingMap& dst, const UnionNarrowingMap& src) -> bool {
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
  const bool isTest = is != nullptr && is->getOperator() == TokenType::IS;
  if (is == nullptr || (!isTest && is->getOperator() != TokenType::IS_NOT)) {
    return false;
  }
  auto test = resolveIsTestOnUnion(is, true);
  if (!test.has_value()) {
    return false;
  }
  Type* rhsTy = nullptr;
  try {
    rhsTy = resolveType(is->getRight());
  } catch (const TypeCheckError&) {
    return false;
  }
  // The subject is the tested type when `is` holds or `is not` fails; otherwise it is the rest.
  Type* narrowed = nullptr;
  if (isTest == assumeTrue) {
    narrowed = unionCanSatisfyIsCheck(test->unionType, rhsTy) ? rhsTy : nullptr;
  } else if (rhsTypeIsUnionMember(test->unionType, rhsTy)) {
    narrowed = narrowUnionByExcludingMembers(test->unionType, {rhsTy});
  }
  if (narrowed == nullptr) {
    return false;
  }
  out[test->key] = narrowed;
  return true;
}

auto Typechecker::visit(const CastOp* node) -> ExprResult {
  // The operand has no expected type of its own: in `let h: float32 = 0.1 as float32` the literal
  // is a `float` that the cast converts.
  Type* from = visitExprWithExpectedType(node->getExpression(), nullptr).type;
  Type* to = resolveType(node->getType());
  Type* warningFrom = from;
  if (node->getExpression()->getLspFlowSensitiveType() != nullptr) {
    if (Type* nonFlowType = resolvedTypeIgnoringFlowNarrowing(node->getExpression());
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
  return ExprResult::of(to);
}

auto Typechecker::isRawPointerCast(Type* from, Type* to) -> bool {
  if (from == nullptr || to == nullptr) {
    return false;
  }
  auto isWord = [](Type* t) -> bool { return t->is(BaseType::TY_INT) && t->getIntWidth() == 64U; };
  return (from->isRawPointer() && (to->isRawPointer() || isWord(to))) ||
         (isWord(from) && to->isRawPointer());
}

auto Typechecker::visit(const IsOp* node) -> ExprResult {
  Type* lhsTy = evalExpr(node->getLeft()).type;
  Type* rhsTy = resolveType(node->getRight());
  node->setResolvedRhsType(rhsTy);
  auto classOf = [](Type* type) -> Type* {
    return type->is(BaseType::TY_PTR) && type->getElementType() != nullptr &&
                   type->getElementType()->is(BaseType::TY_CLASS)
               ? type->getElementType()
               : type;
  };
  bool satisfiable = true;
  if (lhsTy != nullptr && lhsTy->is(BaseType::TY_ANY)) {
    if (rhsTy != nullptr && rhsTy->is(BaseType::TY_VOID)) {
      throw TypeCheckError(node->getSpan(), "`is` cannot test `any` against void");
    }
  } else if (lhsTy != nullptr &&
             (lhsTy->is(BaseType::TY_UNION) || traitOfValueType(lhsTy) != nullptr)) {
    // A trait value's class is looked up when the program runs (Codegen::emitTraitValueIsCheck).
    satisfiable = unionCanSatisfyIsCheck(lhsTy, rhsTy);
  } else if (lhsTy != nullptr && rhsTy != nullptr) {
    // The object may be of a subclass, which is known when the program runs.
    Type* const base = classOf(lhsTy);
    Type* const tested = classOf(rhsTy);
    satisfiable =
        base->isEqual(tested) ||
        (base->is(BaseType::TY_CLASS) && tested->is(BaseType::TY_CLASS) &&
         (TypeUtils::isSubclassOf(tested, base) || TypeUtils::isSubclassOf(base, tested)));
  }
  if (!satisfiable) {
    emitWarning(node->getSpan(), node->getOperator() == TokenType::IS ? "Type test is always false"
                                                                      : "Type test is always true");
  }
  return ExprResult::of(types.primitive(BaseType::TY_BOOL));
}

} // namespace lesma
