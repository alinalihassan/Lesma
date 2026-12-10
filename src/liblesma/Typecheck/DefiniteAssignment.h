#pragma once

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/Support/SMLoc.h>

#include "liblesma/AST/AST.h"

namespace lesma {

/**
 * Definite assignment: a variable may be declared without a value (`var label: str`) and given
 * one later, and reading it on a path where that has not happened yet is an error, as in Swift,
 * Kotlin and Rust. Nothing ever sees the zero the variable's storage starts as (a null `str`).
 *
 * A walk over the checked AST that carries the set of such variables known to be assigned:
 * - `if` and `match` keep what every branch that falls through assigned;
 * - a loop body may not run, so what it assigns is not assigned after the loop;
 * - a lambda sees what was assigned where it is written (it copies the locals it uses);
 * - a named function or method may be called from anywhere, so it may not use such a variable
 *   of the code around it at all; nor may the variable be exported.
 *
 * Fields follow the same rule inside a constructor: every field declared without a value must be
 * assigned (`self.name = ...`) on every path through `new`, before it is read, unless the
 * constructor hands over to another one (`self.new(...)`). A static field has no constructor, so
 * it needs its value where it is declared. Raw pointers (`*T`, `cstr`) are the exception
 * throughout: they start as the null pointer.
 *
 * Names are resolved here by scope (a block, a function, a match arm), which is all the walk
 * needs: any declaration of a name hides an outer one.
 */
class DefiniteAssignment {
public:
  struct Error {
    llvm::SMRange span;
    std::string message;
  };

  /** Check a unit's top-level code and every function in it. */
  [[nodiscard]] static auto check(const Compound* unit) -> std::vector<Error>;

private:
  /// What is known at a point of the program.
  struct Flow {
    /// Variables declared without a value that have one on every path to here.
    std::unordered_set<const VarDecl*> assigned;
    /// After `return`, `break`, `continue` or `exit(...)`: nothing runs, so nothing is wrong.
    bool unreachable = false;
  };
  /// A scope's names: a variable declared without a value, or null for any other declaration.
  using Scope = std::unordered_map<std::string, const VarDecl*>;

  std::vector<Scope> scopes;
  /// How many entries of \c scopes are variables without a value: while there are none, nothing
  /// is recorded or looked up (most code has none).
  size_t withoutValueCount = 0;
  /// scopes[0 .. functionBoundary) belong to code around the named function being checked.
  size_t functionBoundary = 0;
  std::string functionName;
  /// In a constructor: the class's own fields declared without a value, by name.
  std::unordered_map<std::string, const VarDecl*> constructorFields;
  /// Those of them some path through the constructor leaves without a value.
  std::vector<const VarDecl*> fieldsLeftUnassigned;
  /// Whether a `return` here leaves the constructor (not a lambda written in it).
  bool inConstructorBody = false;
  /** The constructor being walked is a `func new?`: `return null` gives no object. */
  bool inFailableConstructor = false;
  Flow flow;
  std::vector<Error> errors;

  /** Whether \p decl is checked: it has no value, and is not a raw pointer (`*T`, `cstr`),
   *  which starts as the null pointer: C's own "no value", and there is no other way to
   *  write one. The stdlib's `__buffer<T>` is exempt too: a field of one starts null (the dict
   *  allocates its hash index only once it needs one). */
  [[nodiscard]] static auto needsValue(const VarDecl* decl) -> bool;
  /** What both of two paths guarantee. */
  [[nodiscard]] static auto merge(const Flow& a, const Flow& b) -> Flow;
  /** Whether \p statement ends the program: a call of the prelude's `exit`. */
  [[nodiscard]] static auto callsExit(const Statement* statement) -> bool;

  auto declare(const std::string& name, const VarDecl* withoutValue = nullptr) -> void;
  /** Leaves the innermost scope. */
  auto popScope() -> void;
  /** The variable \p name names when it was declared without a value (innermost scope first),
   *  and whether that is outside the function being checked. */
  [[nodiscard]] auto find(const std::string& name) const -> std::pair<const VarDecl*, bool>;
  auto read(const std::string& name, llvm::SMRange span) -> void;

  auto block(const Compound* body) -> void;
  auto statement(const Statement* node) -> void;
  /** `lhs op rhs` (a null \p rhs was evaluated already): reads, then what the target assigns. */
  auto assignTarget(const Expression* lhs, TokenType op, const Expression* rhs) -> void;
  auto expression(const Expression* node) -> void;
  auto expressions(NodeList<Expression> nodes) -> void;
  auto call(const FuncCall* node) -> void;
  auto matchExpression(const MatchExpr* node) -> void;
  auto tryExpression(const TryExpr* node) -> void;
  /** A function, method or lambda body, with its parameters declared. */
  auto function(const FuncDecl* node) -> void;
  /** `new` of \p owner: as function(), and every field must have its value when it returns. */
  auto constructor(const FuncDecl* node, const Class* owner) -> void;
  /** The field of the class being constructed that `self.<name>` names, when it was declared
   *  without a value; null otherwise (and outside a constructor). */
  [[nodiscard]] auto constructorField(const Expression* node) const -> const VarDecl*;
  /** A way out of the constructor: note the fields that have no value yet. */
  auto leaveConstructor() -> void;
  auto lambda(const LambdaExpr* node) -> void;
};

} // namespace lesma
