#include <array>
#include <string>
#include <string_view>

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/Casting.h>

#include <fmt/format.h>
#include <nameof.hpp>

#include "liblesma/AST/AST.h"

using namespace lesma;

namespace {

auto childPrefix(const std::string& prefix, bool isTail) -> std::string {
  return prefix + (isTail ? "    " : "│   ");
}

auto treeLabel(const AST* node, llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail,
               std::string_view name) -> std::string {
  auto [startLine, startCol] = srcMgr->getLineAndColumn(node->getStart());
  auto [endLine, endCol] = srcMgr->getLineAndColumn(node->getEnd());
  return fmt::format("{}{}{}[Line({}-{}):Col({}-{})]", prefix, isTail ? "└──" : "├──", name,
                     startLine, endLine, startCol, endCol);
}

auto operandToString(const Expression* operand, llvm::SourceMgr* srcMgr, const std::string& prefix,
                     bool isTail) -> std::string {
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

template <typename Nodes>
auto joinInline(const Nodes& nodes, llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail)
    -> std::string {
  std::string out;
  for (size_t i = 0; i < nodes.size(); ++i) {
    out += (i > 0 ? ", " : "") + nodes[i]->toString(srcMgr, prefix, isTail);
  }
  return out;
}

template <typename Nodes>
auto joinTree(const Nodes& nodes, llvm::SourceMgr* srcMgr, const std::string& prefix)
    -> std::string {
  std::string out;
  for (size_t i = 0; i < nodes.size(); ++i) {
    out += nodes[i]->toString(srcMgr, prefix, i + 1 == nodes.size());
  }
  return out;
}

auto paramsToString(NodeList<Parameter> params, llvm::SourceMgr* srcMgr, const std::string& prefix,
                    bool isTail, bool withDefaults) -> std::string {
  std::string out;
  for (const Parameter* param : params) {
    out += (out.empty() ? "" : ", ") + param->name + ": " +
           (param->type != nullptr ? param->type->toString(srcMgr, prefix, isTail) : "?") +
           (param->variadic ? "..." : "");
    if (withDefaults && param->defaultVal != nullptr) {
      out += "= " + param->defaultVal->toString(srcMgr, prefix, isTail);
    }
  }
  return out;
}

} // namespace

auto AST::toString(llvm::SourceMgr* srcMgr, const std::string& prefix, bool isTail) const
    -> std::string {
  auto label = [&](std::string_view name) { return treeLabel(this, srcMgr, prefix, isTail, name); };
  switch (getKind()) {
  case ASTKind::Literal: {
    const auto* n = llvm::cast<Literal>(this);
    if (n->getType() == TokenType::STRING) {
      return '"' + n->getValue() + '"';
    }
    if (n->getType() == TokenType::NIL || n->getType() == TokenType::INTEGER ||
        n->getType() == TokenType::DOUBLE || n->getType() == TokenType::IDENTIFIER ||
        n->getType() == TokenType::BOOL) {
      return n->getValue();
    }
    return "Unknown literal";
  }
  case ASTKind::StringInterpolation: {
    const auto* n = llvm::cast<StringInterpolation>(this);
    std::string inner;
    auto exprs = n->getExprs();
    for (size_t i = 0; i < exprs.size(); ++i) {
      inner += n->getChunks()[i] + "${" + exprs[i]->toString(srcMgr, prefix, true) + "}";
    }
    inner += n->getChunks().back();
    return fmt::format("{}: \"{}\"\n", label("StringInterpolation"), inner);
  }
  case ASTKind::Compound:
    return label("Compound") + ":\n" +
           joinTree(llvm::cast<Compound>(this)->getChildren(), srcMgr, childPrefix(prefix, isTail));
  case ASTKind::TypeExpr: {
    const auto* n = llvm::cast<TypeExpr>(this);
    return n->isSpread() ? n->getName() + "..." : n->getName();
  }
  case ASTKind::Enum: {
    const auto* n = llvm::cast<Enum>(this);
    return fmt::format("{}: {} with: {}\n", label("Enum"), n->getIdentifier(),
                       llvm::join(n->getValues(), ", "));
  }
  case ASTKind::Import: {
    const auto* n = llvm::cast<Import>(this);
    return fmt::format("{}: {} as {} from {}\n", label("Import"), n->getTarget(), n->getAlias(),
                       n->isModuleName() ? "module" : "file");
  }
  case ASTKind::ReExport: {
    std::vector<std::string> spelled;
    for (const ImportedNameBinding& b : llvm::cast<ReExport>(this)->getNames()) {
      spelled.push_back(b.alias.empty() ? b.name : b.name + " as " + b.alias);
    }
    return fmt::format("{}: {}\n", label("ReExport"), llvm::join(spelled, ", "));
  }
  case ASTKind::TypeAlias: {
    const auto* n = llvm::cast<TypeAlias>(this);
    return fmt::format("{}: {} = {}\n", label("TypeAlias"), n->getIdentifier(),
                       n->getAliasedType() != nullptr ? n->getAliasedType()->getName()
                                                      : "<missing>");
  }
  case ASTKind::VarDecl: {
    const auto* n = llvm::cast<VarDecl>(this);
    return fmt::format("{}: {}{}{}\n", label("VarDecl"),
                       joinInline(n->getVarLiterals(), srcMgr, prefix, isTail),
                       n->getType() ? ": " + n->getType()->toString(srcMgr, prefix, isTail) : "",
                       n->getValue() ? " = " + n->getValue()->toString(srcMgr, prefix, isTail)
                                     : "");
  }
  case ASTKind::If: {
    const auto* n = llvm::cast<If>(this);
    auto ret = label("If") + ":\n";
    const std::string inner = childPrefix(prefix, isTail);
    auto conds = n->getConds();
    auto blocks = n->getBlocks();
    for (size_t i = 0; i < conds.size(); ++i) {
      const bool last = i + 1 == conds.size();
      ret += fmt::format("{}{}Cond: {}\n{}", inner, last ? "└──" : "├──",
                         conds[i]->toString(srcMgr, inner, last),
                         blocks[i]->toString(srcMgr, childPrefix(inner, last), true));
    }
    return ret;
  }
  case ASTKind::While: {
    const auto* n = llvm::cast<While>(this);
    return fmt::format("{}:\n{}└──Cond: {}\n{}", label("While"), childPrefix(prefix, isTail),
                       n->getCond()->toString(srcMgr, prefix, true),
                       n->getBlock()->toString(srcMgr, prefix + (isTail ? "        " : "│       "),
                                               true));
  }
  case ASTKind::ForIn: {
    const auto* n = llvm::cast<ForIn>(this);
    std::string names;
    for (Literal* name : n->getLoopNames()) {
      names += (names.empty() ? "" : ", ") + name->toString(srcMgr, prefix, true);
    }
    return fmt::format("{}: {} in {}\n{}", label("ForIn"), names,
                       n->getIterable()->toString(srcMgr, prefix, true),
                       n->getBlock()->toString(srcMgr, childPrefix(prefix, isTail), true));
  }
  case ASTKind::FuncDecl: {
    const auto* n = llvm::cast<FuncDecl>(this);
    auto ret = fmt::format("{}: {}({}", label("FuncDecl"), n->getName(),
                           paramsToString(n->getParameters(), srcMgr, prefix, isTail, true));
    if (!n->getGenericParamDecls().empty()) {
      ret += "[" + llvm::join(n->getGenericParams(), ", ") + "]";
    }
    if (n->getVarArgs()) {
      ret += ", ...";
    }
    ret += ") -> " + n->getReturnType()->toString(srcMgr, prefix, isTail) + "\n";
    if (n->getBody() != nullptr) {
      ret += n->getBody()->toString(srcMgr, childPrefix(prefix, isTail), true);
    }
    return ret;
  }
  case ASTKind::TraitDecl: {
    const auto* n = llvm::cast<TraitDecl>(this);
    return fmt::format("{}: {}\n{}", label("Trait"), n->getIdentifier(),
                       joinTree(n->getRequirements(), srcMgr, childPrefix(prefix, isTail)));
  }
  case ASTKind::ExternFuncDecl: {
    const auto* n = llvm::cast<ExternFuncDecl>(this);
    return fmt::format("{}: {}({}{}) -> {}\n", label("ExternFuncDecl"), n->getName(),
                       paramsToString(n->getParameters(), srcMgr, prefix, isTail, true),
                       n->getVarArgs() ? ", ..." : "",
                       n->getReturnType()->toString(srcMgr, prefix, isTail));
  }
  case ASTKind::LambdaExpr: {
    const auto* n = llvm::cast<LambdaExpr>(this);
    std::string ret =
        fmt::format("{}: func({})", label("LambdaExpr"),
                    paramsToString(n->getParameters(), srcMgr, prefix, isTail, false));
    if (n->getReturnType() != nullptr) {
      ret += " -> " + n->getReturnType()->toString(srcMgr, prefix, isTail);
    }
    if (n->getExpressionBody() != nullptr) {
      ret += " => " + n->getExpressionBody()->toString(srcMgr, prefix, true);
    } else if (n->getBlockBody() != nullptr) {
      ret += "\n" + n->getBlockBody()->toString(srcMgr, childPrefix(prefix, isTail), true);
    }
    return ret;
  }
  case ASTKind::FuncCall: {
    const auto* n = llvm::cast<FuncCall>(this);
    return n->getName() + "(" + joinInline(n->getArguments(), srcMgr, prefix, isTail) +
           (n->spreadsLastArgument() ? "...)" : ")");
  }
  case ASTKind::SuperExpr:
    return "super";
  case ASTKind::Assignment: {
    const auto* n = llvm::cast<Assignment>(this);
    return fmt::format("{}: {} {} {}\n", label("Assignment"),
                       n->getLeftHandSide()->toString(srcMgr, prefix, isTail),
                       NAMEOF_ENUM(n->getOperator()),
                       n->getRightHandSide()->toString(srcMgr, prefix, isTail));
  }
  case ASTKind::ExpressionStatement:
    return fmt::format("{}: {}\n", label("Expression"),
                       llvm::cast<ExpressionStatement>(this)->getExpression()->toString(
                           srcMgr, prefix, isTail));
  case ASTKind::BinaryOp: {
    const auto* n = llvm::cast<BinaryOp>(this);
    return operandToString(n->getLeft(), srcMgr, prefix, isTail) + " " +
           std::string{NAMEOF_ENUM(n->getOperator())} + " " +
           operandToString(n->getRight(), srcMgr, prefix, isTail);
  }
  case ASTKind::CallExpr: {
    const auto* n = llvm::cast<CallExpr>(this);
    return "(" + n->getCallee()->toString(srcMgr, prefix, isTail) + ")(" +
           joinInline(n->getArguments(), srcMgr, prefix, isTail) + ")";
  }
  case ASTKind::SubscriptOp: {
    const auto* n = llvm::cast<SubscriptOp>(this);
    return operandToString(n->getLeft(), srcMgr, prefix, isTail) + "[" +
           joinInline(n->getIndices(), srcMgr, prefix, isTail) + "]";
  }
  case ASTKind::IsOp: {
    const auto* n = llvm::cast<IsOp>(this);
    return operandToString(n->getLeft(), srcMgr, prefix, isTail) + " " +
           std::string{NAMEOF_ENUM(n->getOperator())} + " " +
           n->getRight()->toString(srcMgr, prefix, isTail);
  }
  case ASTKind::CastOp: {
    const auto* n = llvm::cast<CastOp>(this);
    return operandToString(n->getExpression(), srcMgr, prefix, isTail) + " as " +
           n->getType()->toString(srcMgr, prefix, isTail);
  }
  case ASTKind::TryExpr: {
    const auto* n = llvm::cast<TryExpr>(this);
    static constexpr std::array<const char*, 4> NAMES{"try", "try?", "try!", "try"};
    std::string out = fmt::format("({} {}", NAMES.at(static_cast<size_t>(n->getMode())),
                                  n->getOperand()->toString(srcMgr, prefix, isTail));
    for (const CatchClause& clause : n->getClauses()) {
      out += fmt::format(" catch {}{} {}", clause.name,
                         clause.type != nullptr ? ": " + clause.type->getName() : std::string{},
                         clause.body->toString(srcMgr, prefix, isTail));
    }
    return out + ")";
  }
  case ASTKind::MatchExpr: {
    const auto* n = llvm::cast<MatchExpr>(this);
    std::string out = "match " + n->getScrutinee()->toString(srcMgr, prefix, isTail) + " { ";
    const auto& arms = n->getArms();
    for (size_t i = 0; i < arms.size(); ++i) {
      const MatchPattern& p = arms[i].pattern;
      if (p.kind == MatchPatternKind::WILDCARD) {
        out += "_";
      } else if (p.kind == MatchPatternKind::ELSE_) {
        out += "else";
      } else if (p.kind == MatchPatternKind::VALUE && p.valueExpr != nullptr) {
        out += p.valueExpr->toString(srcMgr, prefix, isTail);
      } else {
        if (!p.enumName.empty()) {
          out += p.enumName + ".";
        }
        out += p.variantName;
        if (!p.bindings.empty()) {
          out += "(" + llvm::join(p.bindings, ", ") + ")";
        }
      }
      out += " => " + arms[i].body->toString(srcMgr, prefix, isTail);
      if (i + 1U < arms.size()) {
        out += ", ";
      }
    }
    return out + " }";
  }
  case ASTKind::BlockExpr: {
    const auto* n = llvm::cast<BlockExpr>(this);
    std::string out = n->getBody() != nullptr ? n->getBody()->toString(srcMgr, prefix, isTail)
                                              : "{}";
    if (n->getTailExpr() != nullptr) {
      out += n->getTailExpr()->toString(srcMgr, prefix, isTail);
    }
    return out;
  }
  case ASTKind::UnaryOp: {
    const auto* n = llvm::cast<UnaryOp>(this);
    return std::string{NAMEOF_ENUM(n->getOperator())} +
           operandToString(n->getExpression(), srcMgr, prefix, isTail);
  }
  case ASTKind::ListLiteral:
    return "[" + joinInline(llvm::cast<ListLiteral>(this)->getElements(), srcMgr, prefix, isTail) +
           "]";
  case ASTKind::DictLiteral: {
    const auto* n = llvm::cast<DictLiteral>(this);
    auto keys = n->getKeys();
    auto values = n->getValues();
    std::string res = "{";
    for (size_t i = 0; i < keys.size(); ++i) {
      res += (i > 0 ? ", " : "") + keys[i]->toString(srcMgr, prefix, isTail) + ": " +
             values[i]->toString(srcMgr, prefix, isTail);
    }
    return res + "}";
  }
  case ASTKind::TupleLiteral: {
    auto elems = llvm::cast<TupleLiteral>(this)->getElements();
    return "(" + joinInline(elems, srcMgr, prefix, isTail) + (elems.size() == 1U ? ",)" : ")");
  }
  case ASTKind::DotOp: {
    const auto* n = llvm::cast<DotOp>(this);
    return operandToString(n->getLeft(), srcMgr, prefix, isTail) + "." +
           n->getRight()->toString(srcMgr, prefix, isTail);
  }
  case ASTKind::Else:
    return "Else";
  case ASTKind::Break:
    return label("Break") + ":\n";
  case ASTKind::Continue:
    return label("Continue") + ":\n";
  case ASTKind::Return: {
    const auto* n = llvm::cast<Return>(this);
    return fmt::format("{}: {}\n", label("Return"),
                       n->getValue() ? n->getValue()->toString(srcMgr, prefix, true) : "void");
  }
  case ASTKind::Throw:
    return fmt::format("{}: {}\n", label("Throw"),
                       llvm::cast<Throw>(this)->getValue()->toString(srcMgr, prefix, true));
  case ASTKind::Defer:
    return label("Defer") + ":\n" +
           llvm::cast<Defer>(this)->getStatement()->toString(srcMgr, childPrefix(prefix, isTail),
                                                             true);
  case ASTKind::UnimplementedStatement:
    return fmt::format("{}: {}\n", label("Unimplemented"),
                       llvm::cast<UnimplementedStatement>(this)->getMessage());
  case ASTKind::Class: {
    const auto* n = llvm::cast<Class>(this);
    const std::string inner = childPrefix(prefix, isTail);
    auto fields = n->getFields();
    auto methods = n->getMethods();
    std::string fieldsStr;
    for (size_t i = 0; i < fields.size(); ++i) {
      fieldsStr += fields[i]->toString(srcMgr, inner, methods.empty() && i + 1 == fields.size());
    }
    return fmt::format("{}: {}\n{}{}", label("Class"), n->getIdentifier(), fieldsStr,
                       joinTree(methods, srcMgr, inner));
  }
  case ASTKind::Extension: {
    const auto* n = llvm::cast<Extension>(this);
    return fmt::format("{}: {}\n{}", label("Extension"), n->getTarget()->getName(),
                       joinTree(n->getMethods(), srcMgr, childPrefix(prefix, isTail)));
  }
  case ASTKind::Statement:
  case ASTKind::Expression:
    return label("AST") + ":\n";
  }
  return label("AST") + ":\n";
}
