#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "AST/AST.h"
#include "Semantics/Scope.h"
#include "Typecontext.h"
#include "Support/Compiler.h"

// Semantic analysis: name resolution and type checking.
//
// 2026-11-12: removed `using SourceLocation = SourceLoc;`, which hid the real
// MemoLang::SourceLocation behind a different struct, and DiagnosticSink:
// errors now go to the DiagnosticEngine every other stage uses, so they are
// printed with source context, counted, and set the exit code.
//
// 2026-11-12 (later): implemented in sema.cpp. One scope design: the
// MemoLang::Scope from Scope.h (parent pointers + SymbolId). The separate
// sema::Scope class (shared_ptr parents and push()/pop()) and the analyzer's
// own scopes_ stack were removed. Symbols live in a table indexed by SymbolId,
// and every name in the program is resolved to one, so later passes
// (destructive analysis, codegen) can tell shadowed variables apart.
// Functions take const AST references: analysis results are stored on the
// tree through Node::setResolvedType(), which is const.

namespace MemoLang {
class DiagnosticEngine;
class TypeContext;
class Type;

namespace sema {

struct Symbol {
  enum class Kind { Variable, Parameter, Function, Builtin };

  std::string name;
  const Type *type = nullptr;
  Kind kind = Kind::Variable;
  bool isFunction = false;  // kind == Function or Builtin.
  bool isParameter = false; // kind == Parameter.
  bool isLocal = false;     // Declared inside a function.
  bool isConst = false;     // Flagged by source and returns error if not possible
  // `static` inside a function (2026-11-29): one variable shared by every
  // call, initialized the first time its declaration runs. It outlives any
  // call, so its address may leave the function, and it never holds a
  // local's address; as a matrix it is never consumed early.
  bool isStatic = false;
  
  // `&name` appears somewhere: a pointer may read the variable, so
  // destructive analysis never consumes (moves out of) it.
  bool addressTaken = false;
  std::uint32_t scopeDepth = 0; // 0 = module level.
  SourceRange location;         // Where it was declared.
  const FunctionDef *function = nullptr; // For Kind::Function.
};

class SemanticAnalyzer {
public:
  // `types` and `diags` must outlive the analyzer.
  SemanticAnalyzer(TypeContext &types MEMOLANG_LIFETIMEBOUND, DiagnosticEngine &diags MEMOLANG_LIFETIMEBOUND);
  ~SemanticAnalyzer();
  SemanticAnalyzer(const SemanticAnalyzer &) = delete;
  SemanticAnalyzer &operator=(const SemanticAnalyzer &) = delete;

  // Checks a whole file. Returns true if it found no errors.
  bool analyzeModule(const Module &module);
  bool analyzeFunction(const FunctionDef &function);
  bool analyzeStatement(const Statement &stmt);
  // Works out the type of `expr` (also stored as expr.resolvedType()).
  // Returns TypeContext::errorType() after reporting an error.
  const Type *inferExpressionType(const Expr &expr);
  bool analyzeExpression(const Expr &expr);

  // The type a type expression names, e.g. `matrix<float>`.
  const Type *resolveType(const TypeExpr &node);

  // Can a value of type `value` be stored in something of type `target`?
  [[nodiscard]] bool checkAssignment(const Type &target,
                                     const Type &value) const;
  // The result of `lhs op rhs` for arithmetic, or null if invalid.
  [[nodiscard]] const Type *checkArithmetic(BinaryOp op, const Type &lhs,
                                            const Type &rhs);
  // Can `lhs op rhs` be compared (==, <, ...)?
  [[nodiscard]] bool checkComparison(BinaryOp op, const Type &lhs,
                                     const Type &rhs) const;

  // Results for later passes.
  [[nodiscard]] const Symbol &symbol(SymbolId id) const MEMOLANG_LIFETIMEBOUND;
  [[nodiscard]] const std::vector<Symbol> &symbols() const noexcept MEMOLANG_LIFETIMEBOUND {
    return symbols_;
  }
  // The symbol a name refers to, or nullopt if it didn't resolve.
  [[nodiscard]] std::optional<SymbolId> symbolFor(const NameExpr &name) const;
  // The symbol a declaration introduced.
  [[nodiscard]] std::optional<SymbolId>
  declaredSymbol(const DeclareVar &decl) const;
  [[nodiscard]] const std::vector<SymbolId> &
  parameterSymbols(const FunctionDef &function) const MEMOLANG_LIFETIMEBOUND;
  // The loop variable a `for` declares (2026-11-29).
  [[nodiscard]] std::optional<SymbolId> forVariable(const ForStmt &loop) const;
  // The variable `catch e` declares (a str), or nothing for `catch { }`.
  [[nodiscard]] std::optional<SymbolId>
  catchVariable(const TryStmt &stmt) const;
  // True if `expr` calls the built-in range(): range(n), range(a, b) or
  // range(a, b, step). Semantic analysis allows it only as a `for` iterable
  // and on the right of `in` / `not in`, so later passes find it only there.
  [[nodiscard]] bool isRangeCall(const Expr &expr) const;

  // One line per symbol, for --dump-symbols and debugging.
  [[nodiscard]] std::string dumpSymbolTable() const;

private:
  struct FunctionInfo;
  struct FunctionContext;
  class ScopeGuard;

  // Declarations
  SymbolId addSymbol(Symbol symbol);
  bool declare(const std::string &name, SymbolId id, const Node &where);
  [[nodiscard]] std::optional<SymbolId> lookup(std::string_view name) const;
  void declareFunctionSignature(const FunctionDef &function);
  void analyzeFunctionBody(const FunctionDef &function);
  const Type *functionReturnType(const FunctionDef &function,
                                 const Node &useSite);

  // Statements
  void analyzeBody(std::span<const std::unique_ptr<Statement>> body);
  void analyzeDeclareVar(const DeclareVar &decl);
  void analyzeAssign(const AssignStmt &assign);
  void analyzeReturn(const ReturnStmt &ret);
  void analyzeFor(const ForStmt &loop);
  void analyzeCase(const CaseStmt &stmt);
  void analyzeTry(const TryStmt &stmt);
  void checkCondition(const Expr &condition, std::string_view what);
  // The type of something that can be assigned to or have its address taken
  // (a variable or `*pointer`), or errorType() after reporting why not.
  // `action` completes "cannot ...": "assign to", "take the address of".
  const Type *checkLValue(const Expr &target, std::string_view action);
  // If `value` is `&x` with x a local or parameter, x's symbol; else null.
  // The direct form; `q = &x; return q;` goes through the escape checks below.
  [[nodiscard]] const Symbol *addressedLocal(const Expr &value) const MEMOLANG_LIFETIMEBOUND;

  // Indirect escapes (2026-11-29): a local's address leaving its function
  // through a pointer variable, a call, or `*pp = ...`. Each pointer
  // variable records what it is given; returns, stores into globals and
  // statics, arguments to kept parameters and stores through pointers are
  // checked when the function's body is done. See checkEscapes().
  struct PointerSources {
    std::vector<std::uint32_t> locals; // `&x`: x's symbol (not static).
    std::vector<std::uint32_t> vars;   // Pointer variables it was copied from.
    // Calls whose result it is: what they return depends on the callee's
    // summary, known only when every function is done.
    std::vector<const CallExpr *> calls;
    bool unknown = false; // Something not followed (`&global`, `*p`, ...).
  };
  enum class EscapeKind {
    Return,   // `return value;`
    Store,    // Into a global or static local.
    Argument, // To a parameter the callee keeps.
    Through,  // `*pp = value`.
  };
  // What a pointer-valued expression may point to.
  [[nodiscard]] PointerSources pointerSources(const Expr &value) const;
  void recordPointerAssign(std::uint32_t pointer, const Expr &value);
  void recordDerefAssign(const Expr &through, const Expr &value);
  void recordEscapeCheck(const Expr &value, EscapeKind kind,
                         std::string target,
                         const FunctionDef *callee = nullptr,
                         std::size_t param = 0);
  // One round over a finished function: updates its summary (returns true
  // if it changed) and, with `report`, reports the escapes.
  bool checkEscapes(FunctionContext &context, bool report);
  // After every function is analyzed: summaries to a fixed point, then the
  // errors.
  void runEscapeChecks();
  // The arguments of each analyzed call, by the callee's parameter index.
  std::unordered_map<const CallExpr *, std::vector<const Expr *>> callArgs_;
  // Each analyzed function's records, kept until runEscapeChecks().
  std::vector<std::unique_ptr<FunctionContext>> finishedFunctions_;

  // Expressions
  const Type *inferName(const NameExpr &name);
  const Type *inferUnary(const UnaryExpr &unary);
  const Type *inferBinary(const BinaryExpr &binary);
  const Type *combineBinary(const BinaryExpr &binary, const Type *lhs,
                            const Type *rhs);
  const Type *inferMatMul(const BinaryExpr &binary, const Type *lhs,
                          const Type *rhs);
  const Type *inferMatMulDimensions(const MatrixType &mat);
  const Type *inferCall(const CallExpr &call);
  // range(...)'s element type: the common type of its integer arguments.
  const Type *inferRange(const CallExpr &call,
                         const std::vector<const Type *> &argTypes);
  // Infers `expr` where a range() call is allowed (a `for` iterable, the
  // right side of `in`).
  const Type *inferAllowingRange(const Expr &expr);
  const Type *inferCast(const CastExpr &cast);
  const Type *commonNumericType(const Type &lhs, const Type &rhs);

  void error(const Node &where, std::string message);
  void note(SourceRange where, std::string message);

  TypeContext &types_;
  DiagnosticEngine &diagnostics_;
  std::vector<Symbol> symbols_;
  Scope global_;
  std::vector<std::unique_ptr<Scope>> localScopes_; // Innermost last.
  std::unordered_map<const NameExpr *, SymbolId> resolutions_;
  std::unordered_map<const DeclareVar *, SymbolId> declarations_;
  std::unordered_map<const ForStmt *, SymbolId> forVariables_;
  std::unordered_map<const TryStmt *, SymbolId> catchVariables_;
  bool rangeAllowed_ = false; // See inferAllowingRange().
  std::unordered_map<const FunctionDef *, std::unique_ptr<FunctionInfo>>
      functions_;
  std::unique_ptr<FunctionContext> topLevel_; // Code outside any function.
  FunctionContext *current_ = nullptr;        // The function being analyzed.
  std::size_t errorCountAtStart_ = 0;
};

} // namespace sema
} // namespace MemoLang
