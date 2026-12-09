#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"

#include "fmt/core.h"
#include "fmt/format.h"
#include "nameof.hpp"

#include "liblesma/AST/ASTVisitor.h"
#include "liblesma/Common/DeclarationAttributes.h"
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
  ReExport,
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

  [[nodiscard]] auto getSpan() const -> llvm::SMRange { return loc; }
  [[nodiscard]] auto getStart() const -> llvm::SMLoc { return loc.Start; }
  [[nodiscard]] auto getEnd() const -> llvm::SMLoc { return loc.End; }

  virtual auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string {
    return treeLabel(srcMgr, prefix, isTail, "AST") + ":\n";
  }

protected:
  /** How a node starts its line of the `-d ast` tree: `<prefix>├──Name[Line(1-2):Col(3-4)]`. */
  [[nodiscard]] auto treeLabel(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail,
                               std::string_view name) const -> std::string {
    auto [startLine, startCol] = srcMgr->getLineAndColumn(loc.Start);
    auto [endLine, endCol] = srcMgr->getLineAndColumn(loc.End);
    return fmt::format("{}{}{}[Line({}-{}):Col({}-{})]", prefix, isTail ? "└──" : "├──", name,
                       startLine, endLine, startCol, endCol);
  }
  /** Prefix of the tree lines below a node that was printed with \p prefix. */
  [[nodiscard]] static auto childPrefix(const std::string& prefix, bool isTail) -> std::string {
    return prefix + (isTail ? "    " : "│   ");
  }
  /** The nodes' one-line text, separated by ", ". */
  template <typename Nodes>
  [[nodiscard]] static auto joinInline(const Nodes& nodes, llvm::SourceMgr* srcMgr,
                                       const std::string& prefix, bool isTail) -> std::string {
    std::string out;
    for (size_t i = 0; i < nodes.size(); ++i) {
      out += (i > 0 ? ", " : "") + nodes[i]->toString(srcMgr, prefix, isTail);
    }
    return out;
  }
  /** The nodes as consecutive tree lines; the last one is drawn as the tail. */
  template <typename Nodes>
  [[nodiscard]] static auto joinTree(const Nodes& nodes, llvm::SourceMgr* srcMgr,
                                     const std::string& prefix) -> std::string {
    std::string out;
    for (size_t i = 0; i < nodes.size(); ++i) {
      out += nodes[i]->toString(srcMgr, prefix, i + 1 == nodes.size());
    }
    return out;
  }
};

/**
 * What every concrete node repeats: its ASTKind (for \c llvm::isa / \c llvm::dyn_cast) and the
 * visitor dispatch. `class If : public Node<If, Statement, ASTKind::If>`.
 */
template <typename Derived, typename Base, ASTKind Kind>
class Node : public Base {
public:
  using Base::Base;
  [[nodiscard]] auto getKind() const -> ASTKind final { return Kind; }
  static auto classof(const AST* node) -> bool { return node->getKind() == Kind; }
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> final {
    return visitor.visit(static_cast<const Derived*>(this));
  }
};

/**
 * A node's children as raw pointers, without copying them: iterates, indexes and converts like
 * the `std::vector<T*>` the getters used to build. Valid while the node is.
 */
template <typename T>
class NodeList {
  struct Get {
    auto operator()(const std::unique_ptr<T>& node) const -> T* { return node.get(); }
  };
  const std::vector<std::unique_ptr<T>>* nodes;

public:
  using value_type = T*;
  using iterator =
      llvm::mapped_iterator<typename std::vector<std::unique_ptr<T>>::const_iterator, Get>;
  using const_iterator = iterator;

  NodeList(const std::vector<std::unique_ptr<T>>& nodes) : nodes(&nodes) {}
  [[nodiscard]] auto begin() const -> iterator { return {nodes->begin(), Get{}}; }
  [[nodiscard]] auto end() const -> iterator { return {nodes->end(), Get{}}; }
  [[nodiscard]] auto size() const -> size_t { return nodes->size(); }
  [[nodiscard]] auto empty() const -> bool { return nodes->empty(); }
  [[nodiscard]] auto operator[](size_t index) const -> T* { return (*nodes)[index].get(); }
  [[nodiscard]] auto at(size_t index) const -> T* { return nodes->at(index).get(); }
  [[nodiscard]] auto front() const -> T* { return nodes->front().get(); }
  [[nodiscard]] auto back() const -> T* { return nodes->back().get(); }
  operator std::vector<T*>() const { return {begin(), end()}; }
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
  mutable Type* constantIntegerType = nullptr;
  mutable unsigned long long constantIntegerBits = 0;

public:
  explicit Expression(llvm::SMRange loc) : AST(loc) {}
  auto accept(ASTVisitor& visitor) const -> std::unique_ptr<Value> override {
    return visitor.visit(this);
  }

  [[nodiscard]] auto getLspFlowSensitiveType() const -> Type* { return lspFlowSensitiveType; }
  auto setLspFlowSensitiveType(Type* t) const -> void { lspFlowSensitiveType = t; }

  /** Set by the typechecker on an expression of integer literals and operators that is used as
   *  a sized integer (`let mask: uint32 = 1 << 31`, `f(250 + 5)` for a `uint8`): the type, and
   *  the value's bits, which codegen emits as a constant instead of computing the expression. */
  [[nodiscard]] auto getConstantIntegerType() const -> Type* { return constantIntegerType; }
  [[nodiscard]] auto getConstantIntegerBits() const -> unsigned long long {
    return constantIntegerBits;
  }
  auto setConstantInteger(Type* type, unsigned long long bits) const -> void {
    constantIntegerType = type;
    constantIntegerBits = bits;
  }

protected:
  /** \p operand as an operand of this expression in the dump: in parentheses when it is itself
   *  an operator expression, a lambda or a `match`, so the dump shows how expressions nest. */
  static auto operandToString(const Expression* operand, llvm::SourceMgr* srcMgr,
                              const std::string& prefix, bool isTail) -> std::string {
    std::string text = operand->toString(srcMgr, prefix, isTail);
    switch (operand->getKind()) {
    case ASTKind::BinaryOp:
    case ASTKind::IsOp:
    case ASTKind::CastOp:
    case ASTKind::UnaryOp:
    case ASTKind::LambdaExpr:
    case ASTKind::MatchExpr:
      return "(" + text + ")";
    default:
      return text;
    }
  }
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

/** `@name` / `@name(arguments)` before a function, method, class or enum. */
struct Decorator {
  llvm::SMRange span;
  /** `retry`, or `m.retry` for a function of an imported module. */
  std::string name;
  llvm::SMRange nameSpan;
  std::vector<std::unique_ptr<Expression>> arguments;
  /** Written with parentheses (`@name()`). */
  bool hasArgumentList = false;
};

/** A declaration that takes decorators (FuncDecl, Class, Enum). */
class Decorated {
  /** As written. Only the formatter's parse keeps them (Parser::parseWithTrivia): otherwise the
   *  built-in ones become \c attributes and the others calls (Parser::lowerDecoratedFunction). */
  std::vector<Decorator> decorators;
  std::shared_ptr<const DeclarationAttributes> attributes;
  llvm::SMLoc declarationStart;

public:
  /** Where the declaration itself starts, after its decorators (`export`, `func`, `class`). */
  [[nodiscard]] auto getDeclarationStart() const -> llvm::SMLoc { return declarationStart; }
  auto setDeclarationStart(llvm::SMLoc start) -> void { declarationStart = start; }
  [[nodiscard]] auto getDecorators() const -> const std::vector<Decorator>& { return decorators; }
  auto setDecorators(std::vector<Decorator> list) -> void { decorators = std::move(list); }
  /** Null when no built-in decorator applies. */
  [[nodiscard]] auto getAttributes() const -> const std::shared_ptr<const DeclarationAttributes>& {
    return attributes;
  }
  auto setAttributes(std::shared_ptr<const DeclarationAttributes> value) -> void {
    attributes = std::move(value);
  }
};

class Literal : public Node<Literal, Expression, ASTKind::Literal> {
  std::string value;
  TokenType type;
  mutable Value* resolvedSymbol = nullptr;
  /** If non-null for STRING literals, codegen emits a boxed stdlib str instance. */
  mutable Type* resolvedStrClassType = nullptr;
  /** If non-null for INTEGER/DOUBLE literals: the floating-point type (`float`, `float32`) the
   * literal takes from where it is used (`area(2)` for `area(r: float)`). */
  mutable Type* floatLiteralType = nullptr;
  /** If non-null for INTEGER literals: the integer type the literal takes from where it is used
   * (`return 0` in a function returning `uint8`, `let level: uint8? = 3`). */
  mutable Type* integerLiteralType = nullptr;

public:
  Literal(llvm::SMRange loc, std::string value, TokenType type)
      : Node(loc), value(std::move(value)), type(type) {}

  [[nodiscard]] auto getValue() const -> std::string { return value; }
  [[nodiscard]] auto getType() const -> TokenType { return type; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getResolvedStrClassType() const -> Type* { return resolvedStrClassType; }
  auto setResolvedStrClassType(Type* t) const -> void { resolvedStrClassType = t; }
  [[nodiscard]] auto getFloatLiteralType() const -> Type* { return floatLiteralType; }
  auto setFloatLiteralType(Type* t) const -> void { floatLiteralType = t; }
  [[nodiscard]] auto getIntegerLiteralType() const -> Type* { return integerLiteralType; }
  auto setIntegerLiteralType(Type* t) const -> void { integerLiteralType = t; }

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
class StringInterpolation
    : public Node<StringInterpolation, Expression, ASTKind::StringInterpolation> {
  std::vector<std::string> chunks;
  std::vector<std::string> writtenChunks;
  std::vector<std::unique_ptr<Expression>> exprs;
  /** Same as Literal STRING: null => cstr, else boxed stdlib str. */
  mutable Type* resolvedStrClassType = nullptr;
  /** Filled by typechecker; parallel to exprs (for codegen coercion). */
  mutable std::vector<Type*> interpolatedExprTypes;

public:
  StringInterpolation(llvm::SMRange loc, std::vector<std::string> chunks,
                      std::vector<std::unique_ptr<Expression>> exprs)
      : Node(loc), chunks(std::move(chunks)), exprs(std::move(exprs)) {
    assert(this->chunks.size() == this->exprs.size() + 1U &&
           "StringInterpolation requires exactly one more chunk than expression");
  }

  [[nodiscard]] auto getChunks() const -> const std::vector<std::string>& { return chunks; }
  /** Each chunk as written in the source, escapes included (empty if unknown); the formatter
   * keeps this spelling. */
  [[nodiscard]] auto getWrittenChunks() const -> const std::vector<std::string>& {
    return writtenChunks;
  }
  auto setWrittenChunks(std::vector<std::string> written) -> void {
    writtenChunks = std::move(written);
  }
  [[nodiscard]] auto getExprs() const -> NodeList<Expression> { return exprs; }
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
    return fmt::format("{}: \"{}\"\n", treeLabel(srcMgr, prefix, isTail, "StringInterpolation"),
                       inner);
  }
};

class Compound : public Node<Compound, Statement, ASTKind::Compound> {
  std::vector<std::unique_ptr<Statement>> children;

public:
  explicit Compound(llvm::SMRange loc) : Node(loc) {}
  explicit Compound(llvm::SMRange loc, std::vector<std::unique_ptr<Statement>> children)
      : Node(loc), children(std::move(children)) {}

  [[nodiscard]] auto getChildren() const -> NodeList<Statement> { return children; }
  auto addChild(std::unique_ptr<Statement> ast) -> void { children.push_back(std::move(ast)); }
  auto insertChild(size_t at, std::unique_ptr<Statement> ast) -> void {
    children.insert(children.begin() + static_cast<std::ptrdiff_t>(at), std::move(ast));
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return treeLabel(srcMgr, prefix, isTail, "Compound") + ":\n" +
           joinTree(children, srcMgr, childPrefix(prefix, isTail));
  }
};

class TypeExpr : public Node<TypeExpr, Expression, ASTKind::TypeExpr> {
  std::string name;
  TokenType type;
  mutable Value* resolvedSymbol = nullptr;

  // Pointer fields
  std::unique_ptr<TypeExpr> elementType;
  std::vector<std::unique_ptr<TypeExpr>> typeArgs;

  // Function fields
  std::vector<std::unique_ptr<TypeExpr>> params;
  std::unique_ptr<TypeExpr> ret;
  /** `A...` as the last parameter of a function type or a lambda: the pack's types, spread. */
  bool spread = false;

public:
  TypeExpr(llvm::SMRange loc, std::string name, TokenType type)
      : Node(loc), name(std::move(name)), type(type), elementType(nullptr), ret(nullptr) {}
  TypeExpr(llvm::SMRange loc, std::string name, TokenType type,
           std::unique_ptr<TypeExpr> elementType)
      : Node(loc), name(std::move(name)), type(type), elementType(std::move(elementType)),
        ret(nullptr) {}
  TypeExpr(llvm::SMRange loc, std::string name, TokenType type,
           std::vector<std::unique_ptr<TypeExpr>> typeArgs)
      : Node(loc), name(std::move(name)), type(type), elementType(nullptr),
        typeArgs(std::move(typeArgs)), ret(nullptr) {}
  TypeExpr(llvm::SMRange loc, std::string name, TokenType type,
           std::vector<std::unique_ptr<TypeExpr>> params, std::unique_ptr<TypeExpr> ret)
      : Node(loc), name(std::move(name)), type(type), elementType(nullptr),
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

  /** A copy of the type as written (unresolved), for a parser that needs it twice. */
  [[nodiscard]] auto clone() const -> std::unique_ptr<TypeExpr> {
    auto copy = std::make_unique<TypeExpr>(getSpan(), name, type);
    copy->spread = spread;
    if (elementType != nullptr) {
      copy->elementType = elementType->clone();
    }
    for (const auto& arg : typeArgs) {
      copy->typeArgs.push_back(arg->clone());
    }
    for (const auto& param : params) {
      copy->params.push_back(param->clone());
    }
    if (ret != nullptr) {
      copy->ret = ret->clone();
    }
    return copy;
  }
  [[nodiscard]] auto getName() const -> std::string { return name; }
  /** Hands over the type arguments (`int` of `Pair<int>`), for a parser that rebuilds the type. */
  auto takeTypeArgs() -> std::vector<std::unique_ptr<TypeExpr>> { return std::move(typeArgs); }
  /** Hands over the parameters (a tuple type's elements), for a parser that splits the type. */
  auto takeParams() -> std::vector<std::unique_ptr<TypeExpr>> { return std::move(params); }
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
  [[nodiscard]] auto getType() const -> TokenType { return type; }
  [[nodiscard]] auto isSpread() const -> bool { return spread; }
  auto markSpread() -> void { spread = true; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getElementType() const -> TypeExpr* { return elementType.get(); }
  [[nodiscard]] auto getTypeArgs() const -> NodeList<TypeExpr> { return typeArgs; }
  [[nodiscard]] auto getParams() const -> NodeList<TypeExpr> { return params; }
  [[nodiscard]] auto getReturnType() const -> TypeExpr* { return ret.get(); }

  auto toString(llvm::SourceMgr* /*srcMgr*/, const std::string& /*prefix*/, bool /*isTail*/) const
      -> std::string override {
    return spread ? name + "..." : name;
  }
};

struct GenericParamDecl {
  std::string name;
  llvm::SMRange span;
  /** Intersection bounds: `T: A & B` → {"A","B"}. Empty means no trait bound. */
  std::vector<std::string> traitBounds;
  /** Spans for each name in `traitBounds` (same order). */
  std::vector<llvm::SMRange> traitBoundSpans;
  /** `A...`: a pack, which stands for the types of any number of parameters (a tuple type). */
  bool isPack = false;
};

/** `T`, `U` of `<T: A, U>`. */
[[nodiscard]] inline auto genericParamNames(const std::vector<GenericParamDecl>& params)
    -> std::vector<std::string> {
  std::vector<std::string> names;
  names.reserve(params.size());
  for (const GenericParamDecl& param : params) {
    names.push_back(param.name);
  }
  return names;
}

class FuncDecl;

struct EnumValueDecl {
  std::string name;
  llvm::SMRange span;
  std::vector<std::unique_ptr<TypeExpr>> payloadTypes{};
  std::vector<CommentTrivia> leadingComments{};
  std::optional<CommentTrivia> trailingComment{};
  unsigned extraBlankLinesBefore = 0;

  [[nodiscard]] auto getPayloadTypes() const -> NodeList<TypeExpr> { return payloadTypes; }
};

class Enum : public Node<Enum, Statement, ASTKind::Enum>, public Decorated {
  std::string identifier;
  llvm::SMRange nameSpan;
  std::vector<GenericParamDecl> genericParams;
  std::vector<EnumValueDecl> values;
  std::vector<std::unique_ptr<FuncDecl>> methods;
  bool exported;
  mutable Value* resolvedSymbol = nullptr;
  mutable SymbolTable* genericScope = nullptr;

public:
  Enum(llvm::SMRange loc, std::string identifier, llvm::SMRange nameSpan,
       std::vector<GenericParamDecl> genericParams, std::vector<EnumValueDecl> values,
       std::vector<std::unique_ptr<FuncDecl>> methods, bool exported);
  ~Enum();

  [[nodiscard]] auto getIdentifier() const -> std::string { return identifier; }
  [[nodiscard]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    return genericParamNames(genericParams);
  }
  [[nodiscard]] auto getValues() const -> std::vector<std::string> {
    std::vector<std::string> out;
    out.reserve(values.size());
    for (const EnumValueDecl& value : values) {
      out.push_back(value.name);
    }
    return out;
  }
  [[nodiscard]] auto getValueDecls() const -> const std::vector<EnumValueDecl>& { return values; }
  [[nodiscard]] auto getMethods() const -> NodeList<FuncDecl> { return methods; }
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
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getGenericScope() const -> SymbolTable* { return genericScope; }
  auto setGenericScope(SymbolTable* scopePtr) const -> void { genericScope = scopePtr; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {} with: {}\n", treeLabel(srcMgr, prefix, isTail, "Enum"), identifier,
                       llvm::join(getValues(), ", "));
  }
};

struct ImportedNameBinding {
  std::string name;
  std::string alias;
  llvm::SMRange nameSpan;
  llvm::SMRange aliasSpan;
};

/** `import "path.les"`, `import name`, `import pkg.export` (each `as alias`), or `from ... import
 *  names`. The parser keeps what is written; the typechecker decides which file a name means (a
 *  dependency of the importing file's package, else the standard library) and records it. */
class Import : public Node<Import, Statement, ASTKind::Import> {
  std::string target;
  std::string alias;
  llvm::SMRange aliasSpan;
  std::vector<ImportedNameBinding> importedNames;
  bool moduleName;
  bool importAll;
  bool importToScope;
  /** The imported file (absolute), set by the typechecker. */
  mutable std::string resolvedPath;

public:
  Import(llvm::SMRange loc, std::string target, std::string alias, llvm::SMRange aliasSpan,
         bool moduleName, bool importAll, bool importToScope,
         std::vector<ImportedNameBinding> importedNames)
      : Node(loc), target(std::move(target)), alias(std::move(alias)), aliasSpan(aliasSpan),
        importedNames(std::move(importedNames)), moduleName(moduleName), importAll(importAll),
        importToScope(importToScope) {};

  /** As written: the file path of `import "x.les"`, or the name of `import x` / `import x.y`. */
  [[nodiscard]] auto getTarget() const -> const std::string& { return target; }
  /** `import name` or `import name.export` rather than a quoted file path. */
  [[nodiscard]] auto isModuleName() const -> bool { return moduleName; }
  /** `import pkg.export`: a dependency's export. */
  [[nodiscard]] auto isDotted() const -> bool { return moduleName && target.contains('.'); }
  /** The name before the dot (the whole name when there is none). */
  [[nodiscard]] auto getPackageName() const -> std::string {
    return target.substr(0, target.find('.'));
  }
  /** The name after the dot; empty when there is none. */
  [[nodiscard]] auto getExportName() const -> std::string {
    size_t const dot = target.find('.');
    return dot == std::string::npos ? std::string() : target.substr(dot + 1);
  }
  [[nodiscard]] auto getAlias() const -> std::string { return alias; }
  [[nodiscard]] auto getAliasSpan() const -> llvm::SMRange { return aliasSpan; }
  [[nodiscard]] auto getImportAll() const -> bool { return importAll; }
  [[nodiscard]] auto getImportScope() const -> bool { return importToScope; }
  [[nodiscard]] auto getImportedNames() const -> const std::vector<ImportedNameBinding>& {
    return importedNames;
  }
  /** The imported file (absolute); empty until the typechecker resolved it. */
  [[nodiscard]] auto getResolvedPath() const -> const std::string& { return resolvedPath; }
  auto setResolvedPath(std::string path) const -> void { resolvedPath = std::move(path); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {} as {} from {}\n", treeLabel(srcMgr, prefix, isTail, "Import"),
                       target, alias, moduleName ? "module" : "file");
  }
};

/** `export Name, Other as Alias`: names already in scope (imported) become part of this module's
 *  interface, as if declared here. The typechecker checks each one names an import. */
class ReExport : public Node<ReExport, Statement, ASTKind::ReExport> {
  /** `name` is what is in scope, `alias` (when not empty) the name importers see. */
  std::vector<ImportedNameBinding> names;

public:
  ReExport(llvm::SMRange loc, std::vector<ImportedNameBinding> names)
      : Node(loc), names(std::move(names)) {}

  [[nodiscard]] auto getNames() const -> const std::vector<ImportedNameBinding>& { return names; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::vector<std::string> spelled;
    for (const ImportedNameBinding& binding : names) {
      spelled.push_back(binding.alias.empty() ? binding.name
                                              : binding.name + " as " + binding.alias);
    }
    return fmt::format("{}: {}\n", treeLabel(srcMgr, prefix, isTail, "ReExport"),
                       llvm::join(spelled, ", "));
  }
};

class TypeAlias : public Node<TypeAlias, Statement, ASTKind::TypeAlias> {
  std::string identifier;
  llvm::SMRange nameSpan;
  std::unique_ptr<TypeExpr> aliasedType;
  bool exported;
  mutable Value* resolvedSymbol = nullptr;

public:
  TypeAlias(llvm::SMRange loc, std::string identifier, llvm::SMRange nameSpan,
            std::unique_ptr<TypeExpr> aliasedType, bool exported)
      : Node(loc), identifier(std::move(identifier)), nameSpan(nameSpan),
        aliasedType(std::move(aliasedType)), exported(exported) {}

  [[nodiscard]] auto getIdentifier() const -> std::string { return identifier; }
  [[nodiscard]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getAliasedType() const -> TypeExpr* { return aliasedType.get(); }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* value) const -> void { resolvedSymbol = value; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {} = {}\n", treeLabel(srcMgr, prefix, isTail, "TypeAlias"), identifier,
                       aliasedType != nullptr ? aliasedType->getName() : "<missing>");
  }
};

class VarDecl : public Node<VarDecl, Statement, ASTKind::VarDecl> {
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
  /** The names of `for k, v in xs` (ForIn::getDestructure). */
  bool loopNames = false;
  /** The hidden variable holding what a function's decorators returned
   *  (Parser::lowerDecoratedFunction). */
  bool decoratedFunction = false;

public:
  VarDecl(llvm::SMRange loc, std::vector<std::unique_ptr<Literal>> vars,
          std::unique_ptr<TypeExpr> type, std::unique_ptr<Expression> expr, bool isMutable,
          bool exportedArg = false, bool privateField = false, bool staticField = false)
      : Node(loc), vars(std::move(vars)), type(std::move(type)), expr(std::move(expr)),
        isMutable(isMutable), exported(exportedArg), isPrivate(privateField),
        isStatic(staticField) {}

  [[nodiscard]] auto getIdentifier() const -> Literal* {
    if (vars.empty()) {
      return nullptr;
    }
    assert(vars.size() == 1U && "getIdentifier() is only valid for a single-name VarDecl");
    return vars.front().get();
  }
  [[nodiscard]] auto getVarLiterals() const -> NodeList<Literal> { return vars; }
  /** Moves the names, type and value out (the parser splitting a multi-name field). */
  auto takeVarLiterals() -> std::vector<std::unique_ptr<Literal>> { return std::move(vars); }
  auto takeType() -> std::unique_ptr<TypeExpr> { return std::move(type); }
  auto takeValue() -> std::unique_ptr<Expression> { return std::move(expr); }
  [[nodiscard]] auto getType() const -> TypeExpr* { return type.get(); }
  [[nodiscard]] auto getValue() const -> Expression* { return expr.get(); }
  [[nodiscard]] auto getMutability() const -> bool { return isMutable; }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getIsPrivate() const -> bool { return isPrivate; }
  [[nodiscard]] auto getIsStatic() const -> bool { return isStatic; }
  [[nodiscard]] auto declaresLoopNames() const -> bool { return loopNames; }
  auto setDeclaresLoopNames() -> void { loopNames = true; }
  [[nodiscard]] auto holdsDecoratedFunction() const -> bool { return decoratedFunction; }
  auto setHoldsDecoratedFunction() -> void { decoratedFunction = true; }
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
    return fmt::format("{}: {}{}{}\n", treeLabel(srcMgr, prefix, isTail, "VarDecl"),
                       joinInline(vars, srcMgr, prefix, isTail),
                       (type ? ": " + type->toString(srcMgr, prefix, isTail) : ""),
                       (expr ? " = " + expr->toString(srcMgr, prefix, isTail) : ""));
  }
};

class If : public Node<If, Statement, ASTKind::If> {
  std::vector<std::unique_ptr<Expression>> conds;
  std::vector<std::unique_ptr<Compound>> blocks;
  std::vector<std::vector<CommentTrivia>> branchLeadingComments;
  std::vector<unsigned> branchExtraBlankLinesBefore;

public:
  If(llvm::SMRange loc, std::vector<std::unique_ptr<Expression>> conds,
     std::vector<std::unique_ptr<Compound>> blocks)
      : Node(loc), conds(std::move(conds)), blocks(std::move(blocks)),
        branchLeadingComments(this->conds.size()),
        branchExtraBlankLinesBefore(this->conds.size(), 0U) {}

  [[nodiscard]] auto getConds() const -> NodeList<Expression> { return conds; }
  [[nodiscard]] auto getBlocks() const -> NodeList<Compound> { return blocks; }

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
    auto ret = treeLabel(srcMgr, prefix, isTail, "If") + ":\n";
    const std::string inner = childPrefix(prefix, isTail);
    for (size_t i = 0; i < conds.size(); i++) {
      const bool last = i == conds.size() - 1;
      ret += fmt::format("{}{}Cond: {}\n{}", inner, last ? "└──" : "├──",
                         conds[i]->toString(srcMgr, inner, last),
                         blocks[i]->toString(srcMgr, childPrefix(inner, last), true));
    }
    return ret;
  }
};

class While : public Node<While, Statement, ASTKind::While> {
  std::unique_ptr<Expression> cond;
  std::unique_ptr<Compound> block;

public:
  While(llvm::SMRange loc, std::unique_ptr<Expression> cond, std::unique_ptr<Compound> block)
      : Node(loc), cond(std::move(cond)), block(std::move(block)) {}

  [[nodiscard]] auto getCond() const -> Expression* { return cond.get(); }
  [[nodiscard]] auto getBlock() const -> Compound* { return block.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}:\n{}└──Cond: {}\n{}", treeLabel(srcMgr, prefix, isTail, "While"),
                       childPrefix(prefix, isTail), cond->toString(srcMgr, prefix, true),
                       block->toString(srcMgr, prefix + (isTail ? "        " : "│       "), true));
  }
};

class ForIn : public Node<ForIn, Statement, ASTKind::ForIn> {
  std::unique_ptr<Literal> var;
  std::unique_ptr<Expression> iterable;
  std::unique_ptr<Compound> block;
  /** `for k, v in xs`: `let k, v = <var>`, run at the start of each iteration (the loop variable
   *  is then a hidden item; see getLoopNames). */
  std::unique_ptr<VarDecl> destructure;
  mutable SymbolTable* bodyScope = nullptr;
  /** Set by the typechecker: `for k, v in d` over a dict visits `d.items()`. */
  mutable bool dictEntries = false;
  mutable bool awaitableNext = false;

public:
  ForIn(llvm::SMRange loc, std::unique_ptr<Literal> var, std::unique_ptr<Expression> iterable,
        std::unique_ptr<Compound> block, std::unique_ptr<VarDecl> destructure = nullptr)
      : Node(loc), var(std::move(var)), iterable(std::move(iterable)), block(std::move(block)),
        destructure(std::move(destructure)) {}

  /** The loop variable: each item, or the hidden tuple that getDestructure() takes apart. */
  [[nodiscard]] auto getIdentifier() const -> Literal* { return var.get(); }
  [[nodiscard]] auto getIterable() const -> Expression* { return iterable.get(); }
  [[nodiscard]] auto getBlock() const -> Compound* { return block.get(); }
  [[nodiscard]] auto getDestructure() const -> VarDecl* { return destructure.get(); }
  /** The names the source binds: `x` in `for x in xs`, `k` and `v` in `for k, v in xs`. */
  [[nodiscard]] auto getLoopNames() const -> std::vector<Literal*> {
    if (destructure != nullptr) {
      return destructure->getVarLiterals();
    }
    return {var.get()};
  }
  [[nodiscard]] auto getBodyScope() const -> SymbolTable* { return bodyScope; }
  auto setBodyScope(SymbolTable* scope) const -> void { bodyScope = scope; }
  [[nodiscard]] auto iteratesDictEntries() const -> bool { return dictEntries; }
  auto setIteratesDictEntries(bool value) const -> void { dictEntries = value; }
  /** The iterator's `next()` is awaitable (`__await_next`, a `Channel`): in an async function
   *  each iteration suspends instead of blocking (Codegen::emitAwaitOperation). */
  [[nodiscard]] auto awaitsNext() const -> bool { return awaitableNext; }
  auto setAwaitsNext(bool value) const -> void { awaitableNext = value; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string names;
    for (Literal* name : getLoopNames()) {
      names += (names.empty() ? "" : ", ") + name->toString(srcMgr, prefix, true);
    }
    return fmt::format("{}: {} in {}\n{}", treeLabel(srcMgr, prefix, isTail, "ForIn"), names,
                       iterable->toString(srcMgr, prefix, true),
                       block->toString(srcMgr, childPrefix(prefix, isTail), true));
  }
};

class Parameter {
public:
  std::string name;
  llvm::SMRange nameSpan;
  std::unique_ptr<TypeExpr> type;
  /** `xs: T...`: the last parameter of a named function, which gathers the call's remaining
   *  arguments into a list. The parser wrote `type` as `list<T>`; the function is called with
   *  the elements one by one, or with a list spread (`f(items...)`). */
  bool variadic;
  std::unique_ptr<Expression> defaultVal;
  mutable Value* resolvedSymbol = nullptr;

  Parameter(std::string name, llvm::SMRange nameSpan, std::unique_ptr<TypeExpr> type = nullptr,
            bool variadic = false, std::unique_ptr<Expression> defaultVal = nullptr)
      : name(std::move(name)), nameSpan(nameSpan), type(std::move(type)), variadic(variadic),
        defaultVal(std::move(defaultVal)) {}

  Parameter(const Parameter&) = delete;
  auto operator=(const Parameter&) -> Parameter& = delete;
  Parameter(Parameter&&) = default;
  auto operator=(Parameter&&) -> Parameter& = default;
  ~Parameter() = default;
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }

  /** `a: int, b: str= "x"`, as the `-d ast` dump prints a parameter list. */
  [[nodiscard]] static auto listToString(const std::vector<std::unique_ptr<Parameter>>& params,
                                         llvm::SourceMgr* srcMgr, const std::string& prefix,
                                         bool isTail, bool withDefaults) -> std::string {
    std::string out;
    for (const auto& param : params) {
      out += (out.empty() ? "" : ", ") + param->name + ": " +
             (param->type != nullptr ? param->type->toString(srcMgr, prefix, isTail) : "?") +
             (param->variadic ? "..." : "");
      if (withDefaults && param->defaultVal != nullptr) {
        out += "= " + param->defaultVal->toString(srcMgr, prefix, isTail);
      }
    }
    return out;
  }
};

class FuncDecl : public Node<FuncDecl, Statement, ASTKind::FuncDecl>, public Decorated {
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
  /** A method `@derive(...)` wrote (not warned about when unused). */
  bool writtenByDerive = false;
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
      : Node(loc), name(std::move(name)), nameSpan(nameSpan), overloadGlyphSpan(overloadGlyphSpan),
        genericParams(std::move(genericParams)), returnType(std::move(returnType)),
        parameters(std::move(parameters)), body(std::move(body)), varargs(varargs),
        exported(exported), isPrivate(methodPrivate), declaresOverload(inheritanceOverload),
        isStatic(methodStatic) {}

  [[nodiscard]] auto getName() const -> std::string { return name; }
  /** The parser turning a decorated function into the hidden one its decorators are given
   *  (Parser::lowerDecoratedFunction): the declared name, `export`, `private` and `overload`
   *  belong to the function that takes its place. */
  auto markDecoratedImplementation(std::string hiddenName) -> void {
    name = std::move(hiddenName);
    exported = false;
    isPrivate = false;
    declaresOverload = false;
  }
  [[nodiscard]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getIsPrivate() const -> bool { return isPrivate; }
  [[nodiscard]] auto getDeclaresOverload() const -> bool { return declaresOverload; }
  [[nodiscard]] auto getIsStatic() const -> bool { return isStatic; }
  [[nodiscard]] auto getOverloadGlyphSpan() const -> llvm::SMRange { return overloadGlyphSpan; }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    return genericParamNames(genericParams);
  }
  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getReturnType() const -> TypeExpr* { return returnType.get(); }
  [[nodiscard]] auto getParameters() const -> NodeList<Parameter> { return parameters; }
  /** The body; null for a declaration without one, and for a body the parser skipped. */
  [[nodiscard]] auto getBody() const -> Compound* { return body.get(); }
  /** Whether the function has a body (also when the parser skipped it). */
  [[nodiscard]] auto hasBody() const -> bool { return body != nullptr || bodySkipped; }
  /** The parser left the body out (Parser::setSkipFunctionBodies): nothing may check or
   *  generate it. */
  [[nodiscard]] auto isBodySkipped() const -> bool { return bodySkipped; }
  auto markBodySkipped() -> void { bodySkipped = true; }
  [[nodiscard]] auto isAsync() const -> bool { return asyncFunc; }
  [[nodiscard]] auto isWrittenByDerive() const -> bool { return writtenByDerive; }
  auto markWrittenByDerive() -> void { writtenByDerive = true; }
  auto markAsync() -> void { asyncFunc = true; }
  [[nodiscard]] auto isCoroutine() const -> bool { return coroutine; }
  auto markCoroutine() -> void { coroutine = true; }
  [[nodiscard]] auto getVarArgs() const -> bool { return varargs; }
  /** The last parameter is variadic (`xs: T...`, see Parameter::variadic). */
  [[nodiscard]] auto takesVariadic() const -> bool {
    return !parameters.empty() && parameters.back()->variadic;
  }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  /** Symbol for this declaration (set by typechecker; used by LSP for overload resolution). */
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getGenericScope() const -> SymbolTable* { return genericScope; }
  auto setGenericScope(SymbolTable* scopePtr) const -> void { genericScope = scopePtr; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    auto ret = fmt::format("{}: {}({}", treeLabel(srcMgr, prefix, isTail, "FuncDecl"), name,
                           Parameter::listToString(parameters, srcMgr, prefix, isTail, true));
    if (!genericParams.empty()) {
      ret += "[" + llvm::join(getGenericParams(), ", ") + "]";
    }
    if (varargs) {
      ret += ", ...";
    }
    ret += ") -> " + returnType->toString(srcMgr, prefix, isTail) + "\n";
    if (body != nullptr) {
      ret += body->toString(srcMgr, childPrefix(prefix, isTail), true);
    }
    return ret;
  }
};

inline Enum::Enum(llvm::SMRange loc, std::string identifier, llvm::SMRange nameSpan,
                  std::vector<GenericParamDecl> genericParams, std::vector<EnumValueDecl> values,
                  std::vector<std::unique_ptr<FuncDecl>> methods, bool exported)
    : Node(loc), identifier(std::move(identifier)), nameSpan(nameSpan),
      genericParams(std::move(genericParams)), values(std::move(values)),
      methods(std::move(methods)), exported(exported) {}

inline Enum::~Enum() = default;

class TraitDecl : public Node<TraitDecl, Statement, ASTKind::TraitDecl> {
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
      : Node(loc), identifier(std::move(identifier)), nameSpan(nameSpan),
        genericParams(std::move(genericParams)), requirements(std::move(requirements)),
        exported(exported) {}

  [[nodiscard]] auto getIdentifier() const -> std::string { return identifier; }
  [[nodiscard]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    return genericParamNames(genericParams);
  }
  [[nodiscard]] auto getRequirements() const -> NodeList<FuncDecl> { return requirements; }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {}\n{}", treeLabel(srcMgr, prefix, isTail, "Trait"), identifier,
                       joinTree(requirements, srcMgr, childPrefix(prefix, isTail)));
  }
};

class ExternFuncDecl : public Node<ExternFuncDecl, Statement, ASTKind::ExternFuncDecl> {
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
      : Node(loc), name(std::move(name)), nameSpan(nameSpan),
        genericParams(std::move(genericParams)), returnType(std::move(returnType)),
        parameters(std::move(parameters)), varargs(varargs), exported(exported),
        library(std::move(library)) {}

  [[nodiscard]] auto getName() const -> std::string { return name; }
  [[nodiscard]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    return genericParamNames(genericParams);
  }
  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getReturnType() const -> TypeExpr* { return returnType.get(); }
  [[nodiscard]] auto getParameters() const -> NodeList<Parameter> { return parameters; }
  [[nodiscard]] auto getVarArgs() const -> bool { return varargs; }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getLibrary() const -> const std::string& { return library; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getGenericScope() const -> SymbolTable* { return genericScope; }
  auto setGenericScope(SymbolTable* scopePtr) const -> void { genericScope = scopePtr; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {}({}{}) -> {}\n", treeLabel(srcMgr, prefix, isTail, "ExternFuncDecl"),
                       name, Parameter::listToString(parameters, srcMgr, prefix, isTail, true),
                       varargs ? ", ..." : "", returnType->toString(srcMgr, prefix, isTail));
  }
};

class LambdaExpr : public Node<LambdaExpr, Expression, ASTKind::LambdaExpr> {
  std::vector<GenericParamDecl> genericParams;
  std::vector<std::unique_ptr<Parameter>> parameters;
  std::unique_ptr<TypeExpr> returnType;
  std::unique_ptr<Expression> expressionBody;
  std::unique_ptr<Compound> blockBody;
  mutable Value* resolvedSymbol = nullptr;
  mutable std::string selfName;
  mutable bool selfNameMutable = false;

public:
  LambdaExpr(llvm::SMRange loc, std::vector<GenericParamDecl> genericParams,
             std::vector<std::unique_ptr<Parameter>> parameters,
             std::unique_ptr<TypeExpr> returnType, std::unique_ptr<Expression> expressionBody,
             std::unique_ptr<Compound> blockBody)
      : Node(loc), genericParams(std::move(genericParams)), parameters(std::move(parameters)),
        returnType(std::move(returnType)), expressionBody(std::move(expressionBody)),
        blockBody(std::move(blockBody)) {}

  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
    return genericParams;
  }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    return genericParamNames(genericParams);
  }

  [[nodiscard]] auto getParameters() const -> NodeList<Parameter> { return parameters; }
  [[nodiscard]] auto getReturnType() const -> TypeExpr* { return returnType.get(); }
  [[nodiscard]] auto isExpressionBody() const -> bool { return expressionBody != nullptr; }
  [[nodiscard]] auto getExpressionBody() const -> Expression* { return expressionBody.get(); }
  [[nodiscard]] auto getBlockBody() const -> Compound* { return blockBody.get(); }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  /** The variable this lambda initializes (`let f = func(...) { ... f(...) ... }`): inside its
   *  body the name means the lambda itself, so it can call itself. Empty otherwise. */
  [[nodiscard]] auto getSelfName() const -> const std::string& { return selfName; }
  /** The variable is a `var`: it may be reassigned, so the lambda may not use its name. */
  [[nodiscard]] auto isSelfNameMutable() const -> bool { return selfNameMutable; }
  auto setSelfName(std::string name, bool isMutable) const -> void {
    selfName = std::move(name);
    selfNameMutable = isMutable;
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string ret =
        fmt::format("{}: func({})", treeLabel(srcMgr, prefix, isTail, "LambdaExpr"),
                    Parameter::listToString(parameters, srcMgr, prefix, isTail, false));
    if (returnType != nullptr) {
      ret += " -> " + returnType->toString(srcMgr, prefix, isTail);
    }
    if (expressionBody != nullptr) {
      ret += " => " + expressionBody->toString(srcMgr, prefix, true);
    } else if (blockBody != nullptr) {
      ret += "\n" + blockBody->toString(srcMgr, childPrefix(prefix, isTail), true);
    }
    return ret;
  }
};

class FuncCall : public Node<FuncCall, Expression, ASTKind::FuncCall> {
  std::string name;
  std::vector<std::unique_ptr<TypeExpr>> explicitTypeArgs;
  /** Mutable for the typechecker only: gatherVariadicArguments rewrites the call. */
  mutable std::vector<std::unique_ptr<Expression>> arguments;
  /** The typechecker gathered the arguments of a variadic parameter into the last argument, a
   *  list literal (gatherVariadicArguments). */
  mutable bool gathersVariadic = false;
  /** The typechecker found the `...` of this call forwarding a pack (`f(args...)` for
   *  `f: func(A...) -> R`), not spreading a list. */
  mutable bool forwardsPack = false;
  mutable Value* resolvedSymbol = nullptr;
  /** When true, codegen calls the base implementation (from `super.method(...)`). */
  mutable bool superDispatch = false;
  /** A call the parser made for `async` / `await` (see Parser::parseUnary, lowerAsyncBody):
   *  the `join()` of a top-level `await`, or a coroutine intrinsic, which such a call may name
   *  outside the standard library. */
  bool fromAsyncSyntax = false;
  /** `f(a, args...)`: the last argument is a pack, whose values are passed one by one, or a list
   *  given to a variadic parameter (`f(a, items...)` for `f(a: A, xs: T...)`). */
  bool spreadsLast = false;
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
  /** The callee's signature with the call's type arguments applied (`func() -> int` for
   *  `getVal` on a `Box<int>`), for the LSP; null when the callee is not generic or no index is
   *  built. */
  mutable Type* instantiatedCalleeType = nullptr;
  /** `await recv.name(args)` in an async function, where the receiver's class implements the
   *  operation as an awaitable one (`__await_<name>` and `__await_<name>_result`): set by the
   *  typechecker, lowered to a suspension point by codegen (Codegen::emitAwaitOperation). */
  mutable bool awaitsOperation = false;

public:
  FuncCall(llvm::SMRange loc, std::string name,
           std::vector<std::unique_ptr<TypeExpr>> explicitTypeArgs,
           std::vector<std::unique_ptr<Expression>> arguments)
      : Node(loc), name(std::move(name)), explicitTypeArgs(std::move(explicitTypeArgs)),
        arguments(std::move(arguments)) {}
  [[nodiscard]] auto isFromAsyncSyntax() const -> bool { return fromAsyncSyntax; }
  auto markFromAsyncSyntax() -> void { fromAsyncSyntax = true; }
  [[nodiscard]] auto isAwaitedOperation() const -> bool { return awaitsOperation; }
  auto setAwaitedOperation(bool value) const -> void { awaitsOperation = value; }
  [[nodiscard]] auto spreadsLastArgument() const -> bool { return spreadsLast; }
  auto markSpreadsLastArgument() -> void { spreadsLast = true; }
  /** The last argument is the list of a variadic parameter: spread by the call (`f(xs...)`), or
   *  gathered by the typechecker (`f(1, 2)` checked as `f([1, 2]...)`). */
  [[nodiscard]] auto passesVariadicList() const -> bool {
    return (spreadsLast && !forwardsPack) || gathersVariadic;
  }
  auto markForwardsPack() const -> void { forwardsPack = true; }
  [[nodiscard]] auto gathersVariadicArguments() const -> bool { return gathersVariadic; }
  /** `f(a, 1, 2)` for `f(a: A, xs: int...)`: the arguments from \p first on become one list
   *  literal, the call's last argument (an empty one for none), so the rest of the compiler sees
   *  a call that passes the list. Undone by scatterVariadicArguments. */
  auto gatherVariadicArguments(size_t first) const -> void;
  auto scatterVariadicArguments() const -> void;

  [[nodiscard]] auto getName() const -> std::string { return name; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getSuperDispatch() const -> bool { return superDispatch; }
  auto setSuperDispatch(bool value) const -> void { superDispatch = value; }
  /** `super.new(self, ...)`: the older spelling of `super.new(...)`, which passes `self` itself
   *  (as every `super.method(...)` does). Still accepted, with a warning. */
  [[nodiscard]] auto passesSelfToSuperConstructor() const -> bool {
    if (name != "new" || arguments.empty()) {
      return false;
    }
    const auto* first = llvm::dyn_cast_if_present<Literal>(arguments.front().get());
    return first != nullptr && first->getType() == TokenType::IDENTIFIER &&
           first->getValue() == "self";
  }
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
  [[nodiscard]] auto getInstantiatedCalleeType() const -> Type* { return instantiatedCalleeType; }
  auto setInstantiatedCalleeType(Type* type) const -> void { instantiatedCalleeType = type; }
  [[nodiscard]] auto getExplicitTypeArgs() const -> NodeList<TypeExpr> { return explicitTypeArgs; }
  [[nodiscard]] auto getArguments() const -> NodeList<Expression> { return arguments; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return name + "(" + joinInline(arguments, srcMgr, prefix, isTail) +
           (spreadsLast ? "...)" : ")");
  }
};

/** `super` as the left-hand side of `super.method(...)` (constructor or instance method). */
class SuperExpr : public Node<SuperExpr, Expression, ASTKind::SuperExpr> {
public:
  using Node::Node;

  auto toString(llvm::SourceMgr* /*srcMgr*/, const std::string& /*prefix*/, bool /*isTail*/) const
      -> std::string override {
    return "super";
  }
};

class Assignment : public Node<Assignment, Statement, ASTKind::Assignment> {
  std::unique_ptr<Expression> lhs;
  TokenType op;
  std::unique_ptr<Expression> rhs;
  /** `a, b = b, a`: hidden names for the values, one per target (see getValueNames). */
  std::vector<std::unique_ptr<Literal>> valueNames;

public:
  Assignment(llvm::SMRange loc, std::unique_ptr<Expression> lhs, TokenType op,
             std::unique_ptr<Expression> rhs, std::vector<std::unique_ptr<Literal>> valueNames = {})
      : Node(loc), lhs(std::move(lhs)), op(op), rhs(std::move(rhs)),
        valueNames(std::move(valueNames)) {}

  /** The target, or for `a, b = ...` a TupleLiteral of the targets. */
  [[nodiscard]] auto getLeftHandSide() const -> Expression* { return lhs.get(); }
  [[nodiscard]] auto getOperator() const -> TokenType { return op; }
  /** The value, or for `a, b = b, a` the tuple of values (a TupleLiteral when written apart). */
  [[nodiscard]] auto getRightHandSide() const -> Expression* { return rhs.get(); }
  /** `a, b = b, a`: every value is evaluated before any target is assigned. */
  [[nodiscard]] auto assignsSeveral() const -> bool { return !valueNames.empty(); }
  /** The targets: the left-hand side, or each element of `a, b = ...`. */
  [[nodiscard]] auto getTargets() const -> std::vector<Expression*>;
  /** `a, b = b, a` assigns target i from a hidden variable holding value i: these name them. */
  [[nodiscard]] auto getValueNames() const -> NodeList<Literal> { return valueNames; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {} {} {}\n", treeLabel(srcMgr, prefix, isTail, "Assignment"),
                       lhs->toString(srcMgr, prefix, isTail), NAMEOF_ENUM(op),
                       rhs->toString(srcMgr, prefix, isTail));
  }
};

class ExpressionStatement
    : public Node<ExpressionStatement, Statement, ASTKind::ExpressionStatement> {
  std::unique_ptr<Expression> expr;
  bool programResult = false;

public:
  ExpressionStatement(llvm::SMRange loc, std::unique_ptr<Expression> expr)
      : Node(loc), expr(std::move(expr)) {}

  [[nodiscard]] auto getExpression() const -> Expression* { return expr.get(); }
  /** The call of the `@main` function the parser adds at the end of the program: its value (an
   * `int`, or none) is the program's exit code. */
  [[nodiscard]] auto isProgramResult() const -> bool { return programResult; }
  auto markProgramResult() -> void { programResult = true; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {}\n", treeLabel(srcMgr, prefix, isTail, "Expression"),
                       expr->toString(srcMgr, prefix, isTail));
  }
};

class BinaryOp : public Node<BinaryOp, Expression, ASTKind::BinaryOp> {
  std::unique_ptr<Expression> left;
  TokenType op;
  std::unique_ptr<Expression> right;

public:
  BinaryOp(llvm::SMRange loc, std::unique_ptr<Expression> left, TokenType op,
           std::unique_ptr<Expression> right)
      : Node(loc), left(std::move(left)), op(op), right(std::move(right)) {}

  [[nodiscard]] auto getLeft() const -> Expression* { return left.get(); }
  [[nodiscard]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] auto getRight() const -> Expression* { return right.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return operandToString(left.get(), srcMgr, prefix, isTail) + " " +
           std::string{NAMEOF_ENUM(op)} + " " +
           operandToString(right.get(), srcMgr, prefix, isTail);
  }
};

/**
 * A call of an expression's value: `(func() -> int => 1)()`, `makeAdder(1)(2)`, `handlers[0](x)`.
 * The arguments live in \c call, a FuncCall named \c bindingName(): the typechecker and codegen
 * bind the callee's value under that name and check / lower the call as one of a function
 * variable.
 */
class CallExpr : public Node<CallExpr, Expression, ASTKind::CallExpr> {
  std::unique_ptr<Expression> callee;
  std::unique_ptr<FuncCall> call;

public:
  CallExpr(llvm::SMRange loc, std::unique_ptr<Expression> callee, std::unique_ptr<FuncCall> call)
      : Node(loc), callee(std::move(callee)), call(std::move(call)) {}

  [[nodiscard]] auto getCallee() const -> Expression* { return callee.get(); }
  [[nodiscard]] auto getCall() const -> FuncCall* { return call.get(); }
  [[nodiscard]] auto getArguments() const -> NodeList<Expression> { return call->getArguments(); }
  /** Name of the call's FuncCall: unique per call site, never a source identifier. */
  [[nodiscard]] auto bindingName() const -> std::string { return call->getName(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return "(" + callee->toString(srcMgr, prefix, isTail) + ")(" +
           joinInline(call->getArguments(), srcMgr, prefix, isTail) + ")";
  }
};

class SubscriptOp : public Node<SubscriptOp, Expression, ASTKind::SubscriptOp> {
  std::unique_ptr<Expression> left;
  std::unique_ptr<Expression> index;

public:
  SubscriptOp(llvm::SMRange loc, std::unique_ptr<Expression> left,
              std::unique_ptr<Expression> index)
      : Node(loc), left(std::move(left)), index(std::move(index)) {}

  [[nodiscard]] auto getLeft() const -> Expression* { return left.get(); }
  [[nodiscard]] auto getIndex() const -> Expression* { return index.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return operandToString(left.get(), srcMgr, prefix, isTail) + "[" +
           index->toString(srcMgr, prefix, isTail) + "]";
  }
};

class IsOp : public Node<IsOp, Expression, ASTKind::IsOp> {
  std::unique_ptr<Expression> left;
  TokenType op;
  std::unique_ptr<TypeExpr> right;
  /** Filled by typechecker; used by codegen without re-visiting the RHS `TypeExpr`. */
  mutable Type* resolvedRhsType = nullptr;

public:
  IsOp(llvm::SMRange loc, std::unique_ptr<Expression> left, TokenType op,
       std::unique_ptr<TypeExpr> right)
      : Node(loc), left(std::move(left)), op(op), right(std::move(right)) {}

  [[nodiscard]] auto getLeft() const -> Expression* { return left.get(); }
  [[nodiscard]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] auto getRight() const -> TypeExpr* { return right.get(); }
  [[nodiscard]] auto getResolvedRhsType() const -> Type* { return resolvedRhsType; }
  auto setResolvedRhsType(Type* t) const -> void { resolvedRhsType = t; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return operandToString(left.get(), srcMgr, prefix, isTail) + " " +
           std::string{NAMEOF_ENUM(op)} + " " + right->toString(srcMgr, prefix, isTail);
  }
};

class CastOp : public Node<CastOp, Expression, ASTKind::CastOp> {
  std::unique_ptr<Expression> expr;
  std::unique_ptr<TypeExpr> type;
  /** Written in parentheses (`(n as int) % 3`), which the formatter keeps for readers. */
  bool parenthesized = false;

public:
  CastOp(llvm::SMRange loc, std::unique_ptr<Expression> expr, std::unique_ptr<TypeExpr> type)
      : Node(loc), expr(std::move(expr)), type(std::move(type)) {}

  [[nodiscard]] auto getExpression() const -> Expression* { return expr.get(); }
  [[nodiscard]] auto getType() const -> TypeExpr* { return type.get(); }
  [[nodiscard]] auto isParenthesized() const -> bool { return parenthesized; }
  auto markParenthesized() -> void { parenthesized = true; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return operandToString(expr.get(), srcMgr, prefix, isTail) + " as " +
           type->toString(srcMgr, prefix, isTail);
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
  /// Whether the arm can finish with a value (the typechecker's answer). An arm that always
  /// leaves (`return`, `break`, `continue`, `exit(...)`) yields nothing.
  mutable bool fallsThrough = true;
};

class MatchExpr : public Node<MatchExpr, Expression, ASTKind::MatchExpr> {
  std::unique_ptr<Expression> scrutinee;
  std::vector<MatchArm> arms;
  mutable Type* resolvedType = nullptr;
  mutable bool usesEnumDispatch = false;
  std::vector<CommentTrivia> trailingDetachedComments;
  unsigned extraBlankLinesBeforeTrailingDetachedComments = 0;

public:
  MatchExpr(llvm::SMRange loc, std::unique_ptr<Expression> scrutinee, std::vector<MatchArm> arms)
      : Node(loc), scrutinee(std::move(scrutinee)), arms(std::move(arms)) {}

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
          out += "(" + llvm::join(arm.pattern.bindings, ", ") + ")";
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

class BlockExpr : public Node<BlockExpr, Expression, ASTKind::BlockExpr> {
  std::unique_ptr<Compound> body;
  std::unique_ptr<Expression> tailExpr;
  mutable Type* resolvedType = nullptr;

public:
  BlockExpr(llvm::SMRange loc, std::unique_ptr<Compound> body, std::unique_ptr<Expression> tailExpr)
      : Node(loc), body(std::move(body)), tailExpr(std::move(tailExpr)) {}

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

class UnaryOp : public Node<UnaryOp, Expression, ASTKind::UnaryOp> {
  TokenType op;
  std::unique_ptr<Expression> expr;

public:
  UnaryOp(llvm::SMRange loc, TokenType op, std::unique_ptr<Expression> expr)
      : Node(loc), op(op), expr(std::move(expr)) {}

  [[nodiscard]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] auto getExpression() const -> Expression* { return expr.get(); }

  /** `-9223372036854775808`: INT64_MIN, an `int`, although the literal alone is a `uint64`. */
  [[nodiscard]] auto isNegatedInt64MinLiteral() const -> bool {
    auto const* lit = llvm::dyn_cast_if_present<Literal>(expr.get());
    return op == TokenType::MINUS && lit != nullptr && lit->getType() == TokenType::INTEGER &&
           integerLiteralIsInt64MinMagnitude(lit->getValue());
  }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return std::string{NAMEOF_ENUM(op)} + operandToString(expr.get(), srcMgr, prefix, isTail);
  }
};

class ListLiteral : public Node<ListLiteral, Expression, ASTKind::ListLiteral> {
  std::vector<std::unique_ptr<Expression>> elements;
  mutable Type* resolvedType = nullptr;

public:
  ListLiteral(llvm::SMRange loc, std::vector<std::unique_ptr<Expression>> elements)
      : Node(loc), elements(std::move(elements)) {}

  [[nodiscard]] auto getElements() const -> NodeList<Expression> { return elements; }
  /** Moves the elements out (the parser splitting `var x, y = (a, b)` fields). */
  auto takeElements() -> std::vector<std::unique_ptr<Expression>> { return std::move(elements); }
  [[nodiscard]] auto getResolvedType() const -> Type* { return resolvedType; }
  auto setResolvedType(Type* type) const -> void { resolvedType = type; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return "[" + joinInline(elements, srcMgr, prefix, isTail) + "]";
  }
};

inline auto FuncCall::gatherVariadicArguments(size_t first) const -> void {
  std::vector<std::unique_ptr<Expression>> elements;
  for (size_t i = first; i < arguments.size(); ++i) {
    elements.push_back(std::move(arguments[i]));
  }
  arguments.resize(first);
  llvm::SMRange const listSpan =
      elements.empty() ? llvm::SMRange{getEnd(), getEnd()}
                       : llvm::SMRange{elements.front()->getStart(), elements.back()->getEnd()};
  arguments.push_back(std::make_unique<ListLiteral>(listSpan, std::move(elements)));
  gathersVariadic = true;
}
inline auto FuncCall::scatterVariadicArguments() const -> void {
  if (!gathersVariadic) {
    return;
  }
  auto* list = llvm::cast<ListLiteral>(arguments.back().get());
  std::vector<std::unique_ptr<Expression>> elements = list->takeElements();
  arguments.pop_back();
  for (auto& element : elements) {
    arguments.push_back(std::move(element));
  }
  gathersVariadic = false;
}

class DictLiteral : public Node<DictLiteral, Expression, ASTKind::DictLiteral> {
  std::vector<std::unique_ptr<Expression>> keys;
  std::vector<std::unique_ptr<Expression>> values;
  mutable Type* resolvedType = nullptr;

public:
  DictLiteral(llvm::SMRange loc, std::vector<std::unique_ptr<Expression>> keyExprs,
              std::vector<std::unique_ptr<Expression>> valueExprs)
      : Node(loc), keys(std::move(keyExprs)), values(std::move(valueExprs)) {
    assert(keys.size() == values.size() && "DictLiteral requires equal number of keys and values");
  }

  [[nodiscard]] auto getKeys() const -> NodeList<Expression> { return keys; }
  [[nodiscard]] auto getValues() const -> NodeList<Expression> { return values; }
  [[nodiscard]] auto getResolvedType() const -> Type* { return resolvedType; }
  auto setResolvedType(Type* type) const -> void { resolvedType = type; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    std::string result = "{";
    for (size_t i = 0; i < keys.size(); ++i) {
      result += (i > 0 ? ", " : "") + keys[i]->toString(srcMgr, prefix, isTail) + ": " +
                values[i]->toString(srcMgr, prefix, isTail);
    }
    return result + "}";
  }
};

class TupleLiteral : public Node<TupleLiteral, Expression, ASTKind::TupleLiteral> {
  std::vector<std::unique_ptr<Expression>> elements;
  mutable Type* resolvedType = nullptr;

public:
  TupleLiteral(llvm::SMRange loc, std::vector<std::unique_ptr<Expression>> elements)
      : Node(loc), elements(std::move(elements)) {}

  [[nodiscard]] auto getElements() const -> NodeList<Expression> { return elements; }
  /** Moves the elements out (the parser splitting `var x, y = (a, b)` fields). */
  auto takeElements() -> std::vector<std::unique_ptr<Expression>> { return std::move(elements); }
  [[nodiscard]] auto getResolvedType() const -> Type* { return resolvedType; }
  auto setResolvedType(Type* type) const -> void { resolvedType = type; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return "(" + joinInline(elements, srcMgr, prefix, isTail) +
           (elements.size() == 1U ? ",)" : ")");
  }
};

inline auto Assignment::getTargets() const -> std::vector<Expression*> {
  if (!assignsSeveral()) {
    return {lhs.get()};
  }
  return llvm::cast<TupleLiteral>(lhs.get())->getElements();
}

class DotOp : public Node<DotOp, Expression, ASTKind::DotOp> {
  std::unique_ptr<Expression> left;
  TokenType op;
  std::unique_ptr<Expression> right;

public:
  DotOp(llvm::SMRange loc, std::unique_ptr<Expression> left, TokenType op,
        std::unique_ptr<Expression> right)
      : Node(loc), left(std::move(left)), op(op), right(std::move(right)) {}

  [[nodiscard]] auto getLeft() const -> Expression* { return left.get(); }
  [[nodiscard]] auto getOperator() const -> TokenType { return op; }
  [[nodiscard]] auto getRight() const -> Expression* { return right.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return operandToString(left.get(), srcMgr, prefix, isTail) + "." +
           right->toString(srcMgr, prefix, isTail);
  }
};

class Else : public Node<Else, Expression, ASTKind::Else> {
public:
  using Node::Node;

  auto toString(llvm::SourceMgr* /*srcMgr*/, const std::string& /*prefix*/, bool /*isTail*/) const
      -> std::string override {
    return "Else";
  }
};

class Break : public Node<Break, Statement, ASTKind::Break> {
public:
  using Node::Node;

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return treeLabel(srcMgr, prefix, isTail, "Break") + ":\n";
  }
};

class Continue : public Node<Continue, Statement, ASTKind::Continue> {
public:
  using Node::Node;

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return treeLabel(srcMgr, prefix, isTail, "Continue") + ":\n";
  }
};

class Return : public Node<Return, Statement, ASTKind::Return> {
  std::unique_ptr<Expression> value;

public:
  Return(llvm::SMRange loc, std::unique_ptr<Expression> value)
      : Node(loc), value(std::move(value)) {}

  [[nodiscard]] auto getValue() const -> Expression* { return value.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {}\n", treeLabel(srcMgr, prefix, isTail, "Return"),
                       value ? value->toString(srcMgr, prefix, true) : "void");
  }
};

class Defer : public Node<Defer, Statement, ASTKind::Defer> {
  std::unique_ptr<Statement> stmt;

public:
  Defer(llvm::SMRange loc, std::unique_ptr<Statement> stmt) : Node(loc), stmt(std::move(stmt)) {}

  [[nodiscard]] auto getStatement() const -> Statement* { return stmt.get(); }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return treeLabel(srcMgr, prefix, isTail, "Defer") + ":\n" +
           stmt->toString(srcMgr, childPrefix(prefix, isTail), true);
  }
};

class UnimplementedStatement
    : public Node<UnimplementedStatement, Statement, ASTKind::UnimplementedStatement> {
  std::string message;

public:
  UnimplementedStatement(llvm::SMRange loc, std::string message)
      : Node(loc), message(std::move(message)) {}

  [[nodiscard]] auto getMessage() const -> const std::string& { return message; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    return fmt::format("{}: {}\n", treeLabel(srcMgr, prefix, isTail, "Unimplemented"), message);
  }
};

class Class : public Node<Class, Statement, ASTKind::Class>, public Decorated {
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
      : Node(loc), identifier(std::move(identifier)), nameSpan(nameSpan),
        genericParams(std::move(genericParams)), implTraitNames(std::move(implTraitNames)),
        implTraitSpans(std::move(implTraitSpans)), implTraitTypeArgs(std::move(implTraitTypeArgs)),
        baseType(std::move(baseType)), baseTypeSpan(baseTypeSpan), fields(std::move(fields)),
        methods(std::move(methods)), exported(exported) {};

  [[nodiscard]] auto getIdentifier() const -> std::string { return identifier; }
  [[nodiscard]] auto getNameSpan() const -> llvm::SMRange { return nameSpan; }
  [[nodiscard]] auto getGenericParams() const -> std::vector<std::string> {
    return genericParamNames(genericParams);
  }
  [[nodiscard]] auto getGenericParamDecls() const -> const std::vector<GenericParamDecl>& {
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
  [[nodiscard]] auto getFields() const -> NodeList<VarDecl> { return fields; }
  /** Hands over the methods (a parser that parsed them to put into another class). */
  auto takeMethods() -> std::vector<std::unique_ptr<FuncDecl>> { return std::move(methods); }
  [[nodiscard]] auto getMethods() const -> NodeList<FuncDecl> { return methods; }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  [[nodiscard]] auto getResolvedSymbol() const -> Value* { return resolvedSymbol; }
  auto setResolvedSymbol(Value* v) const -> void { resolvedSymbol = v; }
  [[nodiscard]] auto getGenericScope() const -> SymbolTable* { return genericScope; }
  auto setGenericScope(SymbolTable* scopePtr) const -> void { genericScope = scopePtr; }

  auto toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
      -> std::string override {
    const std::string inner = childPrefix(prefix, isTail);
    std::string fieldsStr;
    for (const auto& field : fields) {
      // The last member is drawn as the tail: a field only when no method follows.
      fieldsStr += field->toString(srcMgr, inner, methods.empty() && field == fields.back());
    }
    return fmt::format("{}: {}\n{}{}", treeLabel(srcMgr, prefix, isTail, "Class"), identifier,
                       fieldsStr, joinTree(methods, srcMgr, inner));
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

/** \p Decl is FuncDecl or ExternFuncDecl (which has no body). */
template <typename Decl>
[[nodiscard]] auto makeFuncLikeDeclView(const Decl* node) -> FuncLikeDeclView {
  if (node == nullptr) {
    return {};
  }
  Compound* body = nullptr;
  if constexpr (std::is_same_v<Decl, FuncDecl>) {
    body = node->getBody();
  }
  return FuncLikeDeclView{
      .name = node->getName(),
      .nameSpan = node->getNameSpan(),
      .genericParams = &node->getGenericParamDecls(),
      .parameters = node->getParameters(),
      .returnType = node->getReturnType(),
      .body = body,
      .resolvedSymbol = node->getResolvedSymbol(),
      .genericScope = node->getGenericScope(),
  };
}

[[nodiscard]] inline auto getEnumValueDecls(const Enum* node) -> std::vector<NamedSpan> {
  std::vector<NamedSpan> out;
  if (node != nullptr) {
    for (const EnumValueDecl& value : node->getValueDecls()) {
      out.push_back(NamedSpan{.name = value.name, .span = value.span});
    }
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
