#include "DefiniteAssignment.h"

#include <ranges>

#include <llvm/ADT/STLExtras.h>
#include <llvm/Support/Casting.h>

#include <fmt/format.h>

#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto DefiniteAssignment::check(const Compound* unit) -> std::vector<Error> {
  DefiniteAssignment checker;
  if (unit != nullptr) {
    checker.block(unit);
  }
  return std::move(checker.errors);
}

auto DefiniteAssignment::needsValue(const VarDecl* decl) -> bool {
  if (decl == nullptr || decl->getValue() != nullptr) {
    return false;
  }
  const TypeExpr* type = decl->getType();
  return type == nullptr || (type->getType() != TokenType::PTR_TYPE && type->getName() != "cstr" &&
                             type->getLookupName() != "__buffer");
}

auto DefiniteAssignment::merge(const Flow& a, const Flow& b) -> Flow {
  if (a.unreachable) {
    return b;
  }
  if (b.unreachable) {
    return a;
  }
  Flow both;
  for (const VarDecl* variable : a.assigned) {
    if (b.assigned.contains(variable)) {
      both.assigned.insert(variable);
    }
  }
  return both;
}

auto DefiniteAssignment::callsExit(const Statement* statement) -> bool {
  const auto* expr = llvm::dyn_cast_if_present<ExpressionStatement>(statement);
  const auto* called =
      expr != nullptr ? llvm::dyn_cast_if_present<FuncCall>(expr->getExpression()) : nullptr;
  return called != nullptr && called->getName() == "exit";
}

auto DefiniteAssignment::declare(const std::string& name, const VarDecl* withoutValue) -> void {
  // A name with a value only matters while it hides a variable without one, which is in an outer
  // scope (one declared later in the same or an inner scope replaces or hides it anyway).
  if (scopes.empty() || name.empty() || (withoutValue == nullptr && withoutValueCount == 0)) {
    return;
  }
  const VarDecl*& slot = scopes.back()[name];
  withoutValueCount -= slot != nullptr ? 1U : 0U;
  slot = withoutValue;
  withoutValueCount += slot != nullptr ? 1U : 0U;
}

auto DefiniteAssignment::popScope() -> void {
  for (const auto& [name, variable] : scopes.back()) {
    withoutValueCount -= variable != nullptr ? 1U : 0U;
  }
  scopes.pop_back();
}

auto DefiniteAssignment::find(const std::string& name) const -> std::pair<const VarDecl*, bool> {
  if (withoutValueCount == 0) {
    return {nullptr, false};
  }
  for (size_t depth = scopes.size(); depth > 0; --depth) {
    if (auto found = scopes[depth - 1].find(name); found != scopes[depth - 1].end()) {
      return {found->second, depth - 1 < functionBoundary};
    }
  }
  return {nullptr, false};
}

auto DefiniteAssignment::read(const std::string& name, llvm::SMRange span) -> void {
  auto [variable, outsideFunction] = find(name);
  if (variable == nullptr || flow.unreachable) {
    return;
  }
  if (outsideFunction) {
    // The function may be called before the assignment, wherever it is written.
    errors.push_back(
        {span, fmt::format("Variable '{}' is declared without a value, so function '{}' cannot "
                           "use it: give it a value where it is declared",
                           name, functionName)});
  } else if (!flow.assigned.contains(variable)) {
    errors.push_back({span, fmt::format("Variable '{}' is used before it is given a value", name)});
  }
}

auto DefiniteAssignment::block(const Compound* body) -> void {
  if (body == nullptr) {
    return;
  }
  scopes.emplace_back();
  for (const Statement* child : body->getChildren()) {
    statement(child);
  }
  popScope();
}

auto DefiniteAssignment::assignTarget(const Expression* lhs, TokenType op, const Expression* rhs)
    -> void {
  const auto* target = llvm::dyn_cast_if_present<Literal>(lhs);
  bool const plain =
      op == TokenType::EQUAL && target != nullptr && target->getType() == TokenType::IDENTIFIER;
  // `self.field = value` in a constructor gives the field its value.
  const VarDecl* const field = op == TokenType::EQUAL ? constructorField(lhs) : nullptr;
  // `x += 1`, `x.field = 1` and `x[0] = 1` read x first.
  if (!plain && field == nullptr) {
    expression(lhs);
  }
  expression(rhs);
  if (field != nullptr) {
    flow.assigned.insert(field);
  }
  if (plain) {
    auto [variable, outsideFunction] = find(target->getValue());
    if (variable != nullptr && outsideFunction) {
      read(target->getValue(), target->getSpan()); // reports why a function cannot use it
    } else if (variable != nullptr) {
      flow.assigned.insert(variable);
    }
  }
}

auto DefiniteAssignment::statement(const Statement* node) -> void {
  if (node == nullptr) {
    return;
  }
  if (const auto* decl = llvm::dyn_cast<VarDecl>(node)) {
    expression(decl->getValue());
    auto names = decl->getVarLiterals();
    bool const withoutValue = needsValue(decl) && names.size() == 1U;
    if (withoutValue && decl->isExported()) {
      errors.push_back(
          {decl->getSpan(), fmt::format("Exported variable '{}' needs a value where it is declared",
                                        decl->getIdentifier()->getValue())});
    }
    for (const Literal* name : names) {
      declare(name->getValue(), withoutValue ? decl : nullptr);
    }
  } else if (const auto* assignment = llvm::dyn_cast<Assignment>(node)) {
    if (assignment->assignsSeveral()) {
      // `a, b = b, a`: every value first, then each target in turn.
      expression(assignment->getRightHandSide());
      for (const Expression* target : assignment->getTargets()) {
        assignTarget(target, TokenType::EQUAL, nullptr);
      }
    } else {
      assignTarget(assignment->getLeftHandSide(), assignment->getOperator(),
                   assignment->getRightHandSide());
    }
  } else if (const auto* expr = llvm::dyn_cast<ExpressionStatement>(node)) {
    expression(expr->getExpression());
    if (callsExit(node)) {
      flow.unreachable = true;
    }
  } else if (const auto* branch = llvm::dyn_cast<If>(node)) {
    auto conditions = branch->getConds();
    auto blocks = branch->getBlocks();
    Flow after;
    after.unreachable = true; // no branch has fallen through yet
    bool hasElse = false;
    for (size_t i = 0; i < blocks.size(); ++i) {
      if (i < conditions.size()) {
        hasElse = hasElse || llvm::isa<Else>(conditions[i]);
        expression(conditions[i]);
      }
      // The next condition is only evaluated when this branch was not taken.
      Flow const beforeBranch = flow;
      block(blocks[i]);
      after = merge(after, flow);
      flow = beforeBranch;
    }
    flow = hasElse ? after : merge(after, flow);
  } else if (const auto* loop = llvm::dyn_cast<While>(node)) {
    expression(loop->getCond());
    Flow const beforeBody = flow;
    block(loop->getBlock());
    flow = beforeBody; // the body may not have run
  } else if (const auto* loop = llvm::dyn_cast<ForIn>(node)) {
    expression(loop->getIterable());
    Flow const beforeBody = flow;
    scopes.emplace_back();
    if (loop->getIdentifier() != nullptr) {
      declare(loop->getIdentifier()->getValue());
    }
    statement(loop->getDestructure()); // `for k, v in xs`: `let k, v = item`
    block(loop->getBlock());
    popScope();
    flow = beforeBody;
  } else if (const auto* ret = llvm::dyn_cast<Return>(node)) {
    expression(ret->getValue());
    const auto* nil = llvm::dyn_cast_if_present<Literal>(ret->getValue());
    bool const givesNoObject =
        inFailableConstructor && nil != nullptr && nil->getType() == TokenType::NIL;
    if (inConstructorBody && !givesNoObject) {
      leaveConstructor();
    }
    flow.unreachable = true;
  } else if (const auto* thrown = llvm::dyn_cast<Throw>(node)) {
    expression(thrown->getValue());
    flow.unreachable = true;
  } else if (llvm::isa<Break>(node) || llvm::isa<Continue>(node)) {
    flow.unreachable = true;
  } else if (const auto* deferred = llvm::dyn_cast<Defer>(node)) {
    // Runs when the scope ends: it may use what has a value by now, and what it assigns is
    // of no use to the code after it.
    Flow const before = flow;
    statement(deferred->getStatement());
    flow = before;
  } else if (const auto* nested = llvm::dyn_cast<Compound>(node)) {
    block(nested);
  } else if (const auto* fn = llvm::dyn_cast<FuncDecl>(node)) {
    declare(fn->getName());
    function(fn);
  } else if (const auto* cls = llvm::dyn_cast<Class>(node)) {
    declare(cls->getIdentifier());
    for (const VarDecl* field : cls->getFields()) {
      expression(field->getValue());
      if (field->getIsStatic() && needsValue(field)) {
        errors.push_back(
            {field->getSpan(), fmt::format("Static field '{}' needs a value where it is declared",
                                           field->getIdentifier()->getValue())});
      }
    }
    for (const FuncDecl* method : cls->getMethods()) {
      if (method->getName() == "new" && !method->getIsStatic()) {
        constructor(method, cls);
      } else {
        function(method);
      }
    }
  } else if (const auto* enumeration = llvm::dyn_cast<Enum>(node)) {
    declare(enumeration->getIdentifier());
    for (const FuncDecl* method : enumeration->getMethods()) {
      function(method);
    }
  } else if (const auto* extension = llvm::dyn_cast<Extension>(node)) {
    for (const FuncDecl* method : extension->getMethods()) {
      function(method);
    }
  }
  // Imports, type aliases, traits and extern declarations hold no code.
}

auto DefiniteAssignment::constructorField(const Expression* node) const -> const VarDecl* {
  const auto* dot = llvm::dyn_cast_if_present<DotOp>(node);
  if (dot == nullptr || constructorFields.empty()) {
    return nullptr;
  }
  const auto* receiver = llvm::dyn_cast_if_present<Literal>(dot->getLeft());
  const auto* member = llvm::dyn_cast_if_present<Literal>(dot->getRight());
  if (receiver == nullptr || member == nullptr || receiver->getValue() != "self" ||
      find("self").first != nullptr) {
    return nullptr;
  }
  auto found = constructorFields.find(member->getValue());
  return found != constructorFields.end() ? found->second : nullptr;
}

auto DefiniteAssignment::leaveConstructor() -> void {
  if (flow.unreachable) {
    return;
  }
  for (const auto& [name, field] : constructorFields) {
    if (!flow.assigned.contains(field) && !llvm::is_contained(fieldsLeftUnassigned, field)) {
      fieldsLeftUnassigned.push_back(field);
    }
  }
}

auto DefiniteAssignment::constructor(const FuncDecl* node, const Class* owner) -> void {
  if (node == nullptr || node->getBody() == nullptr) {
    return;
  }
  auto outerFields = std::move(constructorFields);
  auto outerUnassigned = std::move(fieldsLeftUnassigned);
  bool const outerInBody = inConstructorBody;
  bool const outerFailable = inFailableConstructor;
  inFailableConstructor = node->isFailable();
  Flow const outerFlow = std::move(flow);
  size_t const outerBoundary = functionBoundary;
  std::string outerName = std::move(functionName);
  constructorFields.clear();
  fieldsLeftUnassigned.clear();
  for (const VarDecl* field : owner->getFields()) {
    if (!field->getIsStatic() && needsValue(field)) {
      constructorFields[field->getIdentifier()->getValue()] = field;
    }
  }
  inConstructorBody = true;
  flow = Flow{};
  functionBoundary = scopes.size();
  functionName = node->getName();
  scopes.emplace_back();
  for (const Parameter* parameter : node->getParameters()) {
    expression(parameter->defaultVal.get());
    declare(parameter->name);
  }
  block(node->getBody());
  leaveConstructor(); // the end of the body, when it is reached
  popScope();
  // Declaration order, whichever way out was found first.
  for (const VarDecl* field : owner->getFields()) {
    if (llvm::is_contained(fieldsLeftUnassigned, field)) {
      errors.push_back(
          {node->getSpan(),
           fmt::format("Constructor of '{}' does not give field '{}' a value on every path",
                       owner->getIdentifier(), field->getIdentifier()->getValue())});
    }
  }
  constructorFields = std::move(outerFields);
  fieldsLeftUnassigned = std::move(outerUnassigned);
  inConstructorBody = outerInBody;
  inFailableConstructor = outerFailable;
  flow = outerFlow;
  functionBoundary = outerBoundary;
  functionName = std::move(outerName);
}

auto DefiniteAssignment::function(const FuncDecl* node) -> void {
  if (node == nullptr || node->getBody() == nullptr) {
    return;
  }
  // A method or nested function is not the constructor around it.
  auto outerFields = std::move(constructorFields);
  constructorFields.clear();
  bool const outerInBody = inConstructorBody;
  inConstructorBody = false;
  Flow const outerFlow = std::move(flow);
  size_t const outerBoundary = functionBoundary;
  std::string outerName = std::move(functionName);
  flow = Flow{};
  functionBoundary = scopes.size();
  functionName = node->getName();
  scopes.emplace_back();
  for (const Parameter* parameter : node->getParameters()) {
    expression(parameter->defaultVal.get());
    declare(parameter->name);
  }
  block(node->getBody());
  popScope();
  constructorFields = std::move(outerFields);
  inConstructorBody = outerInBody;
  flow = outerFlow;
  functionBoundary = outerBoundary;
  functionName = std::move(outerName);
}

auto DefiniteAssignment::lambda(const LambdaExpr* node) -> void {
  // A lambda captures the locals it uses when it is created: they need their values here. Its
  // body runs whenever it is called, so what it assigns does not count for the code after it.
  Flow const before = flow;
  bool const outerInBody = inConstructorBody;
  inConstructorBody = false; // a `return` in it returns from the lambda
  scopes.emplace_back();
  declare(node->getSelfName()); // the lambda itself (`let f = func() { f() }`)
  for (const Parameter* parameter : node->getParameters()) {
    declare(parameter->name);
  }
  if (node->isExpressionBody()) {
    expression(node->getExpressionBody());
  } else {
    block(node->getBlockBody());
  }
  popScope();
  inConstructorBody = outerInBody;
  flow = before;
}

auto DefiniteAssignment::expressions(NodeList<Expression> nodes) -> void {
  for (const Expression* node : nodes) {
    expression(node);
  }
}

auto DefiniteAssignment::call(const FuncCall* node) -> void {
  read(node->getName(), node->getSpan()); // a function value held in a variable
  expressions(node->getArguments());
}

auto DefiniteAssignment::matchExpression(const MatchExpr* node) -> void {
  expression(node->getScrutinee());
  Flow const beforeArms = flow;
  Flow after;
  after.unreachable = true;
  for (const MatchArm& arm : node->getArms()) {
    flow = beforeArms;
    expression(arm.pattern.valueExpr.get());
    scopes.emplace_back();
    for (const std::string& binding : arm.pattern.bindings) {
      declare(binding);
    }
    expression(arm.body.get());
    popScope();
    after = merge(after, flow);
  }
  flow = node->getArms().empty() ? beforeArms : after;
}

auto DefiniteAssignment::tryExpression(const TryExpr* node) -> void {
  // An error can leave the covered code anywhere: a clause starts from the state before it.
  Flow const beforeOperand = flow;
  expression(node->getOperand());
  Flow after = flow;
  for (const CatchClause& clause : node->getClauses()) {
    flow = beforeOperand;
    scopes.emplace_back();
    if (!clause.name.empty()) {
      declare(clause.name);
    }
    expression(clause.body.get());
    popScope();
    after = merge(after, flow);
  }
  flow = after;
}

auto DefiniteAssignment::expression(const Expression* node) -> void {
  if (node == nullptr) {
    return;
  }
  if (const auto* literal = llvm::dyn_cast<Literal>(node)) {
    if (literal->getType() == TokenType::IDENTIFIER) {
      read(literal->getValue(), literal->getSpan());
    }
  } else if (const auto* interpolation = llvm::dyn_cast<StringInterpolation>(node)) {
    expressions(interpolation->getExprs());
  } else if (const auto* binary = llvm::dyn_cast<BinaryOp>(node)) {
    expression(binary->getLeft());
    expression(binary->getRight());
  } else if (const auto* unary = llvm::dyn_cast<UnaryOp>(node)) {
    expression(unary->getExpression());
  } else if (const auto* dot = llvm::dyn_cast<DotOp>(node)) {
    if (const VarDecl* field = constructorField(node);
        field != nullptr && !flow.unreachable && !flow.assigned.contains(field)) {
      errors.push_back({node->getSpan(),
                        fmt::format("Field '{}' is used before the constructor gives it a value",
                                    field->getIdentifier()->getValue())});
    }
    // The right side names a member: only its arguments are values of this scope.
    expression(dot->getLeft());
    if (const auto* method = llvm::dyn_cast_if_present<FuncCall>(dot->getRight())) {
      expressions(method->getArguments());
      // `self.new(...)`: the other constructor gives every field its value.
      const auto* receiver = llvm::dyn_cast_if_present<Literal>(dot->getLeft());
      if (receiver != nullptr && receiver->getValue() == "self" && method->getName() == "new") {
        for (const auto& [name, field] : constructorFields) {
          flow.assigned.insert(field);
        }
      }
    }
  } else if (const auto* called = llvm::dyn_cast<FuncCall>(node)) {
    call(called);
  } else if (const auto* callExpr = llvm::dyn_cast<CallExpr>(node)) {
    expression(callExpr->getCallee());
    expressions(callExpr->getArguments());
  } else if (const auto* subscript = llvm::dyn_cast<SubscriptOp>(node)) {
    expression(subscript->getLeft());
    for (const Expression* index : subscript->getIndices()) {
      expression(index);
    }
  } else if (const auto* is = llvm::dyn_cast<IsOp>(node)) {
    expression(is->getLeft());
  } else if (const auto* cast = llvm::dyn_cast<CastOp>(node)) {
    expression(cast->getExpression());
  } else if (const auto* list = llvm::dyn_cast<ListLiteral>(node)) {
    expressions(list->getElements());
  } else if (const auto* dict = llvm::dyn_cast<DictLiteral>(node)) {
    expressions(dict->getKeys());
    expressions(dict->getValues());
  } else if (const auto* tuple = llvm::dyn_cast<TupleLiteral>(node)) {
    expressions(tuple->getElements());
  } else if (const auto* match = llvm::dyn_cast<MatchExpr>(node)) {
    matchExpression(match);
  } else if (const auto* tryExpr = llvm::dyn_cast<TryExpr>(node)) {
    tryExpression(tryExpr);
  } else if (const auto* blockExpr = llvm::dyn_cast<BlockExpr>(node)) {
    // A match arm's body: its statements and its value share one scope.
    scopes.emplace_back();
    if (blockExpr->getBody() != nullptr) {
      for (const Statement* child : blockExpr->getBody()->getChildren()) {
        statement(child);
      }
    }
    expression(blockExpr->getTailExpr());
    popScope();
  } else if (const auto* lambdaExpr = llvm::dyn_cast<LambdaExpr>(node)) {
    lambda(lambdaExpr);
  }
  // Type expressions, `else` and `super` name no variable.
}
