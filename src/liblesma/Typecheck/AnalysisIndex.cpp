#include <optional>
#include <string>
#include <utility>

#include "llvm/Support/SMLoc.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Symbol/TypeUtils.h"

using namespace lesma;

namespace lesma {
namespace detail_index {
auto indexedTokenKindFromDeclarationKind(ValueDeclarationKind declarationKind)
    -> std::optional<IndexedTokenKind> {
  switch (declarationKind) {
  case ValueDeclarationKind::UNKNOWN:
    return std::nullopt;
  case ValueDeclarationKind::NAMESPACE:
    return IndexedTokenKind::Namespace;
  case ValueDeclarationKind::CLASS:
    return IndexedTokenKind::Class;
  case ValueDeclarationKind::ENUM:
    return IndexedTokenKind::Enum;
  case ValueDeclarationKind::ENUM_MEMBER:
    return IndexedTokenKind::EnumMember;
  case ValueDeclarationKind::TYPE:
  case ValueDeclarationKind::TRAIT:
    return IndexedTokenKind::Type;
  case ValueDeclarationKind::TYPE_PARAMETER:
    return IndexedTokenKind::TypeParameter;
  case ValueDeclarationKind::FUNCTION:
    return IndexedTokenKind::Function;
  case ValueDeclarationKind::METHOD:
    return IndexedTokenKind::Method;
  case ValueDeclarationKind::PARAMETER:
    return IndexedTokenKind::Parameter;
  case ValueDeclarationKind::VARIABLE:
    return IndexedTokenKind::Variable;
  case ValueDeclarationKind::PROPERTY:
    return IndexedTokenKind::Property;
  }
}
} // namespace detail_index

auto indexedTokenKindFromResolvedSymbol(const Value* resolvedSymbol, bool isTypePosition,
                                        bool isMemberAccess, IndexedTokenKind fallbackKind)
    -> IndexedTokenKind {
  if (resolvedSymbol == nullptr) {
    return fallbackKind;
  }
  if (std::optional<IndexedTokenKind> declarationKind =
          detail_index::indexedTokenKindFromDeclarationKind(resolvedSymbol->getDeclarationKind())) {
    return *declarationKind;
  }
  Type* const resolvedType = resolvedSymbol->getType();
  const bool isTypeSymbol = resolvedSymbol->getCategory() == ValueCategory::TYPE_SYMBOL;
  if (isTypePosition || isTypeSymbol) {
    if (resolvedType != nullptr && resolvedType->is(BaseType::TY_GENERIC)) {
      return IndexedTokenKind::TypeParameter;
    }
    if (isTypeSymbol && resolvedType != nullptr && resolvedType->is(BaseType::TY_CLASS)) {
      return IndexedTokenKind::Class;
    }
    if (isTypeSymbol && resolvedType != nullptr && resolvedType->is(BaseType::TY_ENUM)) {
      return IndexedTokenKind::Enum;
    }
    return IndexedTokenKind::Type;
  }
  switch (resolvedSymbol->getCategory()) {
  case ValueCategory::MODULE_SYMBOL:
    return IndexedTokenKind::Namespace;
  case ValueCategory::CALLABLE_SYMBOL:
    return isMemberAccess ? IndexedTokenKind::Method : IndexedTokenKind::Function;
  case ValueCategory::ADDRESSABLE_STORAGE:
  case ValueCategory::DIRECT_VALUE:
    return isMemberAccess ? IndexedTokenKind::Property : fallbackKind;
  case ValueCategory::TYPE_SYMBOL:
    break;
  }
  return fallbackKind;
}

/** Walks one unit's AST and records every name occurrence the LSP needs. */
class AnalysisIndexBuilder {
public:
  AnalysisIndexBuilder(AnalysisIndex& index, const std::string& mainFilePath)
      : index(index), mainFilePath(mainFilePath) {}

  auto statement(const Statement* stmt, bool inClass = false) -> void;

private:
  using Declaration = std::optional<IndexedDeclarationIdentity>;

  static auto makeNameSpan(llvm::SMLoc start, const std::string& name) -> llvm::SMRange {
    if (!start.isValid()) {
      return {};
    }
    return llvm::SMRange{start, llvm::SMLoc::getFromPointer(start.getPointer() + name.size())};
  }

  static auto spanTextEquals(llvm::SMRange span, llvm::StringRef expected) -> bool {
    if (!span.isValid() || span.End.getPointer() < span.Start.getPointer()) {
      return false;
    }
    return llvm::StringRef(span.Start.getPointer(),
                           static_cast<size_t>(span.End.getPointer() - span.Start.getPointer())) ==
           expected;
  }

  /** Where a symbol, field, enum variant or type was declared, if that is known. */
  static auto declarationOf(const DeclarationSite* site) -> Declaration {
    if (site == nullptr || !site->getDeclarationSpan().isValid() ||
        site->getDeclarationFilePath().empty()) {
      return std::nullopt;
    }
    return IndexedDeclarationIdentity{.filePath = site->getDeclarationFilePath(),
                                      .span = site->getDeclarationSpan()};
  }

  static auto pointee(Type* type) -> Type* {
    return type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr
               ? type->getElementType()
               : type;
  }

  auto add(const std::string& name, std::optional<std::string> dotBase, llvm::SMRange span,
           bool isTypePosition, bool isMemberAccess, unsigned modifiers,
           std::optional<IndexedTokenKind> fallbackTokenKind, const Value* resolvedSymbol = nullptr,
           Type* resolvedType = nullptr, Declaration declaration = std::nullopt,
           std::optional<llvm::SMRange> semanticHighlightSpan = std::nullopt,
           Type* flowSensitiveType = nullptr) -> void {
    if (!span.isValid()) {
      return;
    }
    if (!declaration.has_value()) {
      declaration = declarationOf(resolvedSymbol);
    }
    if (semanticHighlightSpan.has_value() && !semanticHighlightSpan->isValid()) {
      semanticHighlightSpan = std::nullopt;
    }
    if (resolvedType == nullptr && resolvedSymbol != nullptr) {
      resolvedType = resolvedSymbol->getType();
    }
    index.symbolOccurrences.push_back(IndexedSymbolOccurrence{
        .name = name,
        .dotBase = std::move(dotBase),
        .span = span,
        .flowSensitiveType = flowSensitiveType,
        .resolvedType = resolvedType,
        .semanticHighlightSpan = semanticHighlightSpan,
        .declaration = std::move(declaration),
        .isTypePosition = isTypePosition,
        .isMemberAccess = isMemberAccess,
        .modifiers = modifiers,
        .fallbackTokenKind = fallbackTokenKind,
    });
  }

  /** The name a declaration introduces. */
  auto declare(const std::string& name, llvm::SMRange span, IndexedTokenKind kind,
               const Value* symbol, bool isTypePosition = false) -> void {
    add(name, std::nullopt, span, isTypePosition, false, analysis_index_modifier::DECLARATION, kind,
        symbol);
  }

  /** A name used as a type (a class, trait bound, impl clause). */
  auto typeUse(const std::string& name, llvm::SMRange span, const Value* symbol) -> void {
    add(name, std::nullopt, span, true, false, 0U,
        indexedTokenKindFromResolvedSymbol(symbol, true, false, IndexedTokenKind::Type), symbol);
  }

  static auto resolvedTypeOf(const Expression* expr) -> Type*;
  static auto memberReceiverName(const Expression* expr) -> std::optional<std::string>;
  static auto memberBaseName(const Expression* expr) -> std::optional<std::string>;
  static auto fieldDeclaration(const Expression* receiver, const std::string& memberName)
      -> Declaration {
    Type* receiverType = pointee(resolvedTypeOf(receiver));
    return receiverType != nullptr
               ? declarationOf(TypeUtils::findFieldInFields(receiverType, memberName))
               : std::nullopt;
  }

  auto genericParams(const std::vector<GenericParamDecl>& params, SymbolTable* scope) -> void;
  auto funcLike(const FuncLikeDeclView& view, llvm::SMRange overloadGlyphSpan, bool inClass)
      -> void;
  auto typeExpr(const TypeExpr* node) -> void;
  auto expression(const Expression* expr) -> void;
  auto callOperands(const FuncCall* call) -> void;
  auto matchPattern(const MatchPattern& pattern) -> void;
  template <typename Range>
  auto expressions(const Range& exprs) -> void {
    for (const auto& expr : exprs) {
      expression(expr);
    }
  }

  AnalysisIndex& index;
  const std::string& mainFilePath;
};

auto AnalysisIndexBuilder::resolvedTypeOf(const Expression* expr) -> Type* {
  if (expr == nullptr) {
    return nullptr;
  }
  if (expr->getLspFlowSensitiveType() != nullptr) {
    return expr->getLspFlowSensitiveType();
  }
  auto typeOf = [](const Value* symbol) -> Type* {
    return symbol != nullptr ? symbol->getType() : nullptr;
  };
  auto returnTypeOf = [&](const FuncCall* call) -> Type* {
    Type* const calleeType = call->getInstantiatedCalleeType() != nullptr
                                 ? call->getInstantiatedCalleeType()
                                 : typeOf(call->getResolvedSymbol());
    return calleeType != nullptr ? calleeType->getReturnType() : nullptr;
  };
  if (auto const* lit = llvm::dyn_cast<Literal>(expr)) {
    return typeOf(lit->getResolvedSymbol());
  }
  if (auto const* sip = llvm::dyn_cast<StringInterpolation>(expr)) {
    return sip->getResolvedStrClassType();
  }
  if (auto const* type = llvm::dyn_cast<TypeExpr>(expr)) {
    return typeOf(type->getResolvedSymbol());
  }
  if (auto const* call = llvm::dyn_cast<FuncCall>(expr)) {
    return returnTypeOf(call);
  }
  if (auto const* lambda = llvm::dyn_cast<LambdaExpr>(expr)) {
    return typeOf(lambda->getResolvedSymbol());
  }
  if (auto const* callExpr = llvm::dyn_cast<CallExpr>(expr)) {
    Type* const calleeType = resolvedTypeOf(callExpr->getCallee());
    return calleeType != nullptr && calleeType->is(BaseType::TY_FUNCTION)
               ? calleeType->getReturnType()
               : nullptr;
  }
  if (auto const* castOp = llvm::dyn_cast<CastOp>(expr)) {
    return resolvedTypeOf(castOp->getType());
  }
  if (auto const* dot = llvm::dyn_cast<DotOp>(expr)) {
    Type* baseType = pointee(resolvedTypeOf(dot->getLeft()));
    if (baseType == nullptr) {
      return nullptr;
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

auto AnalysisIndexBuilder::memberReceiverName(const Expression* expr)
    -> std::optional<std::string> {
  if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    return memberReceiverName(dot->getLeft());
  }
  auto const* lit = llvm::dyn_cast_if_present<Literal>(expr);
  if (lit == nullptr || lit->getType() != TokenType::IDENTIFIER) {
    return std::nullopt;
  }
  return lit->getValue();
}

auto AnalysisIndexBuilder::memberBaseName(const Expression* expr) -> std::optional<std::string> {
  Expression const* baseExpr = expr;
  if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    baseExpr = dot->getLeft();
  }
  Type* const baseType = pointee(resolvedTypeOf(baseExpr));
  return baseType != nullptr && baseType->is(BaseType::TY_ENUM) ? memberReceiverName(baseExpr)
                                                                : std::nullopt;
}

auto AnalysisIndexBuilder::genericParams(const std::vector<GenericParamDecl>& params,
                                         SymbolTable* scope) -> void {
  auto lookup = [scope](const std::string& name) -> Value* {
    return scope != nullptr ? scope->lookup(name) : nullptr;
  };
  for (const GenericParamDecl& param : params) {
    declare(param.name, param.span, IndexedTokenKind::TypeParameter, lookup(param.name), true);
    for (size_t i = 0; i < param.traitBounds.size() && i < param.traitBoundSpans.size(); ++i) {
      typeUse(param.traitBounds[i], param.traitBoundSpans[i], lookup(param.traitBounds[i]));
    }
  }
}

auto AnalysisIndexBuilder::funcLike(const FuncLikeDeclView& view, llvm::SMRange overloadGlyphSpan,
                                    bool inClass) -> void {
  add(view.name, std::nullopt, view.nameSpan, false, false, analysis_index_modifier::DECLARATION,
      inClass ? IndexedTokenKind::Method : IndexedTokenKind::Function, view.resolvedSymbol, nullptr,
      std::nullopt, overloadGlyphSpan);
  if (view.genericParams != nullptr) {
    genericParams(*view.genericParams, view.genericScope);
  }
  for (Parameter* param : view.parameters) {
    declare(param->name, param->nameSpan, IndexedTokenKind::Parameter, param->getResolvedSymbol());
    typeExpr(param->type.get());
  }
  typeExpr(view.returnType);
  statement(view.body);
}

auto AnalysisIndexBuilder::typeExpr(const TypeExpr* node) -> void {
  if (node == nullptr) {
    return;
  }
  const TokenType kind = node->getType();
  if (kind != TokenType::PTR_TYPE && kind != TokenType::FUNC_TYPE &&
      kind != TokenType::TUPLE_TYPE && kind != TokenType::UNION_TYPE) {
    llvm::SMRange span = node->getSpan();
    std::string name = node->getName();
    if (kind == TokenType::LIST_TYPE) {
      name = "list";
      span = makeNameSpan(node->getStart(), name);
    } else if (kind == TokenType::CUSTOM_TYPE && !node->getTypeArgs().empty()) {
      // `dict<K,V>` / `Box<T>`: index only the constructor name so hover/definition match
      // `root->lookup("dict")`, not the full spelling `dict<...>`.
      name = node->getLookupName();
      span = makeNameSpan(node->getStart(), name);
    }
    // Optional-type sugar parses `T?` as `T | null`, but the synthetic `null` arm only has the
    // `?` token span. Skip indexing that synthetic arm so punctuation is not highlighted as a type.
    if (kind != TokenType::NIL || spanTextEquals(span, "null")) {
      typeUse(name, span, node->getResolvedSymbol());
    }
  }
  typeExpr(node->getElementType());
  for (TypeExpr* typeArg : node->getTypeArgs()) {
    typeExpr(typeArg);
  }
  for (TypeExpr* param : node->getParams()) {
    typeExpr(param);
  }
  typeExpr(node->getReturnType());
}

auto AnalysisIndexBuilder::callOperands(const FuncCall* call) -> void {
  for (TypeExpr* typeArg : call->getExplicitTypeArgs()) {
    typeExpr(typeArg);
  }
  expressions(call->getArguments());
}

auto AnalysisIndexBuilder::matchPattern(const MatchPattern& pattern) -> void {
  if (pattern.kind == MatchPatternKind::VALUE) {
    expression(pattern.valueExpr.get());
    return;
  }
  if (pattern.kind != MatchPatternKind::VARIANT) {
    return;
  }
  Type* const enumType = pattern.resolvedEnumType;
  if (!pattern.enumName.empty()) {
    add(pattern.enumName, std::nullopt, pattern.enumNameSpan, true, false, 0U,
        IndexedTokenKind::Enum, nullptr, enumType, declarationOf(enumType));
  }
  const EnumVariant* variant = nullptr;
  if (enumType != nullptr && pattern.resolvedVariantIndex < enumType->getEnumVariants().size()) {
    variant = enumType->getEnumVariants()[pattern.resolvedVariantIndex];
  }
  if (!pattern.variantName.empty()) {
    add(pattern.variantName, pattern.enumName, pattern.variantNameSpan, false, true, 0U,
        IndexedTokenKind::EnumMember, nullptr, enumType, declarationOf(variant));
  }
  if (variant == nullptr) {
    return;
  }
  const auto& payloadTypes = variant->payloadTypes;
  for (size_t i = 0;
       i < pattern.bindings.size() && i < payloadTypes.size() && i < pattern.bindingSpans.size();
       ++i) {
    if (pattern.bindings[i] != "_") {
      add(pattern.bindings[i], std::nullopt, pattern.bindingSpans[i], false, false,
          analysis_index_modifier::DECLARATION, IndexedTokenKind::Variable, nullptr,
          payloadTypes[i],
          IndexedDeclarationIdentity{.filePath = mainFilePath, .span = pattern.bindingSpans[i]});
    }
  }
}

auto AnalysisIndexBuilder::expression(const Expression* expr) -> void {
  if (expr == nullptr) {
    return;
  }
  if (auto const* lit = llvm::dyn_cast<Literal>(expr)) {
    if (lit->getType() == TokenType::IDENTIFIER) {
      Value* const resolvedSymbol = lit->getResolvedSymbol();
      add(lit->getValue(), std::nullopt, lit->getSpan(), false, false, 0U,
          indexedTokenKindFromResolvedSymbol(resolvedSymbol, false, false,
                                             IndexedTokenKind::Variable),
          resolvedSymbol, nullptr, std::nullopt, std::nullopt, lit->getLspFlowSensitiveType());
    } else if (lit->getType() == TokenType::INTEGER &&
               integerLiteralHasExplicitRadix(lit->getValue())) {
      add(lit->getValue(), std::nullopt, lit->getSpan(), false, false, 0U, std::nullopt);
    }
  } else if (auto const* interp = llvm::dyn_cast<StringInterpolation>(expr)) {
    expressions(interp->getExprs());
  } else if (auto const* type = llvm::dyn_cast<TypeExpr>(expr)) {
    typeExpr(type);
  } else if (auto const* call = llvm::dyn_cast<FuncCall>(expr)) {
    add(call->getName(), std::nullopt, makeNameSpan(call->getSpan().Start, call->getName()), false,
        false, 0U, IndexedTokenKind::Function, call->getResolvedSymbol(), nullptr, std::nullopt,
        std::nullopt, call->getInstantiatedCalleeType());
    callOperands(call);
  } else if (auto const* lambda = llvm::dyn_cast<LambdaExpr>(expr)) {
    for (Parameter* param : lambda->getParameters()) {
      declare(param->name, param->nameSpan, IndexedTokenKind::Parameter,
              param->getResolvedSymbol());
      typeExpr(param->type.get());
    }
    typeExpr(lambda->getReturnType());
    if (lambda->isExpressionBody()) {
      expression(lambda->getExpressionBody());
    } else {
      statement(lambda->getBlockBody());
    }
  } else if (auto const* dot = llvm::dyn_cast<DotOp>(expr)) {
    expression(dot->getLeft());
    std::optional<std::string> const dotBase = memberReceiverName(dot->getLeft());
    bool const isEnumMemberAccess = memberBaseName(dot->getLeft()).has_value();
    auto const* rightLit = llvm::dyn_cast_if_present<Literal>(dot->getRight());
    if (rightLit != nullptr && rightLit->getType() == TokenType::IDENTIFIER) {
      // A field of a specialization (`intBox.val` on a `Box<int>`) has the receiver's type
      // arguments, not the template's `T`.
      add(rightLit->getValue(), dotBase, rightLit->getSpan(), false, true, 0U,
          isEnumMemberAccess ? IndexedTokenKind::EnumMember : IndexedTokenKind::Property,
          rightLit->getResolvedSymbol(), nullptr,
          fieldDeclaration(dot->getLeft(), rightLit->getValue()), std::nullopt,
          isEnumMemberAccess ? nullptr : resolvedTypeOf(dot));
    } else if (auto const* rightCall = llvm::dyn_cast_if_present<FuncCall>(dot->getRight())) {
      add(rightCall->getName(), dotBase,
          makeNameSpan(rightCall->getSpan().Start, rightCall->getName()), false, true, 0U,
          IndexedTokenKind::Method, rightCall->getResolvedSymbol(), nullptr,
          isEnumMemberAccess ? fieldDeclaration(dot->getLeft(), rightCall->getName())
                             : std::nullopt,
          std::nullopt, rightCall->getInstantiatedCalleeType());
      callOperands(rightCall);
    } else {
      expression(dot->getRight());
    }
  } else if (auto const* binary = llvm::dyn_cast<BinaryOp>(expr)) {
    expression(binary->getLeft());
    expression(binary->getRight());
  } else if (auto const* subscript = llvm::dyn_cast<SubscriptOp>(expr)) {
    expression(subscript->getLeft());
    for (Expression* index : subscript->getIndices()) {
      expression(index);
    }
  } else if (auto const* callExpr = llvm::dyn_cast<CallExpr>(expr)) {
    expression(callExpr->getCallee());
    expressions(callExpr->getArguments());
  } else if (auto const* unary = llvm::dyn_cast<UnaryOp>(expr)) {
    expression(unary->getExpression());
  } else if (auto const* blockExpr = llvm::dyn_cast<BlockExpr>(expr)) {
    statement(blockExpr->getBody());
    expression(blockExpr->getTailExpr());
  } else if (auto const* tryExpr = llvm::dyn_cast<TryExpr>(expr)) {
    expression(tryExpr->getOperand());
    for (const CatchClause& clause : tryExpr->getClauses()) {
      if (!clause.name.empty()) {
        declare(clause.name, clause.nameSpan, IndexedTokenKind::Variable, clause.binding);
      }
      expression(clause.type.get());
      expression(clause.body.get());
    }
  } else if (auto const* match = llvm::dyn_cast<MatchExpr>(expr)) {
    expression(match->getScrutinee());
    for (const MatchArm& arm : match->getArms()) {
      matchPattern(arm.pattern);
      expression(arm.body.get());
    }
  } else if (auto const* list = llvm::dyn_cast<ListLiteral>(expr)) {
    expressions(list->getElements());
  } else if (auto const* dict = llvm::dyn_cast<DictLiteral>(expr)) {
    expressions(dict->getKeys());
    expressions(dict->getValues());
  } else if (auto const* tup = llvm::dyn_cast<TupleLiteral>(expr)) {
    expressions(tup->getElements());
  } else if (auto const* castOp = llvm::dyn_cast<CastOp>(expr)) {
    expression(castOp->getExpression());
    typeExpr(castOp->getType());
  } else if (auto const* isOp = llvm::dyn_cast<IsOp>(expr)) {
    expression(isOp->getLeft());
    typeExpr(isOp->getRight());
  }
}

auto AnalysisIndexBuilder::statement(const Statement* stmt, bool inClass) -> void {
  if (stmt == nullptr) {
    return;
  }
  if (auto const* varDecl = llvm::dyn_cast<VarDecl>(stmt)) {
    std::vector<Literal*> const names = varDecl->getVarLiterals();
    std::vector<Value*> const symbols = varDecl->getResolvedSymbols();
    for (size_t i = 0; i < names.size(); ++i) {
      if (names[i] == nullptr) {
        continue;
      }
      Value* symbol = nullptr;
      if (i < symbols.size()) {
        symbol = symbols[i];
      } else if (names.size() == 1U) {
        symbol = varDecl->getResolvedSymbol();
      }
      declare(names[i]->getValue(), names[i]->getSpan(), IndexedTokenKind::Variable, symbol);
    }
    typeExpr(varDecl->getType());
    expression(varDecl->getValue());
  } else if (auto const* func = llvm::dyn_cast<FuncDecl>(stmt)) {
    funcLike(makeFuncLikeDeclView(func), func->getOverloadGlyphSpan(), inClass);
  } else if (auto const* ext = llvm::dyn_cast<ExternFuncDecl>(stmt)) {
    funcLike(makeFuncLikeDeclView(ext), {}, false);
  } else if (auto const* traitNode = llvm::dyn_cast<TraitDecl>(stmt)) {
    declare(traitNode->getIdentifier(), traitNode->getNameSpan(), IndexedTokenKind::Type,
            traitNode->getResolvedSymbol(), true);
    genericParams(traitNode->getGenericParamDecls(), nullptr);
    for (FuncDecl* req : traitNode->getRequirements()) {
      statement(req, true);
    }
  } else if (auto const* typeAlias = llvm::dyn_cast<TypeAlias>(stmt)) {
    declare(typeAlias->getIdentifier(), typeAlias->getNameSpan(), IndexedTokenKind::Type,
            typeAlias->getResolvedSymbol(), true);
    typeExpr(typeAlias->getAliasedType());
  } else if (auto const* klass = llvm::dyn_cast<Class>(stmt)) {
    SymbolTable* const genericScope = klass->getGenericScope();
    declare(klass->getIdentifier(), klass->getNameSpan(), IndexedTokenKind::Class,
            klass->getResolvedSymbol(), true);
    genericParams(klass->getGenericParamDecls(), genericScope);
    const auto& implNames = klass->getImplTraitNames();
    const auto& implSpans = klass->getImplTraitSpans();
    const auto& implTypeArgLists = klass->getImplTraitTypeArgs();
    for (size_t ti = 0; ti < implNames.size() && ti < implSpans.size(); ++ti) {
      if (!implSpans[ti].isValid()) {
        continue;
      }
      typeUse(implNames[ti], implSpans[ti],
              genericScope != nullptr ? genericScope->lookup(implNames[ti]) : nullptr);
      if (ti < implTypeArgLists.size()) {
        for (const auto& typeArg : implTypeArgLists[ti]) {
          typeExpr(typeArg.get());
        }
      }
    }
    for (VarDecl* field : klass->getFields()) {
      statement(field, true);
    }
    for (FuncDecl* method : klass->getMethods()) {
      statement(method, true);
    }
  } else if (auto const* enumNode = llvm::dyn_cast<Enum>(stmt)) {
    Value* const enumSymbol = enumNode->getResolvedSymbol();
    declare(enumNode->getIdentifier(), enumNode->getNameSpan(), IndexedTokenKind::Enum, enumSymbol,
            true);
    Type* const enumType = enumSymbol != nullptr ? enumSymbol->getType() : nullptr;
    size_t valueIndex = 0;
    for (const NamedSpan& valueDecl : getEnumValueDecls(enumNode)) {
      const size_t i = valueIndex++;
      add(valueDecl.name, std::nullopt, valueDecl.span, false, false,
          analysis_index_modifier::DECLARATION, IndexedTokenKind::EnumMember, nullptr, nullptr,
          enumType != nullptr && i < enumType->getFields().size()
              ? declarationOf(enumType->getFields()[i])
              : std::nullopt);
    }
    for (FuncDecl* method : enumNode->getMethods()) {
      statement(method, true);
    }
  } else if (auto const* extension = llvm::dyn_cast<Extension>(stmt)) {
    typeExpr(extension->getTarget());
    for (FuncDecl* method : extension->getMethods()) {
      statement(method, true);
    }
  } else if (auto const* importNode = llvm::dyn_cast<Import>(stmt)) {
    llvm::SMRange const aliasSpan = importNode->getAliasSpan();
    for (const NamedSpan& binding : getImportLocalBindings(importNode)) {
      bool const isModuleAlias = aliasSpan.isValid() && binding.name == importNode->getAlias() &&
                                 binding.span.isValid() && binding.span.Start == aliasSpan.Start &&
                                 binding.span.End == aliasSpan.End;
      add(binding.name, std::nullopt, binding.span, false, false,
          analysis_index_modifier::DECLARATION,
          isModuleAlias ? std::optional<IndexedTokenKind>(IndexedTokenKind::Namespace)
                        : std::nullopt);
    }
  } else if (auto const* reExport = llvm::dyn_cast<ReExport>(stmt)) {
    // `export Name as Alias`: a use of the imported name; the alias declares the exported one.
    for (const ImportedNameBinding& binding : reExport->getNames()) {
      add(binding.name, std::nullopt, binding.nameSpan, false, false, 0U, std::nullopt);
      if (!binding.alias.empty()) {
        add(binding.alias, std::nullopt, binding.aliasSpan, false, false,
            analysis_index_modifier::DECLARATION, std::nullopt);
      }
    }
  } else if (auto const* exprStmt = llvm::dyn_cast<ExpressionStatement>(stmt)) {
    expression(exprStmt->getExpression());
  } else if (auto const* ifNode = llvm::dyn_cast<If>(stmt)) {
    expressions(ifNode->getConds());
    for (Compound* block : ifNode->getBlocks()) {
      statement(block);
    }
  } else if (auto const* whileNode = llvm::dyn_cast<While>(stmt)) {
    expression(whileNode->getCond());
    statement(whileNode->getBlock());
  } else if (auto const* forNode = llvm::dyn_cast<ForIn>(stmt)) {
    if (VarDecl* destructure = forNode->getDestructure()) {
      // `for k, v in xs`: the names of a `let k, v = item` whose item is hidden.
      std::vector<Literal*> const names = destructure->getVarLiterals();
      std::vector<Value*> const symbols = destructure->getResolvedSymbols();
      for (size_t i = 0; i < names.size(); ++i) {
        declare(names[i]->getValue(), names[i]->getSpan(), IndexedTokenKind::Variable,
                i < symbols.size() ? symbols[i] : nullptr);
      }
    } else if (Literal* loopVar = forNode->getIdentifier()) {
      declare(loopVar->getValue(), loopVar->getSpan(), IndexedTokenKind::Variable,
              loopVar->getResolvedSymbol());
    }
    expression(forNode->getIterable());
    statement(forNode->getBlock());
  } else if (auto const* assign = llvm::dyn_cast<Assignment>(stmt)) {
    expression(assign->getLeftHandSide());
    expression(assign->getRightHandSide());
  } else if (auto const* ret = llvm::dyn_cast<Return>(stmt)) {
    expression(ret->getValue());
  } else if (auto const* thrown = llvm::dyn_cast<Throw>(stmt)) {
    expression(thrown->getValue());
  } else if (auto const* defer = llvm::dyn_cast<Defer>(stmt)) {
    statement(defer->getStatement());
  } else if (auto const* compound = llvm::dyn_cast<Compound>(stmt)) {
    for (Statement* child : compound->getChildren()) {
      statement(child);
    }
  }
}

auto buildAnalysisIndex(const Compound* ast, llvm::SourceMgr* /*srcMgr*/, unsigned /*bufferId*/,
                        const std::string& mainFilePath) -> AnalysisIndex {
  AnalysisIndex index;
  AnalysisIndexBuilder(index, mainFilePath).statement(ast);
  return index;
}
} // namespace lesma
