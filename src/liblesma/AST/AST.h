#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llvm/Support/Casting.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"

#include "fmt/core.h"
#include "fmt/format.h"
#include "nameof.hpp"

#include "liblesma/AST/ASTVisitor.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {
class Value;
class SymbolTable;
class Type;

/** Concrete node kind, for LLVM-style RTTI (\c llvm::isa / \c llvm::dyn_cast on AST nodes). */
enum class ASTKind : std::uint8_t {
  // Statement and its subclasses
  Statement,
  Compound,
  Enum,
  Import,
  TypeAlias,
  VarDecl,
  If,
  While,
  ForIn,
  FuncDecl,
  TraitDecl,
  ExternFuncDecl,
  Assignment,
  ExpressionStatement,
  Break,
  Continue,
  Return,
  Defer,
  UnimplementedStatement,
  Class,
  LastStatement = Class,
  // Expression and its subclasses
  Expression,
  Literal,
  StringInterpolation,
  TypeExpr,
  LambdaExpr,
  FuncCall,
  CallExpr,
  SuperExpr,
  BinaryOp,
  SubscriptOp,
  IsOp,
  CastOp,
  MatchExpr,
  BlockExpr,
  UnaryOp,
  ListLiteral,
  DictLiteral,
  TupleLiteral,
  DotOp,
  Else,
  LastExpression = Else,
};

class AST {
  llvm::SMRange loc;

public:
  explicit AST(llvm::SMRange loc) : loc(loc) {}
  virtual ~AST() = default;
  AST(const AST&) = delete;
  auto operator=(const AST&) -> AST& = delete;
  AST(AST&&) = default;
  auto operator=(AST&&) -> AST& = default;
  /** Visit this node; returns what the visitor produced for it (null for statements). */
  virtual auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> = 0;
  [[nodiscard]] virtual auto getKind() const -> ASTKind = 0;

  [[nodiscard]] [[maybe_unused]] auto getSpan() const -> llvm::SMRange { return loc; }
  [[nodiscard]] [[maybe_unused]] auto getStart() const -> llvm::SMLoc { return loc.Start; }
  [[nodiscard]] [[maybe_unused]] auto getEnd() const -> llvm::SMLoc { return loc.End; }

  virtual auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string {
    return fmt::format(
        "{}{}AST[Line({}-{}):Col({}-{})]:\n", prefix, (isTail ? "└──" : "├──"),
        srcMgr->getLineAndColumn(loc.Start).first, srcMgr->getLineAndColumn(loc.End).first,
        srcMgr->getLineAndColumn(loc.Start).second, srcMgr->getLineAndColumn(loc.End).second);
  }
};

class Expression : public AST {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Expression; }
  static auto classof(const AST* node) -> bool {
    return node->getKind() >= ASTKind::Expression && node->getKind() <= ASTKind::LastExpression;
  }

private:
  /** Flow-narrowed type within the current branch; also used by LSP hover. */
  mutable Type* lspFlowSensitiveType = nullptr;

public:
  explicit Expression(llvm::SMRange loc) : AST(loc) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getLspFlowSensitiveType() const -> Type* { return lspFlowSensitiveType; }
  auto setLspFlowSensitiveType(Type* t) const -> void { lspFlowSensitiveType = t; }
};

struct CommentTrivia {
  std::string text;
  llvm::SMRange span;
  unsigned blankLinesBefore = 0;
};

class Statement : public AST {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Statement; }
  static auto classof(const AST* node) -> bool {
    return node->getKind() >= ASTKind::Statement && node->getKind() <= ASTKind::LastStatement;
  }

private:
  std::vector<CommentTrivia> leadingComments;
  std::optional<CommentTrivia> trailingComment;
  unsigned extraBlankLinesBefore = 0;
  unsigned extraBlankLinesAfterLeadingComments = 0;
  std::vector<CommentTrivia> trailingDetachedComments;
  mutable bool usesLaterDeclarations = false;
  unsigned extraBlankLinesBeforeTrailingDetachedComments = 0;

public:
  explicit Statement(llvm::SMRange loc) : AST(loc) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getLeadingComments() const -> const std::vector<CommentTrivia>& {
    return leadingComments;
  }
  auto setLeadingComments(std::vector<CommentTrivia> comments) -> void {
    leadingComments = std::move(comments);
  }

  [[nodiscard]] auto getTrailingComment() const -> const std::optional<CommentTrivia>& {
    return trailingComment;
  }
  auto setTrailingComment(std::optional<CommentTrivia> comment) -> void {
    trailingComment = std::move(comment);
  }

  [[nodiscard]] auto getExtraBlankLinesBefore() const -> unsigned { return extraBlankLinesBefore; }
  auto setExtraBlankLinesBefore(unsigned blankLines) -> void { extraBlankLinesBefore = blankLines; }

  /** Set by the typechecker on a top-level statement that uses a function or class declared
   *  further down the file (`let t = make()` above `func make`): codegen declares those first. */
  [[nodiscard]] auto getUsesLaterDeclarations() const -> bool { return usesLaterDeclarations; }
  auto setUsesLaterDeclarations(bool uses) const -> void { usesLaterDeclarations = uses; }

  /** Blank lines between the leading comments and the statement (after a file header comment). */
  [[nodiscard]] auto getExtraBlankLinesAfterLeadingComments() const -> unsigned {
    return extraBlankLinesAfterLeadingComments;
  }
  auto setExtraBlankLinesAfterLeadingComments(unsigned blankLines) -> void {
    extraBlankLinesAfterLeadingComments = blankLines;
  }

  [[nodiscard]] auto getTrailingDetachedComments() const -> const std::vector<CommentTrivia>& {
    return trailingDetachedComments;
  }
  auto setTrailingDetachedComments(std::vector<CommentTrivia> comments) -> void {
    trailingDetachedComments = std::move(comments);
  }

  [[nodiscard]] auto getExtraBlankLinesBeforeTrailingDetachedComments() const -> unsigned {
    return extraBlankLinesBeforeTrailingDetachedComments;
  }
  auto setExtraBlankLinesBeforeTrailingDetachedComments(unsigned blankLines) -> void {
    extraBlankLinesBeforeTrailingDetachedComments = blankLines;
  }
};

class Literal : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Literal; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Literal; }

private:
  std::string value;
  TokenType type;
  mutable Value* resolvedSymbol = nullptr;
  /** If non-null for STRING literals, codegen emits a boxed stdlib str instance. */
  mutable Type* resolvedStrClassType = nullptr;

public:
  Literal(llvm::SMRange loc, std::string value, TokenType type)
      : Expression(loc), value(std::move(value)), type(type) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getValue() const -> std::string { return value; }
  [[nodiscard]] [[maybe_unused]] auto getType() const -> TokenType { return type; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getResolvedStrClassType() const -> Type* { return resolvedStrClassType; }
  auto setResolvedStrClassType(Type* t) const -> void { resolvedStrClassType = t; }

  auto toString(llvm::SourceMgr* /*srcMgr*/, const std::string& /*prefix*/, bool /*isTail*/) const
      -> std::string override {
    if (type == TokenType::STRING) {
      return '"' + value + '"';
    }
    if (type == TokenType::NIL || type == TokenType::INTEGER || type == TokenType::DOUBLE ||
        type == TokenType::IDENTIFIER || type == TokenType::BOOL) {
      return value;
    }
    return "Unknown literal";
  }
};

/** Interpolated string: chunks[0] + expr[0] + chunks[1] + ... + chunks[n]. */
class StringInterpolation : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::StringInterpolation; }
  static auto classof(const AST* node) -> bool {
    return node->getKind() == ASTKind::StringInterpolation;
  }

private:
  std::vector<std::string> chunks;
  std::vector<std::unique_ptr<Expression>> exprs;
  /** Same as Literal STRING: null => cstr, else boxed stdlib str. */
  mutable Type* resolvedStrClassType = nullptr;
  /** Filled by typechecker; parallel to exprs (for codegen coercion). */
  mutable std::vector<Type*> interpolatedExprTypes;

public:
  StringInterpolation(llvm::SMRange loc, std::vector<std::string> chunks,
                      std::vector<std::unique_ptr<Expression>> exprs)
      : Expression(loc), chunks(std::move(chunks)), exprs(std::move(exprs)) {
    assert(this->chunks.size() == this->exprs.size() + 1U &&
           "StringInterpolation requires exactly one more chunk than expression");
  }
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getChunks() const -> const std::vector<std::string>& { return chunks; }
  [[nodiscard]] auto getExprs() const -> std::vector<Expression*> {
    std::vector<Expression*> out;
    out.reserve(exprs.size());
    for (const auto& e : exprs) {
      out.push_back(e.get());
    }
    return out;
  }
  [[nodiscard]] auto getResolvedStrClassType() const -> Type* { return resolvedStrClassType; }
  auto setResolvedStrClassType(Type* t) const -> void { resolvedStrClassType = t; }

  [[nodiscard]] auto getInterpolatedExprTypes() const -> const std::vector<Type*>& {
    return interpolatedExprTypes;
  }
  auto clearInterpolatedExprTypes() const -> void { interpolatedExprTypes.clear(); }
  auto pushInterpolatedExprType(Type* t) const -> void { interpolatedExprTypes.push_back(t); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string inner;
    for (size_t i = 0; i < exprs.size(); ++i) {
      inner += chunks[i];
      inner += "${";
      inner += exprs[i]->toString(srcMgr, prefix, true);
      inner += "}";
    }
    inner += chunks.back();
    return fmt::format("{}{}StringInterpolation[Line({}-{}):Col({}-{})]: \"{}\"\n", prefix,
                       isTail ? "└──" : "├──", srcMgr->getLineAndColumn(getStart()).first,
                       srcMgr->getLineAndColumn(getEnd()).first,
                       srcMgr->getLineAndColumn(getStart()).second,
                       srcMgr->getLineAndColumn(getEnd()).second, inner);
  }
};

class Compound : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Compound; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Compound; }

private:
  std::vector<std::unique_ptr<Statement>> children;

public:
  explicit Compound(llvm::SMRange loc) : Statement(loc) {}
  explicit Compound(llvm::SMRange loc, std::vector<std::unique_ptr<Statement>> children)
      : Statement(loc), children(std::move(children)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getChildren() const -> std::vector<Statement*> {
    std::vector<Statement*> result;
    result.reserve(children.size());
    for (const auto& child : children) {
      result.push_back(child.get());
    }
    return result;
  }

  [[maybe_unused]] auto addChildren(std::unique_ptr<Statement> ast) -> void {
    children.push_back(std::move(ast));
  }
  auto insertChild(size_t at, std::unique_ptr<Statement> ast) -> void {
    children.insert(children.begin() + static_cast<std::ptrdiff_t>(at), std::move(ast));
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    auto ret = fmt::format(
        "{}{}Compound[Line({}-{}):Col({}-{})]:\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second);
    for (const auto& child : children) {
      ret += child->toString(srcMgr, prefix + (isTail ? "    " : "│   "),
                             child.get() == children.back().get());
    }
    return ret;
  }
};

class TypeExpr : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::TypeExpr; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::TypeExpr; }

private:
  std::string name;
  TokenType type;
  mutable Value* resolvedSymbol = nullptr;

  // Pointer fields
  std::unique_ptr<TypeExpr> elementType;
  std::vector<std::unique_ptr<TypeExpr>> typeArgs;

  // Function fields
  std::vector<std::unique_ptr<TypeExpr>> params;
  std::unique_ptr<TypeExpr> ret;

public:
  TypeExpr(llvm::SMRange loc, std::string name, TokenType type)
      : Expression(loc), name(std::move(name)), type(type), elementType(nullptr), ret(nullptr) {}
  TypeExpr(llvm::SMRange loc, std::string name, TokenType type,
           std::unique_ptr<TypeExpr> elementType)
      : Expression(loc), name(std::move(name)), type(type), elementType(std::move(elementType)),
        ret(nullptr) {}
  TypeExpr(llvm::SMRange loc, std::string name, TokenType type,
           std::vector<std::unique_ptr<TypeExpr>> typeArgs)
      : Expression(loc), name(std::move(name)), type(type), elementType(nullptr),
        typeArgs(std::move(typeArgs)), ret(nullptr) {}
  TypeExpr(llvm::SMRange loc, std::string name, TokenType type,
           std::vector<std::unique_ptr<TypeExpr>> params, std::unique_ptr<TypeExpr> ret)
      : Expression(loc), name(std::move(name)), type(type), elementType(nullptr),
        params(std::move(params)), ret(std::move(ret)) {}
  /** Tuple type `(T1, T2, ...)` / `(T,)`: same `params` as function types, `ret` is null. */
  static auto makeTupleType(llvm::SMRange loc, std::string displayName,
                            std::vector<std::unique_ptr<TypeExpr>> elements)
      -> std::unique_ptr<TypeExpr> {
    return std::make_unique<TypeExpr>(loc, std::move(displayName), TokenType::TUPLE_TYPE,
                                      std::move(elements), std::unique_ptr<TypeExpr>(nullptr));
  }
  /** Union type `T1 | T2 | ...`: `params` are arms, `ret` is null. */
  static auto makeUnionType(llvm::SMRange loc, std::string displayName,
                            std::vector<std::unique_ptr<TypeExpr>> arms)
      -> std::unique_ptr<TypeExpr> {
    return std::make_unique<TypeExpr>(loc, std::move(displayName), TokenType::UNION_TYPE,
                                      std::move(arms), std::unique_ptr<TypeExpr>(nullptr));
  }
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getName() const -> std::string { return name; }
  /** Hands over the type arguments (`int` of `Pair<int>`), for a parser that rebuilds the type. */
  auto takeTypeArgs() -> std::vector<std::unique_ptr<TypeExpr>> { return std::move(typeArgs); }
  /// Base identifier for symbol lookup (e.g. `Pair` for `Pair<int>`). Plain `getName()` keeps the
  /// full generic spelling for display and diagnostics.
  [[nodiscard]] auto getLookupName() const -> std::string {
    if (typeArgs.empty()) {
      return name;
    }
    const auto angle = name.find('<');
    if (angle == std::string::npos) {
      return name;
    }
    return name.substr(0, angle);
  }
  [[nodiscard]] [[maybe_unused]] auto getType() const -> TokenType { return type; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] [[maybe_unused]] auto getElementType() const -> TypeExpr* {
    return elementType.get();
  }
  [[nodiscard]] auto getTypeArgs() const -> std::vector<TypeExpr*> {
    std::vector<TypeExpr*> result;
    result.reserve(typeArgs.size());
    for (const auto& typeArg : typeArgs) {
      result.push_back(typeArg.get());
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getParams() const -> std::vector<TypeExpr*> {
    std::vector<TypeExpr*> result;
    result.reserve(params.size());
    for (const auto& param : params) {
      result.push_back(param.get());
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getReturnType() const -> TypeExpr* { return ret.get(); }

  auto toString(llvm::SourceMgr* /*srcMgr*/, const std::string& /*prefix*/, bool /*isTail*/) const
      -> std::string override {
    return name;
  }
};

struct GenericParamDecl {
  std::string name;
  llvm::SMRange span;
  /** Intersection bounds: `T: A & B` → {"A","B"}. Empty means no trait bound. */
  std::vector<std::string> traitBounds;
  /** Spans for each name in `traitBounds` (same order). */
  std::vector<llvm::SMRange> traitBoundSpans;
};

class FuncDecl;

struct EnumValueDecl {
  std::string name;
  llvm::SMRange span;
  std::vector<std::unique_ptr<TypeExpr>> payloadTypes;
  std::vector<CommentTrivia> leadingComments;
  std::optional<CommentTrivia> trailingComment;
  unsigned extraBlankLinesBefore = 0;

  [[nodiscard]] auto getPayloadTypes() const -> std::vector<TypeExpr*> {
    std::vector<TypeExpr*> out;
    out.reserve(payloadTypes.size());
    for (const auto& payloadType : payloadTypes) {
      out.push_back(payloadType.get());
    }
    return out;
  }
};

class Enum : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Enum; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Enum; }

private:
  std::string identifier;
  llvm::SMRange nameSpan;
  std::vector<GenericParamDecl> genericParams;
  std::vector<EnumValueDecl> values;
  std::vector<llvm::SMRange> valueSpans;
  std::vector<std::unique_ptr<FuncDecl>> methods;
  bool exported;
  mutable Value* resolvedSymbol = nullptr;
  mutable SymbolTable* genericScope = nullptr;

public:
  Enum(llvm::SMRange loc, std::string identifier, llvm::SMRange nameSpan,
       std::vector<GenericParamDecl> genericParams, std::vector<EnumValueDecl> values,
       std::vector<std::unique_ptr<FuncDecl>> methods, bool exported);
  ~Enum();
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getIdentifier() const -> std::string { return identifier; }
  [[nodiscard]] [[maybe_unused]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    std::vector<std::string> result;
    result.reserve(genericParams.size());
    for (const auto& param : genericParams) {
      result.push_back(param.name);
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getValues() const -> std::vector<std::string> {
    std::vector<std::string> out;
    out.reserve(values.size());
    for (const EnumValueDecl& value : values) {
      out.push_back(value.name);
    }
    return out;
  }
  [[nodiscard]] [[maybe_unused]] auto getValueSpans() const -> const std::vector<llvm::SMRange>& {
    return valueSpans;
  }
  [[nodiscard]] auto getValueDecls() const -> const std::vector<EnumValueDecl>& { return values; }
  [[nodiscard]] auto getMethods() const -> std::vector<FuncDecl*>;
  auto setValueTrivia(size_t index, unsigned extraBlankLines,
                      std::vector<CommentTrivia> leadingComments,
                      std::optional<CommentTrivia> trailingComment) -> void {
    if (index >= values.size()) {
      return;
    }
    values[index].extraBlankLinesBefore = extraBlankLines;
    values[index].leadingComments = std::move(leadingComments);
    values[index].trailingComment = std::move(trailingComment);
  }
  [[nodiscard]] [[maybe_unused]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getGenericScope() const -> SymbolTable* { return genericScope; }
  auto setGenericScope(SymbolTable* scopePtr) const -> void { genericScope = scopePtr; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::ostringstream imploded;
    for (size_t i = 0; i < values.size(); ++i) {
      imploded << values[i].name;
      if (i + 1U < values.size()) {
        imploded << ", ";
      }
    }
    return fmt::format("{}{}Enum[Line({}-{}):Col({}-{})]: {} with: {}\n", prefix,
                       isTail ? "└──" : "├──", srcMgr->getLineAndColumn(getStart()).first,
                       srcMgr->getLineAndColumn(getEnd()).first,
                       srcMgr->getLineAndColumn(getStart()).second,
                       srcMgr->getLineAndColumn(getEnd()).second, identifier, imploded.str());
  }
};

struct ImportedNameBinding {
  std::string name;
  std::string alias;
  llvm::SMRange nameSpan;
  llvm::SMRange aliasSpan;
};

class Import : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Import; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Import; }

private:
  std::string filePath;
  std::string alias;
  llvm::SMRange aliasSpan;
  std::vector<ImportedNameBinding> importedNames;
  bool std;
  bool importAll;
  bool importToScope;

public:
  Import(llvm::SMRange loc, std::string filePath, std::string alias, llvm::SMRange aliasSpan,
         bool std, bool importAll, bool importToScope,
         std::vector<ImportedNameBinding> importedNames)
      : Statement(loc), filePath(std::move(filePath)), alias(std::move(alias)),
        aliasSpan(aliasSpan), importedNames(std::move(importedNames)), std(std),
        importAll(importAll), importToScope(importToScope) {};
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getFilePath() const -> std::string { return filePath; }
  [[nodiscard]] [[maybe_unused]] auto getAlias() const -> std::string { return alias; }
  [[nodiscard]] [[maybe_unused]] auto getAliasSpan() const -> llvm::SMRange { return aliasSpan; }
  [[nodiscard]] [[maybe_unused]] auto getImportAll() const -> bool { return importAll; }
  [[nodiscard]] [[maybe_unused]] auto getImportScope() const -> bool { return importToScope; }
  [[nodiscard]] [[maybe_unused]] auto getImportedNames() const
      -> const std::vector<ImportedNameBinding>& {
    return importedNames;
  }
  [[nodiscard]] [[maybe_unused]] auto isStd() const -> bool { return std; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}Import[Line({}-{}):Col({}-{})]: {} as {} from {}\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        filePath, alias, std ? "std" : "file");
  }
};

class TypeAlias : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::TypeAlias; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::TypeAlias; }

private:
  std::string identifier;
  llvm::SMRange nameSpan;
  std::unique_ptr<TypeExpr> aliasedType;
  bool exported;
  mutable Value* resolvedSymbol = nullptr;

public:
  TypeAlias(llvm::SMRange loc, std::string identifier, llvm::SMRange nameSpan,
            std::unique_ptr<TypeExpr> aliasedType, bool exported)
      : Statement(loc), identifier(std::move(identifier)), nameSpan(nameSpan),
        aliasedType(std::move(aliasedType)), exported(exported) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getIdentifier() const -> std::string { return identifier; }
  [[nodiscard]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getAliasedType() const -> TypeExpr* { return aliasedType.get(); }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* value) const -> void { resolvedSymbol = value; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}TypeAlias[Line({}-{}):Col({}-{})]: {} = {}\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        identifier, aliasedType != nullptr ? aliasedType->getName() : "<missing>");
  }
};

class VarDecl : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::VarDecl; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::VarDecl; }

private:
  std::vector<std::unique_ptr<Literal>> vars;
  std::unique_ptr<TypeExpr> type;
  std::unique_ptr<Expression> expr;
  bool isMutable;
  bool exported = false;
  /** Class body only: field is visible only inside methods of the declaring class. */
  bool isPrivate = false;
  /** Class body only: one shared storage for the class (`static let` / `static var`). */
  bool isStatic = false;
  /** Set by typechecker: one entry per `vars` (unpack) or one for a simple `let`. */
  mutable std::vector<Value*> resolvedSymbols;

public:
  VarDecl(llvm::SMRange loc, std::vector<std::unique_ptr<Literal>> vars,
          std::unique_ptr<TypeExpr> type, std::unique_ptr<Expression> expr, bool isMutable,
          bool exportedArg = false, bool privateField = false, bool staticField = false)
      : Statement(loc), vars(std::move(vars)), type(std::move(type)), expr(std::move(expr)),
        isMutable(isMutable), exported(exportedArg), isPrivate(privateField),
        isStatic(staticField) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getIdentifier() const -> Literal* {
    if (vars.empty()) {
      return nullptr;
    }
    assert(vars.size() == 1U && "getIdentifier() is only valid for a single-name VarDecl");
    return vars.front().get();
  }
  [[nodiscard]] auto getVarLiterals() const -> std::vector<Literal*> {
    std::vector<Literal*> out;
    out.reserve(vars.size());
    for (const auto& v : vars) {
      out.push_back(v.get());
    }
    return out;
  }
  [[nodiscard]] [[maybe_unused]] auto getType() const -> TypeExpr* { return type.get(); }
  [[nodiscard]] [[maybe_unused]] auto getValue() const -> Expression* { return expr.get(); }
  [[nodiscard]] [[maybe_unused]] auto getMutability() const -> bool { return isMutable; }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getIsPrivate() const -> bool { return isPrivate; }
  [[nodiscard]] auto getIsStatic() const -> bool { return isStatic; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* {
    if (resolvedSymbols.empty()) {
      return nullptr;
    }
    assert(resolvedSymbols.size() == 1U &&
           "getResolvedSymbol() is only valid when VarDecl has a single resolved symbol");
    return resolvedSymbols.front();
  }
  [[nodiscard]] auto getResolvedSymbols() const -> const std::vector<Value*>& {
    return resolvedSymbols;
  }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbols = {v}; }
  auto setResolvedSymbols(std::vector<Value*> syms) const -> void {
    resolvedSymbols = std::move(syms);
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}VarDecl[Line({}-{}):Col({}-{})]: {}{}{}\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        [&]() -> std::string {
          std::string names;
          for (size_t i = 0; i < vars.size(); ++i) {
            if (i > 0) {
              names += ", ";
            }
            names += vars[i]->toString(srcMgr, prefix, isTail);
          }
          return names;
        }(),
        (type ? ": " + type->toString(srcMgr, prefix, isTail) : ""),
        (expr ? " = " + expr->toString(srcMgr, prefix, isTail) : ""));
  }
};

class If : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::If; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::If; }

private:
  std::vector<std::unique_ptr<Expression>> conds;
  std::vector<std::unique_ptr<Compound>> blocks;
  std::vector<std::vector<CommentTrivia>> branchLeadingComments;
  std::vector<unsigned> branchExtraBlankLinesBefore;

public:
  If(llvm::SMRange loc, std::vector<std::unique_ptr<Expression>> conds,
     std::vector<std::unique_ptr<Compound>> blocks)
      : Statement(loc), conds(std::move(conds)), blocks(std::move(blocks)),
        branchLeadingComments(this->conds.size()),
        branchExtraBlankLinesBefore(this->conds.size(), 0U) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getConds() const -> std::vector<Expression*> {
    std::vector<Expression*> result;
    result.reserve(conds.size());
    for (const auto& cond : conds) {
      result.push_back(cond.get());
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getBlocks() const -> std::vector<Compound*> {
    std::vector<Compound*> result;
    result.reserve(blocks.size());
    for (const auto& block : blocks) {
      result.push_back(block.get());
    }
    return result;
  }

  [[nodiscard]] auto getBranchLeadingComments(size_t index) const
      -> const std::vector<CommentTrivia>& {
    static const std::vector<CommentTrivia> empty;
    if (index >= branchLeadingComments.size()) {
      return empty;
    }
    return branchLeadingComments[index];
  }
  [[nodiscard]] auto getBranchExtraBlankLinesBefore(size_t index) const -> unsigned {
    if (index >= branchExtraBlankLinesBefore.size()) {
      return 0;
    }
    return branchExtraBlankLinesBefore[index];
  }
  auto setBranchTrivia(size_t index, unsigned extraBlankLines, std::vector<CommentTrivia> comments)
      -> void {
    if (index >= branchLeadingComments.size()) {
      branchLeadingComments.resize(index + 1U);
      branchExtraBlankLinesBefore.resize(index + 1U, 0U);
    }
    branchLeadingComments[index] = std::move(comments);
    branchExtraBlankLinesBefore[index] = extraBlankLines;
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    auto ret = fmt::format(
        "{}{}If[Line({}-{}):Col({}-{})]:\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second);
    for (unsigned long i = 0; i < conds.size(); i++) {
      ret += fmt::format(
          "{}{}Cond: {}\n{}", prefix + (isTail ? "    " : "│   "),
          i == conds.size() - 1 ? "└──" : "├──",
          conds[i]->toString(srcMgr, prefix + (isTail ? "    " : "│   "), i == conds.size() - 1),
          blocks[i]->toString(srcMgr,
                              prefix + (isTail ? "    " : "│   ") +
                                  (i == conds.size() - 1 ? "    " : "│   "),
                              true));
    }

    return ret;
  }
};

class While : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::While; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::While; }

private:
  std::unique_ptr<Expression> cond;
  std::unique_ptr<Compound> block;

public:
  While(llvm::SMRange loc, std::unique_ptr<Expression> cond, std::unique_ptr<Compound> block)
      : Statement(loc), cond(std::move(cond)), block(std::move(block)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getCond() const -> Expression* { return cond.get(); }
  [[nodiscard]] [[maybe_unused]] auto getBlock() const -> Compound* { return block.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}While[Line({}-{}):Col({}-{})]:\n{}{}Cond: {}\n{}", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        prefix + (isTail ? "    " : "│   "), "└──", cond->toString(srcMgr, prefix, true),
        block->toString(srcMgr, prefix + (isTail ? "        " : "│       "), true));
  }
};

class ForIn : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::ForIn; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::ForIn; }

private:
  std::unique_ptr<Literal> var;
  std::unique_ptr<Expression> iterable;
  std::unique_ptr<Compound> block;
  mutable SymbolTable* bodyScope = nullptr;

public:
  ForIn(llvm::SMRange loc, std::unique_ptr<Literal> var, std::unique_ptr<Expression> iterable,
        std::unique_ptr<Compound> block)
      : Statement(loc), var(std::move(var)), iterable(std::move(iterable)),
        block(std::move(block)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getIdentifier() const -> Literal* { return var.get(); }
  [[nodiscard]] auto getIterable() const -> Expression* { return iterable.get(); }
  [[nodiscard]] auto getBlock() const -> Compound* { return block.get(); }
  [[nodiscard]] auto getBodyScope() const -> SymbolTable* { return bodyScope; }
  auto setBodyScope(SymbolTable* scope) const -> void { bodyScope = scope; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}ForIn[Line({}-{}):Col({}-{})]: {} in {}\n{}", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        var->toString(srcMgr, prefix, true), iterable->toString(srcMgr, prefix, true),
        block->toString(srcMgr, prefix + (isTail ? "    " : "│   "), true));
  }
};

class Parameter {
public:
  std::string name;
  llvm::SMRange nameSpan;
  std::unique_ptr<TypeExpr> type;
  bool optional;
  std::unique_ptr<Expression> defaultVal;
  mutable Value* resolvedSymbol = nullptr;

  Parameter(std::string name, llvm::SMRange nameSpan, std::unique_ptr<TypeExpr> type = nullptr,
            bool optional = false, std::unique_ptr<Expression> defaultVal = nullptr)
      : name(std::move(name)), nameSpan(nameSpan), type(std::move(type)), optional(optional),
        defaultVal(std::move(defaultVal)) {}

  Parameter(const Parameter&) = delete;
  auto operator=(const Parameter&) -> Parameter& = delete;
  Parameter(Parameter&&) = default;
  auto operator=(Parameter&&) -> Parameter& = default;
  ~Parameter() = default;
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
};

class FuncDecl : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::FuncDecl; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::FuncDecl; }

private:
  std::string name;
  llvm::SMRange nameSpan;
  /** Span of overload tokens only (`+`, `[]`, …), excluding the `operator` keyword; invalid if N/A.
   */
  llvm::SMRange overloadGlyphSpan;
  std::vector<GenericParamDecl> genericParams;
  std::unique_ptr<TypeExpr> returnType;
  std::vector<std::unique_ptr<Parameter>> parameters;
  std::unique_ptr<Compound> body;
  bool varargs;
  bool exported;
  /** Class body only: method is visible only inside methods of the declaring class. */
  bool isPrivate = false;
  /** Class body: must be true to override an inherited instance method (same name + parameters). */
  bool declaresOverload = false;
  bool bodySkipped = false;
  /** Declared `async func`, as the formatter's parse keeps it. */
  bool asyncFunc = false;
  /** An `async func` after Parser::lowerAsyncBody: a function returning its task, emitted as a
   *  coroutine (Codegen::emitCoroutineBegin). */
  bool coroutine = false;
  /** Class body: no implicit `self` (`static func`). */
  bool isStatic = false;
  /** Set by typechecker: the symbol for this overload (used by LSP for hover/definition). */
  mutable Value* resolvedSymbol = nullptr;
  mutable SymbolTable* genericScope = nullptr;

public:
  FuncDecl(llvm::SMRange loc, std::string name, llvm::SMRange nameSpan,
           llvm::SMRange overloadGlyphSpan, std::vector<GenericParamDecl> genericParams,
           std::unique_ptr<TypeExpr> returnType, std::vector<std::unique_ptr<Parameter>> parameters,
           std::unique_ptr<Compound> body, bool varargs, bool exported, bool methodPrivate = false,
           bool inheritanceOverload = false, bool methodStatic = false)
      : Statement(loc), name(std::move(name)), nameSpan(nameSpan),
        overloadGlyphSpan(overloadGlyphSpan), genericParams(std::move(genericParams)),
        returnType(std::move(returnType)), parameters(std::move(parameters)), body(std::move(body)),
        varargs(varargs), exported(exported), isPrivate(methodPrivate),
        declaresOverload(inheritanceOverload), isStatic(methodStatic) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getName() const -> std::string { return name; }
  [[nodiscard]] [[maybe_unused]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getIsPrivate() const -> bool { return isPrivate; }
  [[nodiscard]] auto getDeclaresOverload() const -> bool { return declaresOverload; }
  [[nodiscard]] auto getIsStatic() const -> bool { return isStatic; }
  [[nodiscard]] auto getOverloadGlyphSpan() const -> llvm::SMRange { return overloadGlyphSpan; }
  [[nodiscard]] [[maybe_unused]] auto getGenericParams() const -> std::vector<std::string> {
    std::vector<std::string> result;
    result.reserve(genericParams.size());
    for (const auto& param : genericParams) {
      result.push_back(param.name);
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getGenericParamDecls() const
      -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] [[maybe_unused]] auto getReturnType() const -> TypeExpr* {
    return returnType.get();
  }
  [[nodiscard]] [[maybe_unused]] auto getParameters() const -> std::vector<Parameter*> {
    std::vector<Parameter*> result;
    result.reserve(parameters.size());
    for (const auto& param : parameters) {
      result.push_back(param.get());
    }
    return result;
  }
  /** The body; null for a declaration without one, and for a body the parser skipped. */
  [[nodiscard]] [[maybe_unused]] auto getBody() const -> Compound* { return body.get(); }
  /** Whether the function has a body (also when the parser skipped it). */
  [[nodiscard]] auto hasBody() const -> bool { return body != nullptr || bodySkipped; }
  /** The parser left the body out (Parser::setSkipFunctionBodies): nothing may check or
   *  generate it. */
  [[nodiscard]] auto isBodySkipped() const -> bool { return bodySkipped; }
  auto markBodySkipped() -> void { bodySkipped = true; }
  [[nodiscard]] auto isAsync() const -> bool { return asyncFunc; }
  auto markAsync() -> void { asyncFunc = true; }
  [[nodiscard]] auto isCoroutine() const -> bool { return coroutine; }
  auto markCoroutine() -> void { coroutine = true; }
  [[nodiscard]] [[maybe_unused]] auto getVarArgs() const -> bool { return varargs; }
  [[nodiscard]] [[maybe_unused]] auto isExported() const -> bool { return exported; }
  /** Symbol for this declaration (set by typechecker; used by LSP for overload resolution). */
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getGenericScope() const -> SymbolTable* { return genericScope; }
  auto setGenericScope(SymbolTable* scopePtr) const -> void { genericScope = scopePtr; }
  /** Trait method with a body is a default implementation; signature-only (no body) is a
   * requirement (same shape as `func extern`). */
  [[nodiscard]] auto hasTraitDefaultImplementation() const -> bool { return body != nullptr; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    auto ret = fmt::format("{}{}FuncDecl[Line({}-{}):Col({}-{})]: {}(", prefix,
                           isTail ? "└──" : "├──", srcMgr->getLineAndColumn(getStart()).first,
                           srcMgr->getLineAndColumn(getEnd()).first,
                           srcMgr->getLineAndColumn(getStart()).second,
                           srcMgr->getLineAndColumn(getEnd()).second, name);
    for (const auto& param : parameters) {
      ret += param->name + ": " +
             (param->type != nullptr ? param->type->toString(srcMgr, prefix, isTail) : "?") +
             (param->defaultVal == nullptr
                  ? ""
                  : fmt::format("= {}", param->defaultVal->toString(srcMgr, prefix, isTail)));
      if (param.get() != parameters.back().get()) {
        ret += ", ";
      }
    }
    if (!genericParams.empty()) {
      ret += "[";
      for (size_t i = 0; i < genericParams.size(); ++i) {
        ret += genericParams[i].name;
        if (i + 1U < genericParams.size()) {
          ret += ", ";
        }
      }
      ret += "]";
    }
    if (varargs) {
      ret += ", ...";
    }
    ret += fmt::format(") -> {}", returnType->toString(srcMgr, prefix, isTail));
    if (body != nullptr) {
      ret += fmt::format("\n{}", body->toString(srcMgr, prefix + (isTail ? "    " : "│   "), true));
    } else {
      ret += "\n";
    }
    return ret;
  }
};

inline Enum::Enum(llvm::SMRange loc, std::string identifier, llvm::SMRange nameSpan,
                  std::vector<GenericParamDecl> genericParams, std::vector<EnumValueDecl> values,
                  std::vector<std::unique_ptr<FuncDecl>> methods, bool exported)
    : Statement(loc), identifier(std::move(identifier)), nameSpan(nameSpan),
      genericParams(std::move(genericParams)), values(std::move(values)),
      methods(std::move(methods)), exported(exported) {
  valueSpans.reserve(this->values.size());
  for (const EnumValueDecl& value : this->values) {
    valueSpans.push_back(value.span);
  }
}

inline Enum::~Enum() = default;

inline auto Enum::getMethods() const -> std::vector<FuncDecl*> {
  std::vector<FuncDecl*> out;
  out.reserve(methods.size());
  for (const auto& method : methods) {
    out.push_back(method.get());
  }
  return out;
}

class TraitDecl : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::TraitDecl; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::TraitDecl; }

private:
  std::string identifier;
  llvm::SMRange nameSpan;
  std::vector<GenericParamDecl> genericParams;
  std::vector<std::unique_ptr<FuncDecl>> requirements;
  bool exported;
  mutable Value* resolvedSymbol = nullptr;

public:
  TraitDecl(llvm::SMRange loc, std::string identifier, llvm::SMRange nameSpan,
            std::vector<GenericParamDecl> genericParams,
            std::vector<std::unique_ptr<FuncDecl>> requirements, bool exported)
      : Statement(loc), identifier(std::move(identifier)), nameSpan(nameSpan),
        genericParams(std::move(genericParams)), requirements(std::move(requirements)),
        exported(exported) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getIdentifier() const -> std::string { return identifier; }
  [[nodiscard]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    std::vector<std::string> result;
    result.reserve(genericParams.size());
    for (const auto& param : genericParams) {
      result.push_back(param.name);
    }
    return result;
  }
  [[nodiscard]] auto getRequirements() const -> std::vector<FuncDecl*> {
    std::vector<FuncDecl*> out;
    out.reserve(requirements.size());
    for (const auto& r : requirements) {
      out.push_back(r.get());
    }
    return out;
  }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string req;
    for (const auto& r : requirements) {
      req += r->toString(srcMgr, prefix + (isTail ? "    " : "│   "),
                         r.get() == requirements.back().get());
    }
    return fmt::format("{}{}Trait[Line({}-{}):Col({}-{})]: {}\n{}", prefix, isTail ? "└──" : "├──",
                       srcMgr->getLineAndColumn(getStart()).first,
                       srcMgr->getLineAndColumn(getEnd()).first,
                       srcMgr->getLineAndColumn(getStart()).second,
                       srcMgr->getLineAndColumn(getEnd()).second, identifier, req);
  }
};

class ExternFuncDecl : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::ExternFuncDecl; }
  static auto classof(const AST* node) -> bool {
    return node->getKind() == ASTKind::ExternFuncDecl;
  }

private:
  std::string name;
  llvm::SMRange nameSpan;
  std::vector<GenericParamDecl> genericParams;
  std::unique_ptr<TypeExpr> returnType;
  std::vector<std::unique_ptr<Parameter>> parameters;
  bool varargs;
  bool exported;
  /** `func extern "curl" ...`: the C library that defines the function (empty: the C runtime). */
  std::string library;
  /** Set by typechecker: resolved symbol for this declaration. */
  mutable Value* resolvedSymbol = nullptr;
  mutable SymbolTable* genericScope = nullptr;

public:
  ExternFuncDecl(llvm::SMRange loc, std::string name, llvm::SMRange nameSpan,
                 std::vector<GenericParamDecl> genericParams, std::unique_ptr<TypeExpr> returnType,
                 std::vector<std::unique_ptr<Parameter>> parameters, bool varargs, bool exported,
                 std::string library = {})
      : Statement(loc), name(std::move(name)), nameSpan(nameSpan),
        genericParams(std::move(genericParams)), returnType(std::move(returnType)),
        parameters(std::move(parameters)), varargs(varargs), exported(exported),
        library(std::move(library)) {}

  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getName() const -> std::string { return name; }
  [[nodiscard]] [[maybe_unused]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] [[maybe_unused]] auto getGenericParams() const -> std::vector<std::string> {
    std::vector<std::string> result;
    result.reserve(genericParams.size());
    for (const auto& param : genericParams) {
      result.push_back(param.name);
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getGenericParamDecls() const
      -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] [[maybe_unused]] auto getReturnType() const -> TypeExpr* {
    return returnType.get();
  }
  [[nodiscard]] [[maybe_unused]] auto getParameters() const -> std::vector<Parameter*> {
    std::vector<Parameter*> result;
    result.reserve(parameters.size());
    for (const auto& param : parameters) {
      result.push_back(param.get());
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getVarArgs() const -> bool { return varargs; }
  [[nodiscard]] [[maybe_unused]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getLibrary() const -> const std::string& { return library; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getGenericScope() const -> SymbolTable* { return genericScope; }
  auto setGenericScope(SymbolTable* scopePtr) const -> void { genericScope = scopePtr; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    auto ret = fmt::format("{}{}ExternFuncDecl[Line({}-{}):Col({}-{})]: {}(", prefix,
                           isTail ? "└──" : "├──", srcMgr->getLineAndColumn(getStart()).first,
                           srcMgr->getLineAndColumn(getEnd()).first,
                           srcMgr->getLineAndColumn(getStart()).second,
                           srcMgr->getLineAndColumn(getEnd()).second, name);
    for (const auto& param : parameters) {
      ret += param->name + ": " +
             (param->type != nullptr ? param->type->toString(srcMgr, prefix, isTail) : "?") +
             (param->defaultVal == nullptr
                  ? ""
                  : fmt::format("= {}", param->defaultVal->toString(srcMgr, prefix, isTail)));
      if (param.get() != parameters.back().get()) {
        ret += ", ";
      }
    }
    if (varargs) {
      ret += ", ...";
    }
    ret += fmt::format(") -> {}\n", returnType->toString(srcMgr, prefix, isTail));
    return ret;
  }
};

class LambdaExpr : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::LambdaExpr; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::LambdaExpr; }

private:
  std::vector<GenericParamDecl> genericParams;
  std::vector<std::unique_ptr<Parameter>> parameters;
  std::unique_ptr<TypeExpr> returnType;
  std::unique_ptr<Expression> expressionBody;
  std::unique_ptr<Compound> blockBody;
  mutable Value* resolvedSymbol = nullptr;

public:
  LambdaExpr(llvm::SMRange loc, std::vector<GenericParamDecl> genericParams,
             std::vector<std::unique_ptr<Parameter>> parameters,
             std::unique_ptr<TypeExpr> returnType, std::unique_ptr<Expression> expressionBody,
             std::unique_ptr<Compound> blockBody)
      : Expression(loc), genericParams(std::move(genericParams)), parameters(std::move(parameters)),
        returnType(std::move(returnType)), expressionBody(std::move(expressionBody)),
        blockBody(std::move(blockBody)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    std::vector<std::string> names;
    names.reserve(genericParams.size());
    for (const auto& p : genericParams) {
      names.push_back(p.name);
    }
    return names;
  }

  [[nodiscard]] auto getParameters() const -> std::vector<Parameter*> {
    std::vector<Parameter*> result;
    result.reserve(parameters.size());
    for (const auto& param : parameters) {
      result.push_back(param.get());
    }
    return result;
  }
  [[nodiscard]] auto getReturnType() const -> TypeExpr* { return returnType.get(); }
  [[nodiscard]] auto isExpressionBody() const -> bool { return expressionBody != nullptr; }
  [[nodiscard]] auto getExpressionBody() const -> Expression* { return expressionBody.get(); }
  [[nodiscard]] auto getBlockBody() const -> Compound* { return blockBody.get(); }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string ret = fmt::format(
        "{}{}LambdaExpr[Line({}-{}):Col({}-{})]: func(", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second);
    for (size_t i = 0; i < parameters.size(); ++i) {
      Parameter* p = parameters[i].get();
      ret +=
          p->name + ": " + (p->type != nullptr ? p->type->toString(srcMgr, prefix, isTail) : "?");
      if (i + 1U < parameters.size()) {
        ret += ", ";
      }
    }
    ret += ")";
    if (returnType != nullptr) {
      ret += " -> " + returnType->toString(srcMgr, prefix, isTail);
    }
    if (expressionBody != nullptr) {
      ret += " => " + expressionBody->toString(srcMgr, prefix, true);
    } else if (blockBody != nullptr) {
      ret += "\n" + blockBody->toString(srcMgr, prefix + (isTail ? "    " : "│   "), true);
    }
    return ret;
  }
};

class FuncCall : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::FuncCall; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::FuncCall; }

private:
  std::string name;
  std::vector<std::unique_ptr<TypeExpr>> explicitTypeArgs;
  std::vector<std::unique_ptr<Expression>> arguments;
  mutable Value* resolvedSymbol = nullptr;
  /** When true, codegen calls the base implementation (from `super.method(...)`). */
  mutable bool superDispatch = false;
  /** A call the parser made for `async` / `await` (see Parser::parseUnary, lowerAsyncBody):
   *  the `join()` of a top-level `await`, or a coroutine intrinsic, which such a call may name
   *  outside the standard library. */
  bool fromAsyncSyntax = false;
  /** `obj.f(x)` where `f` is a field holding a function (not a method): call its value. */
  mutable bool callsFieldValue = false;
  /** `f(x)` where `f` is an optional function narrowed to its function type (`if f is null
   *  { return }`): the function to call, else null. */
  mutable Type* narrowedCalleeType = nullptr;
  /** Canonical specialized class type chosen by typecheck for `ClassName(...)`/`new(...)`. */
  mutable Type* allocatedClassMonomorph = nullptr;
  /** Canonical specialized enum type chosen by typecheck for contextual variant construction. */
  mutable Type* contextualEnumMonomorph = nullptr;
  /** Generic binding environment chosen by typecheck for top-level generic function calls. */
  mutable std::vector<std::pair<std::string, Type*>> genericBindingEnv;

public:
  FuncCall(llvm::SMRange loc, std::string name,
           std::vector<std::unique_ptr<TypeExpr>> explicitTypeArgs,
           std::vector<std::unique_ptr<Expression>> arguments)
      : Expression(loc), name(std::move(name)), explicitTypeArgs(std::move(explicitTypeArgs)),
        arguments(std::move(arguments)) {}
  [[nodiscard]] auto isFromAsyncSyntax() const -> bool { return fromAsyncSyntax; }
  auto markFromAsyncSyntax() -> void { fromAsyncSyntax = true; }
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getName() const -> std::string { return name; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getSuperDispatch() const -> bool { return superDispatch; }
  auto setSuperDispatch(bool value) const -> void { superDispatch = value; }
  [[nodiscard]] auto getAllocatedClassMonomorph() const -> Type* { return allocatedClassMonomorph; }
  [[nodiscard]] auto getCallsFieldValue() const -> bool { return callsFieldValue; }
  auto setCallsFieldValue(bool value) const -> void { callsFieldValue = value; }
  [[nodiscard]] auto getNarrowedCalleeType() const -> Type* { return narrowedCalleeType; }
  auto setNarrowedCalleeType(Type* type) const -> void { narrowedCalleeType = type; }
  auto setAllocatedClassMonomorph(Type* t) const -> void { allocatedClassMonomorph = t; }
  [[nodiscard]] auto getContextualEnumMonomorph() const -> Type* { return contextualEnumMonomorph; }
  auto setContextualEnumMonomorph(Type* t) const -> void { contextualEnumMonomorph = t; }
  auto clearGenericBindingEnv() const -> void { genericBindingEnv.clear(); }
  auto setGenericBindingEnv(const std::unordered_map<std::string, Type*>& env) const -> void {
    genericBindingEnv.assign(env.begin(), env.end());
    std::sort(genericBindingEnv.begin(), genericBindingEnv.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  }
  [[nodiscard]] auto getGenericBindingEnv() const
      -> const std::vector<std::pair<std::string, Type*>>& {
    return genericBindingEnv;
  }
  [[nodiscard]] [[maybe_unused]] auto getExplicitTypeArgs() const -> std::vector<TypeExpr*> {
    std::vector<TypeExpr*> result;
    result.reserve(explicitTypeArgs.size());
    for (const auto& t : explicitTypeArgs) {
      result.push_back(t.get());
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getArguments() const -> std::vector<Expression*> {
    std::vector<Expression*> result;
    result.reserve(arguments.size());
    for (const auto& arg : arguments) {
      result.push_back(arg.get());
    }
    return result;
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    auto ret = name + "(";
    for (const auto& param : arguments) {
      ret += param->toString(srcMgr, prefix, isTail);
      if (param.get() != arguments.back().get()) {
        ret += ", ";
      }
    }
    ret += ")";
    return ret;
  }
};

/** `super` as the left-hand side of `super.method(...)` (constructor or instance method). */
class SuperExpr : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::SuperExpr; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::SuperExpr; }

private:
public:
  explicit SuperExpr(llvm::SMRange loc) : Expression(loc) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  auto toString(llvm::SourceMgr* /*srcMgr*/, const std::string& /*prefix*/, bool /*isTail*/) const
      -> std::string override {
    return "super";
  }
};

class Assignment : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Assignment; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Assignment; }

private:
  std::unique_ptr<Expression> lhs;
  TokenType op;
  std::unique_ptr<Expression> rhs;

public:
  Assignment(llvm::SMRange loc, std::unique_ptr<Expression> lhs, TokenType op,
             std::unique_ptr<Expression> rhs)
      : Statement(loc), lhs(std::move(lhs)), op(op), rhs(std::move(rhs)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getLeftHandSide() const -> Expression* { return lhs.get(); }
  [[nodiscard]] [[maybe_unused]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] [[maybe_unused]] auto getRightHandSide() const -> Expression* { return rhs.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}Assignment[Line({}-{}):Col({}-{})]: {} {} {}\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        lhs->toString(srcMgr, prefix, isTail), std::string{NAMEOF_ENUM(op)},
        rhs->toString(srcMgr, prefix, isTail));
  }
};

class ExpressionStatement : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::ExpressionStatement; }
  static auto classof(const AST* node) -> bool {
    return node->getKind() == ASTKind::ExpressionStatement;
  }

private:
  std::unique_ptr<Expression> expr;

public:
  ExpressionStatement(llvm::SMRange loc, std::unique_ptr<Expression> expr)
      : Statement(loc), expr(std::move(expr)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getExpression() const -> Expression* { return expr.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}Expression[Line({}-{}):Col({}-{})]: {}\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        expr->toString(srcMgr, prefix, isTail));
  }
};

class BinaryOp : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::BinaryOp; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::BinaryOp; }

private:
  std::unique_ptr<Expression> left;
  TokenType op;
  std::unique_ptr<Expression> right;

public:
  BinaryOp(llvm::SMRange loc, std::unique_ptr<Expression> left, TokenType op,
           std::unique_ptr<Expression> right)
      : Expression(loc), left(std::move(left)), op(op), right(std::move(right)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getLeft() const -> Expression* { return left.get(); }
  [[nodiscard]] [[maybe_unused]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] [[maybe_unused]] auto getRight() const -> Expression* { return right.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return left->toString(srcMgr, prefix, isTail) + " " + std::string{NAMEOF_ENUM(op)} + " " +
           right->toString(srcMgr, prefix, isTail);
  }
};

/**
 * A call of an expression's value: `(func() -> int => 1)()`, `makeAdder(1)(2)`, `handlers[0](x)`.
 * The arguments live in \c call, a FuncCall named \c bindingName(): the typechecker and codegen
 * bind the callee's value under that name and check / lower the call as one of a function
 * variable.
 */
class CallExpr : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::CallExpr; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::CallExpr; }

private:
  std::unique_ptr<Expression> callee;
  std::unique_ptr<FuncCall> call;

public:
  CallExpr(llvm::SMRange loc, std::unique_ptr<Expression> callee, std::unique_ptr<FuncCall> call)
      : Expression(loc), callee(std::move(callee)), call(std::move(call)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getCallee() const -> Expression* { return callee.get(); }
  [[nodiscard]] auto getCall() const -> FuncCall* { return call.get(); }
  [[nodiscard]] auto getArguments() const -> std::vector<Expression*> {
    return call->getArguments();
  }
  /** Name of the call's FuncCall: unique per call site, never a source identifier. */
  [[nodiscard]] auto bindingName() const -> std::string { return call->getName(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string out = "(" + callee->toString(srcMgr, prefix, isTail) + ")(";
    bool first = true;
    for (Expression* arg : call->getArguments()) {
      out += (first ? "" : ", ") + arg->toString(srcMgr, prefix, isTail);
      first = false;
    }
    return out + ")";
  }
};

class SubscriptOp : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::SubscriptOp; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::SubscriptOp; }

private:
  std::unique_ptr<Expression> left;
  std::unique_ptr<Expression> index;

public:
  SubscriptOp(llvm::SMRange loc, std::unique_ptr<Expression> left,
              std::unique_ptr<Expression> index)
      : Expression(loc), left(std::move(left)), index(std::move(index)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getLeft() const -> Expression* { return left.get(); }
  [[nodiscard]] auto getIndex() const -> Expression* { return index.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return left->toString(srcMgr, prefix, isTail) + "[" + index->toString(srcMgr, prefix, isTail) +
           "]";
  }
};

class IsOp : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::IsOp; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::IsOp; }

private:
  std::unique_ptr<Expression> left;
  TokenType op;
  std::unique_ptr<TypeExpr> right;
  /** Filled by typechecker; used by codegen without re-visiting the RHS `TypeExpr`. */
  mutable Type* resolvedRhsType = nullptr;

public:
  IsOp(llvm::SMRange loc, std::unique_ptr<Expression> left, TokenType op,
       std::unique_ptr<TypeExpr> right)
      : Expression(loc), left(std::move(left)), op(op), right(std::move(right)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getLeft() const -> Expression* { return left.get(); }
  [[nodiscard]] [[maybe_unused]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] [[maybe_unused]] auto getRight() const -> TypeExpr* { return right.get(); }
  [[nodiscard]] auto getResolvedRhsType() const -> Type* { return resolvedRhsType; }
  auto setResolvedRhsType(Type* t) const -> void { resolvedRhsType = t; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return left->toString(srcMgr, prefix, isTail) + " " + std::string{NAMEOF_ENUM(op)} + " " +
           right->toString(srcMgr, prefix, isTail);
  }
};

class CastOp : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::CastOp; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::CastOp; }

private:
  std::unique_ptr<Expression> expr;
  std::unique_ptr<TypeExpr> type;

public:
  CastOp(llvm::SMRange loc, std::unique_ptr<Expression> expr, std::unique_ptr<TypeExpr> type)
      : Expression(loc), expr(std::move(expr)), type(std::move(type)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getExpression() const -> Expression* { return expr.get(); }
  [[nodiscard]] [[maybe_unused]] auto getType() const -> TypeExpr* { return type.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return expr->toString(srcMgr, prefix, isTail) + " as " + type->toString(srcMgr, prefix, isTail);
  }
};

enum class MatchPatternKind : std::uint8_t { WILDCARD, ELSE_, VARIANT, VALUE };

struct MatchPattern {
  MatchPatternKind kind = MatchPatternKind::WILDCARD;
  llvm::SMRange span;
  llvm::SMRange enumNameSpan;
  llvm::SMRange variantNameSpan;
  std::string enumName;
  std::string variantName;
  std::vector<std::string> bindings;
  std::vector<llvm::SMRange> bindingSpans;
  std::unique_ptr<Expression> valueExpr;
  mutable Type* resolvedEnumType = nullptr;
  mutable unsigned resolvedVariantIndex = 0U;
  mutable Type* resolvedValueType = nullptr;
};

struct MatchArm {
  MatchPattern pattern;
  std::unique_ptr<Expression> body;
  std::vector<CommentTrivia> leadingComments;
  unsigned extraBlankLinesBefore = 0;
  /// The typechecker's scope for this arm (its bindings and locals). Codegen fills in the same
  /// symbols, so code that resolves names through typechecker scopes (a `for` body) sees them.
  mutable SymbolTable* bodyScope = nullptr;
};

class MatchExpr : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::MatchExpr; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::MatchExpr; }

private:
  std::unique_ptr<Expression> scrutinee;
  std::vector<MatchArm> arms;
  mutable Type* resolvedType = nullptr;
  mutable bool usesEnumDispatch = false;
  std::vector<CommentTrivia> trailingDetachedComments;
  unsigned extraBlankLinesBeforeTrailingDetachedComments = 0;

public:
  MatchExpr(llvm::SMRange loc, std::unique_ptr<Expression> scrutinee, std::vector<MatchArm> arms)
      : Expression(loc), scrutinee(std::move(scrutinee)), arms(std::move(arms)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getScrutinee() const -> Expression* { return scrutinee.get(); }
  [[nodiscard]] auto getArms() const -> const std::vector<MatchArm>& { return arms; }
  [[nodiscard]] auto getArmLeadingComments(size_t index) const
      -> const std::vector<CommentTrivia>& {
    static const std::vector<CommentTrivia> empty;
    if (index >= arms.size()) {
      return empty;
    }
    return arms[index].leadingComments;
  }
  [[nodiscard]] auto getArmExtraBlankLinesBefore(size_t index) const -> unsigned {
    if (index >= arms.size()) {
      return 0U;
    }
    return arms[index].extraBlankLinesBefore;
  }
  auto setArmTrivia(size_t index, unsigned extraBlankLines, std::vector<CommentTrivia> comments)
      -> void {
    if (index >= arms.size()) {
      return;
    }
    arms[index].extraBlankLinesBefore = extraBlankLines;
    arms[index].leadingComments = std::move(comments);
  }
  auto setTrailingDetachedTrivia(unsigned extraBlankLines, std::vector<CommentTrivia> comments)
      -> void {
    extraBlankLinesBeforeTrailingDetachedComments = extraBlankLines;
    trailingDetachedComments = std::move(comments);
  }
  [[nodiscard]] auto getTrailingDetachedComments() const -> const std::vector<CommentTrivia>& {
    return trailingDetachedComments;
  }
  [[nodiscard]] auto getExtraBlankLinesBeforeTrailingDetachedComments() const -> unsigned {
    return extraBlankLinesBeforeTrailingDetachedComments;
  }
  [[nodiscard]] auto getArmBody(size_t index) -> Expression* {
    if (index >= arms.size()) {
      return nullptr;
    }
    return arms[index].body.get();
  }
  [[nodiscard]] auto getResolvedType() const -> Type* { return resolvedType; }
  auto setResolvedType(Type* type) const -> void { resolvedType = type; }
  [[nodiscard]] auto getUsesEnumDispatch() const -> bool { return usesEnumDispatch; }
  auto setUsesEnumDispatch(bool value) const -> void { usesEnumDispatch = value; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string out = "match " + scrutinee->toString(srcMgr, prefix, isTail) + " { ";
    for (size_t i = 0; i < arms.size(); ++i) {
      const MatchArm& arm = arms[i];
      if (arm.pattern.kind == MatchPatternKind::WILDCARD) {
        out += "_";
      } else if (arm.pattern.kind == MatchPatternKind::ELSE_) {
        out += "else";
      } else if (arm.pattern.kind == MatchPatternKind::VALUE && arm.pattern.valueExpr != nullptr) {
        out += arm.pattern.valueExpr->toString(srcMgr, prefix, isTail);
      } else {
        if (!arm.pattern.enumName.empty()) {
          out += arm.pattern.enumName + ".";
        }
        out += arm.pattern.variantName;
        if (!arm.pattern.bindings.empty()) {
          out += "(";
          for (size_t j = 0; j < arm.pattern.bindings.size(); ++j) {
            if (j > 0U) {
              out += ", ";
            }
            out += arm.pattern.bindings[j];
          }
          out += ")";
        }
      }
      out += " => " + arm.body->toString(srcMgr, prefix, isTail);
      if (i + 1U < arms.size()) {
        out += ", ";
      }
    }
    out += " }";
    return out;
  }
};

class BlockExpr : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::BlockExpr; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::BlockExpr; }

private:
  std::unique_ptr<Compound> body;
  std::unique_ptr<Expression> tailExpr;
  mutable Type* resolvedType = nullptr;

public:
  BlockExpr(llvm::SMRange loc, std::unique_ptr<Compound> body, std::unique_ptr<Expression> tailExpr)
      : Expression(loc), body(std::move(body)), tailExpr(std::move(tailExpr)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getBody() const -> Compound* { return body.get(); }
  [[nodiscard]] auto getTailExpr() const -> Expression* { return tailExpr.get(); }
  [[nodiscard]] auto getResolvedType() const -> Type* { return resolvedType; }
  auto setResolvedType(Type* type) const -> void { resolvedType = type; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string out = body != nullptr ? body->toString(srcMgr, prefix, isTail) : "{}";
    if (tailExpr != nullptr) {
      out += tailExpr->toString(srcMgr, prefix, isTail);
    }
    return out;
  }
};

class UnaryOp : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::UnaryOp; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::UnaryOp; }

private:
  TokenType op;
  std::unique_ptr<Expression> expr;

public:
  UnaryOp(llvm::SMRange loc, TokenType op, std::unique_ptr<Expression> expr)
      : Expression(loc), op(op), expr(std::move(expr)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] [[maybe_unused]] auto getExpression() const -> Expression* { return expr.get(); }

  /** `-9223372036854775808`: INT64_MIN, an `int`, although the literal alone is a `uint64`. */
  [[nodiscard]] auto isNegatedInt64MinLiteral() const -> bool {
    auto const* lit = llvm::dyn_cast_if_present<Literal>(expr.get());
    return op == TokenType::MINUS && lit != nullptr && lit->getType() == TokenType::INTEGER &&
           integerLiteralIsInt64MinMagnitude(lit->getValue());
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return std::string{NAMEOF_ENUM(op)} + expr->toString(srcMgr, prefix, isTail);
  }
};

class ListLiteral : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::ListLiteral; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::ListLiteral; }

private:
  std::vector<std::unique_ptr<Expression>> elements;
  mutable Type* resolvedType = nullptr;

public:
  ListLiteral(llvm::SMRange loc, std::vector<std::unique_ptr<Expression>> elements)
      : Expression(loc), elements(std::move(elements)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getElements() const -> std::vector<Expression*> {
    std::vector<Expression*> result;
    result.reserve(elements.size());
    for (const auto& element : elements) {
      result.push_back(element.get());
    }
    return result;
  }
  [[nodiscard]] auto getResolvedType() const -> Type* { return resolvedType; }
  auto setResolvedType(Type* type) const -> void { resolvedType = type; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string result = "[";
    for (const auto& element : elements) {
      result += element->toString(srcMgr, prefix, isTail);
      if (element.get() != elements.back().get()) {
        result += ", ";
      }
    }
    result += "]";
    return result;
  }
};

class DictLiteral : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::DictLiteral; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::DictLiteral; }

private:
  std::vector<std::unique_ptr<Expression>> keys;
  std::vector<std::unique_ptr<Expression>> values;
  mutable Type* resolvedType = nullptr;

public:
  DictLiteral(llvm::SMRange loc, std::vector<std::unique_ptr<Expression>> keyExprs,
              std::vector<std::unique_ptr<Expression>> valueExprs)
      : Expression(loc), keys(std::move(keyExprs)), values(std::move(valueExprs)) {
    assert(keys.size() == values.size() && "DictLiteral requires equal number of keys and values");
  }
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getKeys() const -> std::vector<Expression*> {
    std::vector<Expression*> result;
    result.reserve(keys.size());
    for (const auto& k : keys) {
      result.push_back(k.get());
    }
    return result;
  }
  [[nodiscard]] auto getValues() const -> std::vector<Expression*> {
    std::vector<Expression*> result;
    result.reserve(values.size());
    for (const auto& v : values) {
      result.push_back(v.get());
    }
    return result;
  }
  [[nodiscard]] auto getEntryCount() const -> size_t { return keys.size(); }
  [[nodiscard]] auto getResolvedType() const -> Type* { return resolvedType; }
  auto setResolvedType(Type* type) const -> void { resolvedType = type; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string result = "{";
    for (size_t i = 0; i < keys.size(); ++i) {
      if (i > 0) {
        result += ", ";
      }
      result += keys[i]->toString(srcMgr, prefix, isTail);
      result += ": ";
      result += values[i]->toString(srcMgr, prefix, isTail);
    }
    result += "}";
    return result;
  }
};

class TupleLiteral : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::TupleLiteral; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::TupleLiteral; }

private:
  std::vector<std::unique_ptr<Expression>> elements;
  mutable Type* resolvedType = nullptr;

public:
  TupleLiteral(llvm::SMRange loc, std::vector<std::unique_ptr<Expression>> elements)
      : Expression(loc), elements(std::move(elements)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getElements() const -> std::vector<Expression*> {
    std::vector<Expression*> result;
    result.reserve(elements.size());
    for (const auto& element : elements) {
      result.push_back(element.get());
    }
    return result;
  }
  [[nodiscard]] auto getResolvedType() const -> Type* { return resolvedType; }
  auto setResolvedType(Type* type) const -> void { resolvedType = type; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string result = "(";
    for (const auto& element : elements) {
      result += element->toString(srcMgr, prefix, isTail);
      if (element.get() != elements.back().get()) {
        result += ", ";
      }
    }
    if (elements.size() == 1U) {
      result += ",";
    }
    result += ")";
    return result;
  }
};

class DotOp : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::DotOp; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::DotOp; }

private:
  std::unique_ptr<Expression> left;
  TokenType op;
  std::unique_ptr<Expression> right;

public:
  DotOp(llvm::SMRange loc, std::unique_ptr<Expression> left, TokenType op,
        std::unique_ptr<Expression> right)
      : Expression(loc), left(std::move(left)), op(op), right(std::move(right)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getLeft() const -> Expression* { return left.get(); }
  [[nodiscard]] [[maybe_unused]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] [[maybe_unused]] auto getRight() const -> Expression* { return right.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return left->toString(srcMgr, prefix, isTail) + "." + right->toString(srcMgr, prefix, isTail);
  }
};

class Else : public Expression {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Else; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Else; }

private:
public:
  explicit Else(llvm::SMRange loc) : Expression(loc) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  auto toString(llvm::SourceMgr* /*srcMgr*/, const std::string& /*prefix*/, bool /*isTail*/) const
      -> std::string override {
    return "Else";
  }
};

class Break : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Break; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Break; }

private:
public:
  explicit Break(llvm::SMRange loc) : Statement(loc) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}Break[Line({}-{}):Col({}-{})]:\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second);
  }
};

class Continue : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Continue; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Continue; }

private:
public:
  explicit Continue(llvm::SMRange loc) : Statement(loc) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}Continue[Line({}-{}):Col({}-{})]:\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second);
  }
};

class Return : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Return; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Return; }

private:
  std::unique_ptr<Expression> value;

public:
  Return(llvm::SMRange loc, std::unique_ptr<Expression> value)
      : Statement(loc), value(std::move(value)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getValue() const -> Expression* { return value.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}Return[Line({}-{}):Col({}-{})]: {}\n", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        value ? value->toString(srcMgr, prefix, true) : "void");
  }
};

class Defer : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Defer; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Defer; }

private:
  std::unique_ptr<Statement> stmt;

public:
  Defer(llvm::SMRange loc, std::unique_ptr<Statement> stmt)
      : Statement(loc), stmt(std::move(stmt)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getStatement() const -> Statement* { return stmt.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format(
        "{}{}Defer[Line({}-{}):Col({}-{})]:\n{}", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        stmt->toString(srcMgr, prefix + (isTail ? "    " : "│   "), true));
  }
};

class UnimplementedStatement : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::UnimplementedStatement; }
  static auto classof(const AST* node) -> bool {
    return node->getKind() == ASTKind::UnimplementedStatement;
  }

private:
  std::string message;

public:
  UnimplementedStatement(llvm::SMRange loc, std::string message)
      : Statement(loc), message(std::move(message)) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getMessage() const -> const std::string& { return message; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}{}Unimplemented[Line({}-{}):Col({}-{})]: {}\n", prefix,
                       isTail ? "└──" : "├──", srcMgr->getLineAndColumn(getStart()).first,
                       srcMgr->getLineAndColumn(getEnd()).first,
                       srcMgr->getLineAndColumn(getStart()).second,
                       srcMgr->getLineAndColumn(getEnd()).second, message);
  }
};

class Class : public Statement {
public:
  [[nodiscard]] auto getKind() const -> ASTKind override { return ASTKind::Class; }
  static auto classof(const AST* node) -> bool { return node->getKind() == ASTKind::Class; }

private:
  std::string identifier;
  llvm::SMRange nameSpan;
  std::vector<GenericParamDecl> genericParams;
  /** Explicit `impl Trait1, Trait2` names (must match declared traits). */
  std::vector<std::string> implTraitNames;
  /** Source span for each name in `implTraitNames` (same order). */
  std::vector<llvm::SMRange> implTraitSpans;
  /** Type arguments for each `impl Trait<...>` (same order as `implTraitNames`; empty if no `<>`).
   */
  std::vector<std::vector<std::unique_ptr<TypeExpr>>> implTraitTypeArgs;
  std::unique_ptr<TypeExpr> baseType;
  llvm::SMRange baseTypeSpan;
  std::vector<std::unique_ptr<VarDecl>> fields;
  std::vector<std::unique_ptr<FuncDecl>> methods;
  bool exported;
  mutable Value* resolvedSymbol = nullptr;
  mutable SymbolTable* genericScope = nullptr;

public:
  Class(llvm::SMRange loc, std::string identifier, llvm::SMRange nameSpan,
        std::vector<GenericParamDecl> genericParams, std::vector<std::string> implTraitNames,
        std::vector<llvm::SMRange> implTraitSpans,
        std::vector<std::vector<std::unique_ptr<TypeExpr>>> implTraitTypeArgs,
        std::unique_ptr<TypeExpr> baseType, llvm::SMRange baseTypeSpan,
        std::vector<std::unique_ptr<VarDecl>> fields,
        std::vector<std::unique_ptr<FuncDecl>> methods, bool exported)
      : Statement(loc), identifier(std::move(identifier)), nameSpan(nameSpan),
        genericParams(std::move(genericParams)), implTraitNames(std::move(implTraitNames)),
        implTraitSpans(std::move(implTraitSpans)), implTraitTypeArgs(std::move(implTraitTypeArgs)),
        baseType(std::move(baseType)), baseTypeSpan(baseTypeSpan), fields(std::move(fields)),
        methods(std::move(methods)), exported(exported) {};
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] [[maybe_unused]] auto getIdentifier() const -> std::string { return identifier; }
  [[nodiscard]] [[maybe_unused]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] [[maybe_unused]] auto getGenericParams() const -> std::vector<std::string> {
    std::vector<std::string> result;
    result.reserve(genericParams.size());
    for (const auto& param : genericParams) {
      result.push_back(param.name);
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getGenericParamDecls() const
      -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getImplTraitNames() const -> const std::vector<std::string>& {
    return implTraitNames;
  }
  [[nodiscard]] auto getImplTraitSpans() const -> const std::vector<llvm::SMRange>& {
    return implTraitSpans;
  }
  [[nodiscard]] auto getImplTraitTypeArgs() const
      -> const std::vector<std::vector<std::unique_ptr<TypeExpr>>>& {
    return implTraitTypeArgs;
  }
  [[nodiscard]] auto getBaseType() const -> TypeExpr* { return baseType.get(); }
  [[nodiscard]] auto getBaseTypeSpan() const -> llvm::SMRange { return baseTypeSpan; }
  [[nodiscard]] [[maybe_unused]] auto getFields() const -> std::vector<VarDecl*> {
    std::vector<VarDecl*> result;
    result.reserve(fields.size());
    for (const auto& field : fields) {
      result.push_back(field.get());
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto getMethods() const -> std::vector<FuncDecl*> {
    std::vector<FuncDecl*> result;
    result.reserve(methods.size());
    for (const auto& method : methods) {
      result.push_back(method.get());
    }
    return result;
  }
  [[nodiscard]] [[maybe_unused]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getGenericScope() const -> SymbolTable* { return genericScope; }
  auto setGenericScope(SymbolTable* scopePtr) const -> void { genericScope = scopePtr; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string fieldsStr;
    for (const auto& field : fields) {
      fieldsStr += field->toString(srcMgr, prefix + (isTail ? "    " : "│   "), false);
    }

    std::string methodsStr;
    for (const auto& method : methods) {
      methodsStr += method->toString(srcMgr, prefix + (isTail ? "    " : "│   "),
                                     method.get() == methods.back().get());
    }
    return fmt::format(
        "{}{}Class[Line({}-{}):Col({}-{})]: {}: \n{}{}", prefix, isTail ? "└──" : "├──",
        srcMgr->getLineAndColumn(getStart()).first, srcMgr->getLineAndColumn(getEnd()).first,
        srcMgr->getLineAndColumn(getStart()).second, srcMgr->getLineAndColumn(getEnd()).second,
        identifier, fieldsStr, methodsStr);
  }
};

struct NamedSpan {
  std::string name;
  llvm::SMRange span;
};

struct FuncLikeDeclView {
  std::string name;
  llvm::SMRange nameSpan;
  const std::vector<GenericParamDecl>* genericParams = nullptr;
  std::vector<Parameter*> parameters;
  TypeExpr* returnType = nullptr;
  Compound* body = nullptr;
  Value* resolvedSymbol = nullptr;
  SymbolTable* genericScope = nullptr;
};

[[nodiscard]] inline auto makeFuncLikeDeclView(const FuncDecl* node) -> FuncLikeDeclView {
  if (node == nullptr) {
    return {};
  }
  return FuncLikeDeclView{
      .name = node->getName(),
      .nameSpan = node->getNameSpan(),
      .genericParams = &node->getGenericParamDecls(),
      .parameters = node->getParameters(),
      .returnType = node->getReturnType(),
      .body = node->getBody(),
      .resolvedSymbol = node->getResolvedSymbol(),
      .genericScope = node->getGenericScope(),
  };
}

[[nodiscard]] inline auto makeFuncLikeDeclView(const ExternFuncDecl* node) -> FuncLikeDeclView {
  if (node == nullptr) {
    return {};
  }
  return FuncLikeDeclView{
      .name = node->getName(),
      .nameSpan = node->getNameSpan(),
      .genericParams = &node->getGenericParamDecls(),
      .parameters = node->getParameters(),
      .returnType = node->getReturnType(),
      .body = nullptr,
      .resolvedSymbol = node->getResolvedSymbol(),
      .genericScope = node->getGenericScope(),
  };
}

[[nodiscard]] inline auto getEnumValueDecls(const Enum* node) -> std::vector<NamedSpan> {
  std::vector<NamedSpan> out;
  if (node == nullptr) {
    return out;
  }
  std::vector<std::string> const values = node->getValues();
  std::vector<llvm::SMRange> const& valueSpans = node->getValueSpans();
  out.reserve(std::min(values.size(), valueSpans.size()));
  for (size_t i = 0; i < values.size() && i < valueSpans.size(); ++i) {
    out.push_back(NamedSpan{
        .name = values[i],
        .span = valueSpans[i],
    });
  }
  return out;
}

[[nodiscard]] inline auto getImportLocalBindings(const Import* node) -> std::vector<NamedSpan> {
  std::vector<NamedSpan> out;
  if (node == nullptr) {
    return out;
  }
  if (!node->getAlias().empty() && node->getAliasSpan().isValid()) {
    out.push_back(NamedSpan{
        .name = node->getAlias(),
        .span = node->getAliasSpan(),
    });
  }
  out.reserve(out.size() + node->getImportedNames().size());
  for (const ImportedNameBinding& binding : node->getImportedNames()) {
    llvm::SMRange const span = binding.aliasSpan.isValid() ? binding.aliasSpan : binding.nameSpan;
    if (!span.isValid()) {
      continue;
    }
    out.push_back(NamedSpan{
        .name = binding.alias.empty() ? binding.name : binding.alias,
        .span = span,
    });
  }
  return out;
}

} // namespace lesma
