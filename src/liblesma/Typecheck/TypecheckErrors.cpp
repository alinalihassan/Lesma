// Typechecker: errors (`throws`, `throw`, `try`, `catch`) and the errors a function lets out.
#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SaveAndRestore.h"

#include "Typechecker.h"
#include "fmt/format.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {

auto Typechecker::errorClassOf(Type* type) -> Type* {
  if (type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr) {
    type = type->getElementType();
  }
  return type != nullptr && type->is(BaseType::TY_CLASS) ? type : nullptr;
}

auto Typechecker::isErrorTraitType(Type* type) -> bool {
  if (type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr) {
    type = type->getElementType();
  }
  return type != nullptr && type->is(BaseType::TY_TRAIT_EXISTENTIAL) &&
         type->getDisplayName() == ERROR_TRAIT_NAME;
}

auto Typechecker::errorTraitForLowering() -> Type* {
  SymbolTable* const table = moduleScope != nullptr ? moduleScope : rootScope.get();
  Type* const trait = table != nullptr ? table->lookupType(std::string{ERROR_TRAIT_NAME}) : nullptr;
  return trait != nullptr && trait->is(BaseType::TY_TRAIT_EXISTENTIAL) ? trait : nullptr;
}

auto Typechecker::errorTraitType(llvm::SMRange span) -> Type* {
  Type* trait = scope->lookupType(std::string{ERROR_TRAIT_NAME});
  if (trait == nullptr || !trait->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    throw TypeCheckError(span, "`{}` is not the standard library's error trait here",
                         ERROR_TRAIT_NAME);
  }
  return trait;
}

auto Typechecker::requireErrorClass(Type* type, llvm::SMRange span) -> Type* {
  Type* cls = errorClassOf(type);
  bool implements = false;
  for (Type* base = cls; base != nullptr && !implements; base = base->getClassSuperclass()) {
    implements = classImplementsTraitType(base, std::string{ERROR_TRAIT_NAME});
  }
  if (!implements) {
    throw TypeCheckError(span,
                         "{} is not an error: an error is an object of a class that implements "
                         "`{}` (`class {} impl {}`)",
                         type != nullptr ? type->toString() : "This", ERROR_TRAIT_NAME,
                         cls != nullptr ? cls->toString() : "MyError", ERROR_TRAIT_NAME);
  }
  return cls;
}

auto Typechecker::declaredThrowsSpec(bool present, const TypeExpr* written, bool infersFromBody)
    -> std::shared_ptr<ThrowsSpec> {
  if (!present) {
    return nullptr;
  }
  auto spec = std::make_shared<ThrowsSpec>();
  if (written == nullptr) {
    if (infersFromBody) {
      spec->inferred = true;
      spec->resolved = false;
    } else {
      spec->open = true;
    }
    return spec;
  }
  // The names are resolved one by one: an error parameter (`throws E`) is no type of its own.
  std::vector<const TypeExpr*> names;
  if (written->getType() == TokenType::UNION_TYPE) {
    for (const TypeExpr* arm : written->getParams()) {
      names.push_back(arm);
    }
  } else {
    names.push_back(written);
  }
  std::vector<Type*> members;
  for (const TypeExpr* name : names) {
    auto parameter = currentErrorParams.find(name->getName());
    members.push_back(parameter != currentErrorParams.end() ? parameter->second
                                                            : resolveType(name));
  }
  for (Type* member : members) {
    if (isErrorTraitType(member)) {
      spec->open = true;
      continue;
    }
    if (member != nullptr && member->is(BaseType::TY_GENERIC)) {
      // `throws E`: whatever the function given for a `func(...) throws E` parameter throws.
      spec->errors.push_back(member);
      continue;
    }
    if (member != nullptr && (member->is(BaseType::TY_VOID) || member->is(BaseType::TY_UNION))) {
      // A type parameter `E` bound to what a function argument throws: nothing, or a union.
      appendErrorsOfType(member, *spec);
      continue;
    }
    Type* cls = errorClassOf(member);
    if (cls == nullptr) {
      throw TypeCheckError(written->getSpan(),
                           "`throws` lists error classes (`throws IoError | ParseError`), and {} "
                           "is not a class",
                           member != nullptr ? member->toString() : "this");
    }
    spec->errors.push_back(cls);
  }
  if (spec->open) {
    spec->errors.clear();
  } else if (spec->errors.empty() && !members.empty()) {
    return nullptr; // `throws E` with E bound to "cannot throw"
  }
  return spec;
}

auto Typechecker::functionThrowsSpec(const FuncDecl* node) -> std::shared_ptr<ThrowsSpec> {
  if (!node->canThrow()) {
    return nullptr;
  }
  // The body tells what a bare `throws` lets out, when the compiler reads it: not for a
  // requirement, and not in the standard library, whose non-generic bodies are skipped
  // whenever its compiled objects are used.
  bool const genericCode = !currentGenericTypes.empty();
  if (node->getThrowsType() == nullptr && node->hasBody() && mainFileIsStdlib() && !genericCode) {
    throw TypeCheckError(node->getThrowsSpan(),
                         "Write the errors `{}` throws (`throws SomeError`): the bodies of the "
                         "standard library's functions are not read when its compiled objects "
                         "are used",
                         node->getName());
  }
  return declaredThrowsSpec(true, node->getThrowsType(), node->hasBody());
}

auto Typechecker::checkDeclaredErrorsAreErrors(const FuncDecl* node, const ThrowsSpec& spec)
    -> void {
  for (Type* error : spec.errors) {
    if (!error->is(BaseType::TY_GENERIC)) {
      (void) requireErrorClass(error, node->getThrowsSpan());
    }
  }
}

auto Typechecker::throwsFitsFunctionType(Type* from, Type* to) -> bool {
  if (!from->canThrow()) {
    return true; // a function that cannot throw fits anywhere
  }
  if (!to->canThrow()) {
    return false;
  }
  const ThrowsSpec& have = *from->getThrowsSpec();
  const ThrowsSpec& want = *to->getThrowsSpec();
  if (want.open || !want.resolved || !have.resolved) {
    return true;
  }
  if (have.open) {
    return false;
  }
  return llvm::all_of(have.errors, [&](Type* error) { return errorFitsSpec(error, want); });
}

auto Typechecker::noteThrowsOfImplementation(Type* implementation, Type* declared,
                                             llvm::SMRange span, std::string what,
                                             bool widensInferred) -> void {
  if (implementation == nullptr || declared == nullptr || !implementation->canThrow()) {
    return;
  }
  if (!declared->canThrow()) {
    throw TypeCheckError(span,
                         "This method cannot be `throws`: {} is not, and its callers do "
                         "not look for an error",
                         what);
  }
  const std::shared_ptr<ThrowsSpec>& wanted = declared->getThrowsSpec();
  if (widensInferred && wanted->inferred) {
    wanted->open = true;
    wanted->errors.clear();
    return;
  }
  implementationThrowsChecks.push_back(
      ImplementationThrowsCheck{.implementation = implementation->getThrowsSpec(),
                                .declared = wanted,
                                .span = span,
                                .what = std::move(what)});
}

auto Typechecker::errorsAsType(const ThrowsSpec* spec) -> Type* {
  // What an error parameter `E` is bound to: `void` for "cannot throw", the class, the union of
  // the classes, or `Error` for any error (also while a list is still being inferred).
  if (spec == nullptr) {
    return types.primitive(BaseType::TY_VOID);
  }
  // A bare `throws` of a function checked by now is known.
  for (const InferredThrows& inferred : inferredThrows) {
    if (inferred.spec.get() == spec && !spec->resolved) {
      ensureThrowsResolved(inferred.spec);
      break;
    }
  }
  if (spec->open || !spec->resolved || spec->errors.empty()) {
    return scope->lookupType(std::string{ERROR_TRAIT_NAME});
  }
  return spec->errors.size() == 1U ? spec->errors.front() : makeUnionType(spec->errors);
}

auto Typechecker::bindErrorParameters(Type* pattern, Type* actual,
                                      std::unordered_map<std::string, Type*>& bindings) -> void {
  if (!pattern->canThrow()) {
    return;
  }
  for (Type* error : pattern->getThrowsSpec()->errors) {
    if (error != nullptr && error->is(BaseType::TY_GENERIC)) {
      if (Type* bound = errorsAsType(actual->getThrowsSpec().get()); bound != nullptr) {
        bindings.insert_or_assign(error->getGenericName(), bound);
      }
    }
  }
}

auto Typechecker::appendErrorsOfType(Type* type, ThrowsSpec& spec) -> void {
  if (type == nullptr || type->is(BaseType::TY_VOID)) {
    return; // cannot throw
  }
  std::vector<Type*> members =
      type->is(BaseType::TY_UNION) ? type->getUnionMembers() : std::vector<Type*>{type};
  for (Type* member : members) {
    if (member != nullptr && member->is(BaseType::TY_GENERIC)) {
      spec.errors.push_back(member);
    } else if (Type* cls = errorClassOf(member); cls != nullptr) {
      spec.errors.push_back(cls);
    } else {
      spec.open = true;
    }
  }
}

auto Typechecker::substituteThrowsSpec(const std::shared_ptr<ThrowsSpec>& spec,
                                       const std::unordered_map<std::string, Type*>& env)
    -> std::shared_ptr<ThrowsSpec> {
  if (spec == nullptr || llvm::none_of(spec->errors, [&](Type* error) {
        return error != nullptr && error->is(BaseType::TY_GENERIC) &&
               env.contains(error->getGenericName());
      })) {
    return spec; // nothing to substitute: the copies keep sharing it
  }
  auto substituted = std::make_shared<ThrowsSpec>();
  substituted->open = spec->open;
  for (Type* error : spec->errors) {
    auto bound = error->is(BaseType::TY_GENERIC) ? env.find(error->getGenericName()) : env.end();
    if (bound == env.end()) {
      substituted->errors.push_back(error);
    } else {
      appendErrorsOfType(bound->second, *substituted);
    }
  }
  if (substituted->open) {
    substituted->errors.clear();
  } else if (substituted->errors.empty()) {
    return nullptr; // every error parameter is "cannot throw"
  }
  return substituted;
}

auto Typechecker::checkedTypeOfArgument(const Expression* argument) -> Type* {
  const Value* symbol = nullptr;
  if (const auto* lambda = llvm::dyn_cast_if_present<LambdaExpr>(argument)) {
    symbol = lambda->getResolvedSymbol();
  } else if (const auto* name = llvm::dyn_cast_if_present<Literal>(argument);
             name != nullptr && name->getType() == TokenType::IDENTIFIER) {
    symbol = name->getResolvedSymbol();
  }
  Type* type = symbol != nullptr ? symbol->getType() : nullptr;
  if (type != nullptr && type->is(BaseType::TY_PTR)) {
    type = type->getElementType();
  }
  return type;
}

auto Typechecker::throwsSpecOfCall(const FuncCall* call, Type* calleeType)
    -> std::shared_ptr<ThrowsSpec> {
  const std::shared_ptr<ThrowsSpec>& declared = calleeType->getThrowsSpec();
  auto isParameter = [](Type* error) {
    return error != nullptr && error->is(BaseType::TY_GENERIC);
  };
  if (declared == nullptr || llvm::none_of(declared->errors, isParameter)) {
    return declared;
  }
  // `throws E`: E is what the functions this call passes for `func(...) throws E` throw.
  std::vector<Field*> const formals = calleeType->getFields();
  std::vector<Expression*> const arguments = call->getArguments();
  size_t const receiver =
      formals.size() > arguments.size() && formals.front()->name == "self" ? 1U : 0U;
  std::unordered_map<std::string, Type*> bound;
  for (size_t i = 0; i < arguments.size() && i + receiver < formals.size(); ++i) {
    Type* formal = formals[i + receiver]->type;
    if (formal == nullptr || !formal->is(BaseType::TY_FUNCTION) || !formal->canThrow()) {
      continue;
    }
    Type* actual = checkedTypeOfArgument(arguments[i]);
    for (Type* error : formal->getThrowsSpec()->errors) {
      if (!isParameter(error)) {
        continue;
      }
      // An argument this cannot see through (a call's result, a field) may throw anything.
      Type* errors = actual != nullptr && actual->is(BaseType::TY_FUNCTION)
                         ? errorsAsType(actual->getThrowsSpec().get())
                         : scope->lookupType(std::string{ERROR_TRAIT_NAME});
      auto [slot, inserted] = bound.try_emplace(error->getGenericName(), errors);
      if (!inserted && errors != nullptr && !errors->is(BaseType::TY_VOID)) {
        slot->second = slot->second == nullptr || slot->second->is(BaseType::TY_VOID)
                           ? errors
                           : makeUnionType({slot->second, errors});
      }
    }
  }
  // Lowering instantiates the callee for these (`map` of a function that cannot throw checks for
  // no error).
  if (!bound.empty()) {
    std::unordered_map<std::string, Type*> env;
    for (const auto& [name, type] : call->getGenericBindingEnv()) {
      env[name] = type;
    }
    for (const auto& [name, type] : bound) {
      env[name] = type;
    }
    call->setGenericBindingEnv(env);
  }
  return substituteThrowsSpec(declared, bound);
}

auto Typechecker::equalityThrowsSpec(Type* type) -> std::shared_ptr<ThrowsSpec> {
  // What `==` on \p type can throw: an object's `==`, or one of its parts' (tuples, enums,
  // unions compare part by part).
  llvm::SmallPtrSet<Type*, 8> seen;
  std::function<std::shared_ptr<ThrowsSpec>(Type*)> find =
      [&](Type* t) -> std::shared_ptr<ThrowsSpec> {
    if (t == nullptr || !seen.insert(t).second) {
      return nullptr;
    }
    if (Type* cls = errorClassOf(t)) {
      std::string const name{*OperatorUtils::getBinaryOperatorName(TokenType::EQUAL_EQUAL)};
      try {
        Value* method =
            resolveMethodWithTraitEnv(types.pointerTo(cls), name, {types.pointerTo(cls)}, {})
                .method;
        return method != nullptr && method->getType() != nullptr
                   ? method->getType()->getThrowsSpec()
                   : nullptr;
      } catch (const TypeCheckError&) {
        return nullptr; // compared by identity
      }
    }
    std::vector<Type*> parts;
    if (t->is(BaseType::TY_UNION)) {
      parts = t->getUnionMembers();
    } else if (t->is(BaseType::TY_TUPLE)) {
      for (Field* field : t->getFields()) {
        parts.push_back(field->type);
      }
    } else if (t->is(BaseType::TY_ENUM)) {
      for (const EnumVariant* variant : t->getEnumVariants()) {
        parts.insert(parts.end(), variant->payloadTypes.begin(), variant->payloadTypes.end());
      }
    }
    for (Type* part : parts) {
      if (auto spec = find(part)) {
        return spec;
      }
    }
    return nullptr;
  };
  return find(type);
}

auto Typechecker::noteImplicitCallMayThrow(const std::shared_ptr<ThrowsSpec>& thrown,
                                           llvm::SMRange span, std::string_view what,
                                           std::string_view example) -> void {
  if (declarationPass || thrown == nullptr) {
    return;
  }
  if (tryDepth == 0U) {
    throw TypeCheckError(span,
                         "{} can throw: write `try` before the expression ({}), or handle it with "
                         "`try?`, `try!` or `catch`",
                         what, example);
  }
  noteThrown(ThrowSite{.error = nullptr, .callee = thrown, .span = span});
}

auto Typechecker::noteOperatorMayThrow(const Expression* expr) -> void {
  const Value* method = expr->getOperatorMethod();
  Type* type = method != nullptr ? method->getType() : nullptr;
  if (const auto* binary = llvm::dyn_cast<BinaryOp>(expr);
      binary != nullptr && method == nullptr && !declarationPass &&
      (binary->getOperator() == TokenType::EQUAL_EQUAL ||
       binary->getOperator() == TokenType::BANG_EQUAL)) {
    // A tuple, an enum or a union compared part by part, through an object's `==`.
    std::shared_ptr<ThrowsSpec> const thrown =
        equalityThrowsSpec(binary->getLeft()->getCheckedType());
    if (thrown != nullptr) {
      noteImplicitCallMayThrow(thrown, expr->getSpan(), "This `==`", "`try a == b`");
      expr->setUsesThrowingOperator(true);
    }
    return;
  }
  if (declarationPass || type == nullptr || !type->is(BaseType::TY_FUNCTION) || !type->canThrow()) {
    return;
  }
  if (tryDepth == 0U) {
    throw TypeCheckError(expr->getSpan(),
                         "This operator can throw: write `try` before the expression to pass the "
                         "error on, or handle it with `try?`, `try!` or `catch`");
  }
  expr->setUsesThrowingOperator(true);
  noteThrown(ThrowSite{.error = nullptr, .callee = type->getThrowsSpec(), .span = expr->getSpan()});
}

auto Typechecker::noteAssignmentMayThrow(const Assignment* node, const Value* method) -> void {
  Type* type = method != nullptr ? method->getType() : nullptr;
  if (declarationPass || type == nullptr || !type->is(BaseType::TY_FUNCTION) || !type->canThrow()) {
    return;
  }
  if (tryDepth == 0U) {
    throw TypeCheckError(node->getSpan(),
                         "This assignment's operator can throw: write `try` before it "
                         "(`try a[i] = v`), or use `try?`, `try!` or a `try { ... } catch`");
  }
  noteThrown(ThrowSite{.error = nullptr, .callee = type->getThrowsSpec(), .span = node->getSpan()});
}

auto Typechecker::classConstructedBy(const FuncCall* call) -> Type* {
  if (Type* monomorph = call->getAllocatedClassMonomorph()) {
    return pointeeOrSelf(monomorph);
  }
  const Value* symbol = call->getResolvedSymbol();
  Type* type = symbol != nullptr && symbol->getCategory() == ValueCategory::TYPE_SYMBOL
                   ? pointeeOrSelf(symbol->getType())
                   : nullptr;
  return type != nullptr && type->is(BaseType::TY_CLASS) ? type : nullptr;
}

auto Typechecker::finishFailableConstruction(const FuncCall* call, ExprResult result)
    -> ExprResult {
  if (call == nullptr) {
    return result;
  }
  if (const Value* callee = call->getResolvedSymbol();
      !declarationPass && callee != nullptr && callee->getName() == "new" &&
      callee->getFunctionDeclaration() != nullptr &&
      callee->getFunctionDeclaration()->isFailable()) {
    throw TypeCheckError(call->getSpan(),
                         "A `new?` may give no object, so it is not delegated to: construct one "
                         "with `{}(...)`, which gives an optional",
                         callee->getMemberDeclaredInClass() != nullptr
                             ? callee->getMemberDeclaredInClass()->getDisplayName()
                             : std::string{"C"});
  }
  Type* cls = classConstructedBy(call);
  const Value* constructor = cls != nullptr ? constructorOfCall(call, cls) : nullptr;
  if (constructor == nullptr || constructor->getFunctionDeclaration() == nullptr ||
      !constructor->getFunctionDeclaration()->isFailable()) {
    return result;
  }
  result.type = optionalResultOf(result.type);
  return result;
}

auto Typechecker::constructorOfCall(const FuncCall* call, Type* classType) -> Value* {
  // The constructor the arguments pick, as lowering will call it.
  std::vector<Type*> argTypes;
  bool known = true;
  for (const Expression* argument : call->getArguments()) {
    argTypes.push_back(argument->getCheckedType());
    known = known && argTypes.back() != nullptr;
  }
  if (known) {
    try {
      if (Value* constructor =
              resolveMethodForLowering(types.pointerTo(classType), "new", argTypes).method;
          constructor != nullptr && constructor->getType() != nullptr) {
        return constructor;
      }
    } catch (const TypeCheckError&) {
      // Not resolvable this way: by the number of arguments below.
    }
  }
  // The constructors of the class taking this many arguments: one that throws makes the call
  // one that can.
  Value* found = nullptr;
  for (Value* constructor : methodsNamed("new", templateOrSelf(classType))) {
    Type* type = constructor->getType();
    if (type == nullptr || !type->is(BaseType::TY_FUNCTION)) {
      continue;
    }
    size_t const parameters = type->getFields().size() - 1U;
    size_t const required =
        static_cast<size_t>(llvm::count_if(
            type->getFields(), [](const Field* field) { return field->defaultValue == nullptr; })) -
        1U;
    size_t const given = call->getArguments().size();
    if ((given >= required && given <= parameters) || type->isVariadic()) {
      if (type->canThrow()) {
        return constructor;
      }
      found = constructor;
    }
  }
  return found;
}

auto Typechecker::constructorTypeOfCall(const FuncCall* call, Type* classType) -> Type* {
  Value* constructor = constructorOfCall(call, classType);
  return constructor != nullptr ? constructor->getType() : nullptr;
}

auto Typechecker::errorFitsSpec(Type* error, const ThrowsSpec& spec) -> bool {
  if (spec.open) {
    return true;
  }
  return llvm::any_of(spec.errors, [&](Type* allowed) { return errorIsA(error, allowed); });
}

auto Typechecker::errorIsA(Type* error, Type* allowed) -> bool {
  for (Type* cls = error; cls != nullptr; cls = cls->getClassSuperclass()) {
    if (cls->isEqual(allowed)) {
      return true;
    }
  }
  return false;
}

auto Typechecker::describeErrors(const ThrowsSpec& spec) -> std::string {
  if (spec.open || spec.errors.empty()) {
    return std::string{ERROR_TRAIT_NAME};
  }
  std::string out;
  for (Type* error : spec.errors) {
    out += (out.empty() ? "" : " | ") + error->toString();
  }
  return out;
}

auto Typechecker::errorsOfSite(const ThrowSite& site, std::vector<Type*>& errors) -> bool {
  if (site.error != nullptr) {
    errors.push_back(site.error);
    return true;
  }
  if (site.callee == nullptr || site.callee->open) {
    return false; // any error
  }
  errors.insert(errors.end(), site.callee->errors.begin(), site.callee->errors.end());
  return true;
}

auto Typechecker::enterThrowScope(ThrowScope::Kind kind, std::shared_ptr<ThrowsSpec> spec,
                                  std::string name) -> size_t {
  throwScopes.push_back(
      ThrowScope{.kind = kind, .spec = std::move(spec), .name = std::move(name), .sites = {}});
  return throwScopes.size() - 1U;
}

auto Typechecker::leaveThrowScope(size_t index) -> std::vector<ThrowSite> {
  std::vector<ThrowSite> sites;
  if (index < throwScopes.size()) {
    sites = std::move(throwScopes[index].sites);
    throwScopes.erase(throwScopes.begin() + static_cast<std::ptrdiff_t>(index), throwScopes.end());
  }
  return sites;
}

auto Typechecker::noteThrown(ThrowSite site) -> void {
  // The declaration pass only collects signatures: bodies are checked in the definition pass.
  if (declarationPass || throwScopes.empty()) {
    return;
  }
  ++throwSitesSeen;
  ThrowScope& target = throwScopes.back();
  if (target.kind == ThrowScope::Kind::FUNCTION) {
    if (target.spec == nullptr) {
      throw TypeCheckError(site.span,
                           "An error can leave `{}` here, and it is not declared `throws`: "
                           "declare it (`func {}(...) throws`), or handle the error with "
                           "`catch`, `try?` or `try!`",
                           target.name, target.name);
    }
    if (!target.spec->inferred) {
      declaredThrowsChecks.push_back(
          DeclaredThrowsCheck{.declared = target.spec, .site = site, .function = target.name});
    }
  }
  target.sites.push_back(std::move(site));
}

auto Typechecker::noteCallMayThrow(const FuncCall* call, Type* calleeType) -> void {
  if (declarationPass || call == nullptr) {
    return;
  }
  if (calleeType == nullptr) {
    if (call->getRequirementCalled() != nullptr) {
      calleeType = call->getRequirementCalled();
    } else if (call->getNarrowedCalleeType() != nullptr) {
      calleeType = call->getNarrowedCalleeType();
    } else if (const Value* callee = call->getResolvedSymbol(); callee != nullptr) {
      calleeType = callee->getType();
    }
  }
  if (calleeType != nullptr && calleeType->is(BaseType::TY_PTR)) {
    calleeType = calleeType->getElementType();
  }
  // `C(...)`: the call is resolved to the class; what throws is the constructor it runs.
  bool const construction = calleeType != nullptr && calleeType->is(BaseType::TY_CLASS);
  if (construction) {
    calleeType = constructorTypeOfCall(call, calleeType);
  }
  // `task.join()` (and a top-level `await task`): what it throws is in the task's type.
  if (Type* receiver = pointeeOrSelf(call->getReceiverType());
      receiver != nullptr && call->getName() == "join" && calleeType != nullptr &&
      calleeType->is(BaseType::TY_FUNCTION) && calleeType->canThrow() &&
      receiver->getDisplayName().starts_with("ThrowingTask<")) {
    calleeType = functionTypeThrowing(errorSpecOfTask(receiver));
  }
  std::shared_ptr<ThrowsSpec> const thrown =
      calleeType != nullptr && calleeType->is(BaseType::TY_FUNCTION)
          ? throwsSpecOfCall(call, calleeType)
          : nullptr;
  bool const throwing = thrown != nullptr;
  call->setCanThrow(throwing);
  // (Not `super.new(...)` / `self.new(...)`, which run on an object someone else made.)
  call->setBuildsObjectThatMayThrow(throwing && construction);
  if (!throwing) {
    return;
  }
  if (tryDepth == 0U) {
    throw TypeCheckError(call->getSpan(),
                         "`{}` can throw: write `try` before the expression to pass the error "
                         "on, or handle it with `try?`, `try!` or `catch`",
                         call->getName());
  }
  noteThrown(ThrowSite{.error = nullptr, .callee = thrown, .span = call->getSpan()});
}

auto Typechecker::visit(const Throw* node) -> void {
  Type* type = evalExpr(node->getValue()).type;
  node->setErrorTrait(errorTraitType(node->getSpan()));
  if (isErrorTraitType(type)) {
    // An error whose class is not known here (the one a `catch` without a type caught).
    noteThrown(ThrowSite{.error = nullptr, .callee = nullptr, .span = node->getSpan()});
    return;
  }
  Type* cls = requireErrorClass(type, node->getValue()->getSpan());
  noteThrown(ThrowSite{.error = cls, .callee = nullptr, .span = node->getSpan()});
}

auto Typechecker::optionalResultOf(Type* type) -> Type* {
  if (type == nullptr || type->is(BaseType::TY_VOID) || isNullableType(type) ||
      type->is(BaseType::TY_GENERIC)) {
    return type;
  }
  // An object in a union is its class, as `T?` written in source is.
  Type* member = errorClassOf(type) != nullptr ? errorClassOf(type) : type;
  return makeUnionType({member, types.primitive(BaseType::TY_NULL)});
}

auto Typechecker::visit(const TryExpr* node) -> ExprResult {
  ExprResult result;
  TryMode const mode = node->getMode();
  bool const handles = mode != TryMode::PROPAGATE;
  node->setErrorTrait(errorTraitType(node->getSpan()));
  unsigned long const sitesBefore = throwSitesSeen;
  size_t const scopesBefore = throwScopes.size();
  llvm::scope_exit const restoreScopes([this, scopesBefore] {
    if (throwScopes.size() > scopesBefore) {
      throwScopes.erase(throwScopes.begin() + static_cast<std::ptrdiff_t>(scopesBefore),
                        throwScopes.end());
    }
  });
  // A `try { ... }` block may assign variables on the way to an error: what was known about
  // them before does not hold in a clause or after it.
  if (mode == TryMode::CATCH) {
    std::vector<Value*> assigned;
    collectAssignedRoots(node, assigned);
    for (Value* root : assigned) {
      invalidateUnionNarrowingForSymbol(root);
    }
  }
  // What the context expects of the whole expression; the covered code of a `try?` gives the
  // value inside the optional.
  Type* const expectedOfTry = node->isValueDiscarded() ? nullptr : currentExpectedType();
  Type* expected = expectedOfTry;
  if (mode == TryMode::OPTIONAL && expected != nullptr) {
    Type* payload = getOptionalPayloadType(expected);
    expected = payload != nullptr ? payload : expected;
  }
  std::vector<ThrowSite> sites;
  {
    size_t const handler =
        handles ? enterThrowScope(ThrowScope::Kind::HANDLER, nullptr, {}) : scopesBefore;
    llvm::SaveAndRestore<unsigned> const covered(
        tryDepth, node->onlyReceivesErrors() ? tryDepth : tryDepth + 1U);
    result = visitExprWithExpectedType(node->getOperand(), expected);
    if (handles) {
      sites = leaveThrowScope(handler);
    }
  }
  if (!declarationPass && throwSitesSeen == sitesBefore && !node->onlyReceivesErrors()) {
    emitWarning(node->getSpan(), "Nothing in this `try` can throw");
  }
  if (node->onlyReceivesErrors() && node->getDeclaredErrors() != nullptr && !declarationPass) {
    // The body of an `async func ... throws E`: whoever awaits its task relies on that list.
    std::shared_ptr<ThrowsSpec> declared =
        declaredThrowsSpec(true, node->getDeclaredErrors(), false);
    for (Type* error : declared->errors) {
      (void) requireErrorClass(error, node->getDeclaredErrors()->getSpan());
    }
    std::string const function =
        currentFunction != nullptr ? currentFunction->getName() : std::string{"this function"};
    for (const ThrowSite& site : sites) {
      declaredThrowsChecks.push_back(
          DeclaredThrowsCheck{.declared = declared, .site = site, .function = function});
    }
  }
  Type* valueType = result.type;
  if (valueType == nullptr) {
    valueType = types.primitive(BaseType::TY_VOID);
  }
  switch (mode) {
  case TryMode::PROPAGATE:
  case TryMode::FORCE:
    node->setResolvedType(valueType);
    return ExprResult::of(valueType);
  case TryMode::OPTIONAL:
    // Without a value to give, `try?` says whether the code finished: a `bool`.
    valueType = valueType->is(BaseType::TY_VOID) ? types.primitive(BaseType::TY_BOOL)
                                                 : optionalResultOf(valueType);
    node->setResolvedType(valueType);
    return ExprResult::of(valueType);
  case TryMode::CATCH:
    break;
  }
  // The covered code's value is the expression's when it finishes; a clause that finishes
  // gives its own. Nothing takes the value of a `try` that is a statement.
  bool const yieldsValue = !node->isValueDiscarded() && !valueType->is(BaseType::TY_VOID) &&
                           expressionFallsThrough(node->getOperand());
  if (yieldsValue && expectedOfTry != nullptr && isAssignableTo(valueType, expectedOfTry)) {
    // `let x: T? = try f() catch e { null }`: every path gives what the context asks for.
    valueType = expectedOfTry;
  }
  for (const CatchClause& clause : node->getClauses()) {
    clause.bodyScope = scope->createChildBlock();
    llvm::SaveAndRestore<SymbolTable*> const inClause(scope, clause.bodyScope);
    Type* bindingType = errorTraitType(clause.span);
    clause.errorTypes.clear();
    if (clause.type != nullptr) {
      Type* written = resolveType(clause.type.get());
      std::vector<Type*> members = written->is(BaseType::TY_UNION) ? written->getUnionMembers()
                                                                   : std::vector<Type*>{written};
      // `Error` among them takes every error.
      if (llvm::none_of(members, [](Type* member) { return isErrorTraitType(member); })) {
        for (Type* member : members) {
          clause.errorTypes.push_back(requireErrorClass(member, clause.type->getSpan()));
        }
        // Several classes: the variable is their union, which `is` tells apart.
        bindingType = members.size() == 1U ? types.pointerTo(clause.errorTypes.front()) : written;
      }
    }
    clause.bindingType = bindingType;
    if (&clause != &node->getClauses().back() && clause.errorTypes.empty()) {
      throw TypeCheckError(clause.span,
                           "This `catch` takes every error, so the ones after it never run");
    }
    clause.binding = nullptr;
    if (!clause.name.empty() && clause.name != "_") {
      auto binding = newStorageSymbol(clause.name, bindingType, ValueDeclarationKind::VARIABLE,
                                      clause.nameSpan);
      clause.binding = binding.get();
      scope->insertSymbol(std::move(binding));
    }
    result = visitExprWithExpectedType(clause.body.get(), yieldsValue ? valueType : nullptr);
    clause.fallsThrough = !clause.endsProgram && expressionFallsThrough(clause.body.get());
    if (!yieldsValue || !clause.fallsThrough) {
      continue;
    }
    Type* clauseType = result.type;
    if (clauseType == nullptr || clauseType->is(BaseType::TY_VOID)) {
      throw TypeCheckError(clause.span,
                           "This `catch` must give a value of type {} (its last expression), or "
                           "leave with `return`, `throw`, `break` or `continue`",
                           callDiagnosticTypeName(valueType));
    }
    if (isLosslesslyAssignableTo(clauseType, valueType)) {
      continue;
    }
    // `try f() catch e { null }`: the expression is a `T?`.
    Type* const widened =
        expectedOfTry == nullptr ? getExtendedType(valueType, clauseType) : nullptr;
    if (widened == nullptr) {
      throw TypeCheckError(clause.body->getSpan(),
                           "This `catch` gives a {}, and the `try` gives a {}",
                           callDiagnosticTypeName(clauseType), callDiagnosticTypeName(valueType));
    }
    valueType = widened;
  }
  if (!declarationPass) {
    std::erase_if(catchChecks, [node](const CatchCheck& check) { return check.node == node; });
    catchChecks.push_back(CatchCheck{.node = node, .sites = std::move(sites)});
  }
  if (!yieldsValue) {
    valueType = types.primitive(BaseType::TY_VOID);
  }
  node->setResolvedType(valueType);
  return ExprResult::of(valueType);
}

auto Typechecker::errorSpecOfTask(Type* task) -> std::shared_ptr<ThrowsSpec> {
  // `ThrowingTask<T, E>`: E is what the async function is declared to throw.
  // `void` for a task whose function cannot throw (`spawn` of one that does not).
  auto spec = std::make_shared<ThrowsSpec>();
  const std::vector<Type*>& args = task->getSpecializationArgs();
  appendErrorsOfType(args.size() == 2U ? args[1] : nullptr, *spec);
  if (args.size() != 2U) {
    spec->open = true;
  }
  if (spec->open) {
    spec->errors.clear();
  } else if (spec->errors.empty()) {
    return nullptr;
  }
  return spec;
}

auto Typechecker::functionTypeThrowing(std::shared_ptr<ThrowsSpec> spec) -> Type* {
  auto type =
      std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::vector<std::unique_ptr<Field>>{});
  type->setReturnType(types.primitive(BaseType::TY_VOID));
  type->setThrowsSpec(std::move(spec));
  return cacheType(std::move(type));
}

auto Typechecker::ensureThrowsResolved(const std::shared_ptr<ThrowsSpec>& spec) -> void {
  if (spec == nullptr || spec->resolved || !spec->inferred) {
    return;
  }
  std::vector<const ThrowsSpec*> visiting;
  (void) resolveInferredNow(spec.get(), visiting);
}

auto Typechecker::resolveInferredNow(ThrowsSpec* spec, std::vector<const ThrowsSpec*>& visiting)
    -> bool {
  if (spec->resolved) {
    return true;
  }
  auto entry = llvm::find_if(inferredThrows,
                             [spec](const InferredThrows& e) { return e.spec.get() == spec; });
  // A body not checked yet, or functions calling each other: the module's end works them out.
  if (entry == inferredThrows.end() || llvm::is_contained(visiting, spec)) {
    return false;
  }
  visiting.push_back(spec);
  ThrowsSpec found;
  for (const ThrowSite& site : entry->sites) {
    if (site.callee != nullptr && site.callee->inferred && !site.callee->resolved &&
        !resolveInferredNow(site.callee.get(), visiting)) {
      visiting.pop_back();
      return false;
    }
    std::vector<Type*> errors;
    if (!errorsOfSite(site, errors)) {
      found.open = true;
      continue;
    }
    for (Type* error : errors) {
      (void) addInferredError(found, error);
    }
  }
  visiting.pop_back();
  spec->open = spec->open || found.open;
  if (spec->open) {
    spec->errors.clear();
  } else {
    for (Type* error : found.errors) {
      (void) addInferredError(*spec, error);
    }
  }
  spec->resolved = true;
  return true;
}

auto Typechecker::lambdaThrowsSpec(const std::vector<ThrowSite>& sites)
    -> std::shared_ptr<ThrowsSpec> {
  if (sites.empty()) {
    return nullptr;
  }
  for (const ThrowSite& site : sites) {
    ensureThrowsResolved(site.callee);
  }
  auto spec = std::make_shared<ThrowsSpec>();
  for (const ThrowSite& site : sites) {
    // A callee whose own errors are still being worked out: any error, for a lambda.
    if (!errorsOfSite(site, spec->errors) || (site.callee != nullptr && !site.callee->resolved)) {
      spec->open = true;
    }
  }
  if (spec->open) {
    spec->errors.clear();
  }
  return spec;
}

auto Typechecker::addInferredError(ThrowsSpec& spec, Type* error) -> bool {
  if (spec.open || llvm::any_of(spec.errors, [&](Type* have) { return errorIsA(error, have); })) {
    return false;
  }
  // A base class in the list covers its subclasses.
  std::erase_if(spec.errors, [&](Type* have) { return errorIsA(have, error); });
  spec.errors.push_back(error);
  return true;
}

auto Typechecker::resolveInferredThrows() -> void {
  // What each function with a bare `throws` lets out: the errors it throws itself and those of
  // the functions it calls under `try`, which may be such functions too (and call it back).
  for (bool changed = true; changed;) {
    changed = false;
    for (InferredThrows& inferred : inferredThrows) {
      ThrowsSpec& spec = *inferred.spec;
      for (const ThrowSite& site : inferred.sites) {
        std::vector<Type*> errors;
        if (!errorsOfSite(site, errors)) {
          changed = changed || !spec.open;
          spec.open = true;
          spec.errors.clear();
          continue;
        }
        for (Type* error : errors) {
          changed = addInferredError(spec, error) || changed;
        }
      }
    }
  }
  for (InferredThrows& inferred : inferredThrows) {
    inferred.spec->resolved = true;
  }
  inferredThrows.clear();
  auto report = [this](llvm::SMRange span, std::string message) {
    // A body checked twice (a match arm) leaves its sites twice.
    std::string key =
        fmt::format("{}:{}", static_cast<const void*>(span.Start.getPointer()), message);
    if (!reportedThrowsErrors.insert(std::move(key)).second) {
      return;
    }
    recoverFromTypeError(TypeCheckError(span, "{}", message));
  };
  for (const DeclaredThrowsCheck& check : declaredThrowsChecks) {
    std::vector<Type*> errors;
    if (!errorsOfSite(check.site, errors)) {
      if (!check.declared->open) {
        report(check.site.span,
               fmt::format("Any error can leave `{}` here, and it is declared `throws {}`: "
                           "catch the others, or declare `throws {}`",
                           check.function, describeErrors(*check.declared), ERROR_TRAIT_NAME));
      }
      continue;
    }
    for (Type* error : errors) {
      if (!errorFitsSpec(error, *check.declared)) {
        report(check.site.span,
               fmt::format("A {} can leave `{}` here, and it is declared `throws {}`: catch it, "
                           "or add it to the declaration",
                           error->toString(), check.function, describeErrors(*check.declared)));
      }
    }
  }
  declaredThrowsChecks.clear();
  for (const ImplementationThrowsCheck& check : implementationThrowsChecks) {
    if (check.declared->open) {
      continue;
    }
    if (check.implementation->open) {
      report(check.span, fmt::format("This method can throw any error, and {} is declared "
                                     "`throws {}`",
                                     check.what, describeErrors(*check.declared)));
      continue;
    }
    for (Type* error : check.implementation->errors) {
      if (!errorFitsSpec(error, *check.declared)) {
        report(check.span,
               fmt::format("This method can throw a {}, and {} is declared "
                           "`throws {}`",
                           error->toString(), check.what, describeErrors(*check.declared)));
      }
    }
  }
  implementationThrowsChecks.clear();
  for (const CatchCheck& check : catchChecks) {
    const std::vector<CatchClause>& clauses = check.node->getClauses();
    if (clauses.empty() || clauses.back().errorTypes.empty()) {
      continue; // the last clause takes every error
    }
    auto caught = [&](Type* error) {
      return llvm::any_of(clauses, [&](const CatchClause& clause) {
        return llvm::any_of(clause.errorTypes, [&](Type* taken) { return errorIsA(error, taken); });
      });
    };
    for (const ThrowSite& site : check.sites) {
      std::vector<Type*> errors;
      if (!errorsOfSite(site, errors)) {
        report(site.span, "Any error can be thrown here, and no `catch` takes them all: add a "
                          "`catch e { ... }` without a type");
        continue;
      }
      for (Type* error : errors) {
        if (!caught(error)) {
          report(site.span,
                 fmt::format("A {} can be thrown here, and no `catch` takes it: add "
                             "`catch e: {} {{ ... }}`, or a `catch e {{ ... }}` for every "
                             "other error",
                             error->toString(), error->toString()));
        }
      }
    }
  }
  catchChecks.clear();
}

} // namespace lesma
