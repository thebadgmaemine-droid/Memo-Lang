// ---------------------------------------------------------------------------
// sema.cpp: stage 3 of the compiler pipeline
//
//   source -> Lexer -> Parser -> AST -> [Semantic analysis] -> destructive
//   analysis -> (codegen: not written yet)
//
// Resolves every name to the symbol it refers to and works out the type of
// every expression, reporting what doesn't fit: undeclared names, wrong
// argument types, assigning to a constant, `break` outside a loop, `@` on
// things that aren't matrices, and so on.
//
// How it works:
//   - Pass 1 records every function's signature, so a function can be called
//     before its definition.
//   - Pass 2 walks the file in order. Scopes come from Semantics/Scope.h: one
//     module-level scope, plus a stack for the current function's blocks.
//   - A `def` without `-> type` gets its return type from its `return`
//     statements. If a call needs that type before the function has been
//     analyzed, the function is analyzed then and there.
//   - An expression whose type couldn't be worked out gets the Error type, and
//     nothing reports errors about Error operands, so one mistake gives one
//     error.
//
// Type rules in short: integers convert to any integer or float type;
// `/` on integers gives a float (`//` keeps integers); `a @ b` needs two
// matrices with the same element type; a matrix may be multiplied or divided
// by a number; conditions must be `bool`.
//
// Built-in: copy(x) returns a copy of x. Destructive analysis
// (Analysis/destructive.cpp) treats it as the way to keep a matrix that an
// `@` or a call would otherwise consume.
//
// History: added 2026-11-12 (sema.h had only declarations).
// ---------------------------------------------------------------------------
#include "Semantics/sema.h"

#include <algorithm>
#include <cassert>
#include <functional>
#include <optional>
#include <unordered_set>
#include <sstream>
#include <utility>

#include "AST.h"
#include "Diag/diagengine.h"
#include "Support/Compiler.h"
#include "Types/Typecontext.h"

namespace MemoLang::sema {
namespace {

std::string typeName(const Type *type) {
  return "'" + Detail::displayOrUnknown(type) + "'";
}

std::string_view binaryOpSpelling(BinaryOp op) {
  switch (op) {
  case BinaryOp::Add:
    return "+";
  case BinaryOp::Sub:
    return "-";
  case BinaryOp::Mul:
    return "*";
  case BinaryOp::Div:
    return "/";
  case BinaryOp::FloorDiv:
    return "//";
  case BinaryOp::Mod:
    return "%";
  case BinaryOp::Pow:
    return "**";
  case BinaryOp::MatMul:
    return "@";
  case BinaryOp::Eq:
    return "==";
  case BinaryOp::Ne:
    return "!=";
  case BinaryOp::Lt:
    return "<";
  case BinaryOp::Le:
    return "<=";
  case BinaryOp::Gt:
    return ">";
  case BinaryOp::Ge:
    return ">=";
  case BinaryOp::BitAnd:
    return "&";
  case BinaryOp::BitOr:
    return "|";
  case BinaryOp::BitXor:
    return "^";
  case BinaryOp::Shl:
    return "<<";
  case BinaryOp::Shr:
    return ">>";
  case BinaryOp::And:
    return "and";
  case BinaryOp::Or:
    return "or";
  case BinaryOp::Is:
    return "is";
  case BinaryOp::IsNot:
    return "is not";
  case BinaryOp::In:
    return "in";
  case BinaryOp::NotIn:
    return "not in";
  }
  return "?";
}

std::string_view unaryOpSpelling(UnaryOp op) {
  switch (op) {
  case UnaryOp::AddressOf:
    return "&";
  case UnaryOp::Deref:
    return "*";
  case UnaryOp::PreInc:
  case UnaryOp::PostInc:
    return "++";
  case UnaryOp::PreDec:
  case UnaryOp::PostDec:
    return "--";
  case UnaryOp::Neg:
    return "-";
  case UnaryOp::Inv:
    return "~";
  case UnaryOp::Not:
    return "not";
  }
  return "?";
}

BinaryOp compoundToBinary(AssignOp op) {
  switch (op) {
  case AssignOp::Add:
    return BinaryOp::Add;
  case AssignOp::Sub:
    return BinaryOp::Sub;
  case AssignOp::Mul:
    return BinaryOp::Mul;
  case AssignOp::Div:
    return BinaryOp::Div;
  case AssignOp::Mod:
    return BinaryOp::Mod;
  case AssignOp::Assign:
    break;
  }
  return BinaryOp::Add;
}

// Two optional matrix dimensions agree unless both are known and differ.
bool dimensionsAgree(std::optional<std::int64_t> a,
                     std::optional<std::int64_t> b) {
  return !a || !b || *a == *b;
}
// Written with `if` on purpose (2026-11-29): `return a ? a : b;` was
// miscompiled by MSVC 19.51 in Release builds when inlined into the
// matrixType() call in checkArithmetic: two unknown dimensions came out as a
// "known" garbage value, so `copy(r) - copy(r)` got a type like
// matrix<float, 15, 15>. Found when the run-time shape check rejected it.
std::optional<std::int64_t> mergeDimension(std::optional<std::int64_t> a,
                                           std::optional<std::int64_t> b) {
  if (a)
    return a;
  return b;
}

// An integer constant as sign + magnitude, so every value from -2^63 to
// 2^64 - 1 fits without a 128-bit type.
struct IntegerConstant {
  bool negative = false;
  std::uint64_t magnitude = 0;
};

// The value of an integer literal or a negated one (`-1`), or nullopt for
// anything else.
std::optional<IntegerConstant> integerConstant(const Expr &expr) {
  if (expr.kind() == NodeKind::IntegerLiteral) {
    const auto &literal = static_cast<const IntegerLiteral &>(expr);
    auto bits = static_cast<std::uint64_t>(literal.value());
    // The parser folds -9223372036854775808 into a negative literal.
    if (!literal.isU64() && literal.value() < 0)
      return IntegerConstant{true, 0 - bits};
    return IntegerConstant{false, bits};
  }
  if (expr.kind() == NodeKind::UnaryExpr) {
    const auto &unary = static_cast<const UnaryExpr &>(expr);
    if (unary.op() != UnaryOp::Neg ||
        unary.operand().kind() != NodeKind::IntegerLiteral)
      return std::nullopt;
    auto inner = integerConstant(unary.operand());
    // `-` on a u64 literal is already an error in the parser.
    if (!inner || inner->negative ||
        static_cast<const IntegerLiteral &>(unary.operand()).isU64())
      return std::nullopt;
    return IntegerConstant{inner->magnitude != 0, inner->magnitude};
  }
  return std::nullopt;
}

bool fitsIn(IntegerConstant value, const IntType &type) {
  unsigned bits = type.bits();
  if (!type.isSigned())
    return !value.negative &&
           (bits >= 64 || value.magnitude <= (std::uint64_t{1} << bits) - 1);
  std::uint64_t max = (std::uint64_t{1} << (bits - 1)) - 1;
  return value.negative ? value.magnitude <= max + 1 : value.magnitude <= max;
}

std::string constantSpelling(IntegerConstant value) {
  return (value.negative ? "-" : "") + std::to_string(value.magnitude);
}

// "which can't hold 1000" if `value` is an integer constant that doesn't fit
// the integer type `target`, else nothing. Integers convert by truncating,
// so such a constant would silently become a different number (300 as a u8
// is 44); an explicit cast (`300 as u8`) is how to ask for that.
std::optional<std::string> constantOverflow(const Type &target,
                                            const Expr &value) {
  const auto *intType = dynCast<IntType>(&target);
  if (!intType)
    return std::nullopt;
  auto constant = integerConstant(value);
  if (!constant || fitsIn(*constant, *intType))
    return std::nullopt;
  return "which can't hold " + constantSpelling(*constant);
}

// Missing-return check. True if running `body` can't reach its end: every
// path ends in `return`, or in a `while true` that nothing breaks out of.
// Deliberately simple, like C#/Java's rule: a condition counts as constant
// only when it is the literal `true`, so `while 1 == 1` isn't infinite here.
bool breaksOut(std::span<const std::unique_ptr<Statement>> body);

bool alwaysReturns(std::span<const std::unique_ptr<Statement>> body) {
  for (const auto &stmt : body) {
    switch (stmt->kind()) {
    case NodeKind::ReturnStmt:
    case NodeKind::ThrowStmt:
      return true; // Anything after it is never reached.
    case NodeKind::TryStmt: {
      const auto &tryStmt = static_cast<const TryStmt &>(*stmt);
      if (alwaysReturns(tryStmt.tryBody()) && alwaysReturns(tryStmt.catchBody()))
        return true;
      break;
    }
    case NodeKind::IfStmt: {
      const auto &branch = static_cast<const IfStmt &>(*stmt);
      if (alwaysReturns(branch.thenBody()) && alwaysReturns(branch.elseBody()))
        return true;
      break;
    }
    case NodeKind::WhileStmt: {
      const auto &loop = static_cast<const WhileStmt &>(*stmt);
      const Expr &condition = loop.condition();
      bool forever = condition.kind() == NodeKind::BooleanLiteral &&
                     static_cast<const BooleanLiteral &>(condition).value();
      if (forever && !breaksOut(loop.body()))
        return true; // `while true` without `break` never ends normally.
      break;
    }
    case NodeKind::CaseStmt: {
      // Returns only if there is an `else` and every arm and the `else`
      // return; without `else` an unmatched subject falls through.
      const auto &caseStmt = static_cast<const CaseStmt &>(*stmt);
      bool all = caseStmt.hasElse() && alwaysReturns(caseStmt.elseBody());
      for (const CaseArm &arm : caseStmt.arms())
        all = all && alwaysReturns(arm.body);
      if (all)
        return true;
      break;
    }
    default:
      break; // A `for` may run zero times, so it never counts.
    }
  }
  return false;
}

// True if `body` has a `break` for the loop that owns it: nested loops take
// their own breaks, so they aren't searched.
bool breaksOut(std::span<const std::unique_ptr<Statement>> body) {
  for (const auto &stmt : body) {
    switch (stmt->kind()) {
    case NodeKind::BreakStmt:
      return true;
    case NodeKind::IfStmt: {
      const auto &branch = static_cast<const IfStmt &>(*stmt);
      if (breaksOut(branch.thenBody()) || breaksOut(branch.elseBody()))
        return true;
      break;
    }
    case NodeKind::TryStmt: {
      // A `break` in either block leaves the enclosing loop.
      const auto &tryStmt = static_cast<const TryStmt &>(*stmt);
      if (breaksOut(tryStmt.tryBody()) || breaksOut(tryStmt.catchBody()))
        return true;
      break;
    }
    case NodeKind::CaseStmt: {
      // A `break` in an arm leaves the enclosing loop (a case isn't a loop).
      const auto &caseStmt = static_cast<const CaseStmt &>(*stmt);
      if (breaksOut(caseStmt.elseBody()))
        return true;
      for (const CaseArm &arm : caseStmt.arms())
        if (breaksOut(arm.body))
          return true;
      break;
    }
    default:
      break; // Nested `while` and `for` loops take their own breaks.
    }
  }
  return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Per-function state
// ---------------------------------------------------------------------------
struct SemanticAnalyzer::FunctionInfo {
  enum class State { NotStarted, InProgress, Done };
  SymbolId symbol;
  std::vector<SymbolId> params;
  std::vector<const Type *> paramTypes;
  const Type *returnType = nullptr; // Auto until inferred.
  State state = State::NotStarted;
  // Escape summary (2026-11-29), filled by checkEscapes when the body is
  // done. By parameter index: the function may keep that pointer parameter
  // after it returns (stores it into a global or static, through a pointer
  // that leads outside, or passes it to a parameter that is kept), or may
  // return it. Callers use them: `stash(&x)` is an error if stash keeps p,
  // and `q = id(&x)` makes q hold &x if id returns p.
  std::vector<bool> paramKept;
  std::vector<bool> paramReturned;
};

// The function whose body is being analyzed (function == nullptr for code
// outside any function).
struct SemanticAnalyzer::FunctionContext {
  const FunctionDef *function = nullptr;
  FunctionInfo *info = nullptr;
  const Type *declaredReturn = nullptr; // Auto when inferring.
  const Type *inferredReturn = nullptr; // From the first `return`.
  const ReturnStmt *firstReturn = nullptr;
  int loopDepth = 0;

  // Indirect escapes (checkEscapes). Statements are numbered in source
  // order; "top level" means directly in the function body, not inside an
  // `if`, loop or `case`, so it runs exactly once, in order.
  std::size_t statementIndex = 0;
  // Pointer assignments, by pointer variable, in source order. A pointer
  // parameter starts with a "parameter root" assignment (index 0): the
  // caller's pointer.
  struct PointerAssign {
    std::size_t index;
    bool topLevel;
    PointerSources sources;
    std::optional<std::uint32_t> paramRoot;
  };
  std::unordered_map<std::uint32_t, std::vector<PointerAssign>> pointerAssigns;
  // `*pp = value`: if pp may point to this function's own pointer
  // variables, they may now hold value.
  struct DerefAssign {
    std::optional<std::uint32_t> through; // pp; nothing if not a variable.
    PointerSources sources;
  };
  std::vector<DerefAssign> derefAssigns;
  // `target` describes the global/static (Store) or the kept parameter
  // (Argument); `through` is pp for Through.
  struct EscapeCheck {
    std::size_t index;
    bool topLevel;
    EscapeKind kind;
    PointerSources sources;
    const Expr *value;
    std::string target;
    std::optional<std::uint32_t> through;
    const FunctionDef *callee = nullptr; // Argument: the function called...
    std::size_t param = 0;               // ...and the parameter given to.
  };
  std::vector<EscapeCheck> escapeChecks;
};

// Opens a block scope for its lifetime.
class SemanticAnalyzer::ScopeGuard {
public:
  explicit ScopeGuard(SemanticAnalyzer &analyzer MEMOLANG_LIFETIMEBOUND)
      : analyzer_(analyzer) {
    Scope *parent = analyzer.localScopes_.empty()
                        ? &analyzer.global_
                        : analyzer.localScopes_.back().get();
    analyzer.localScopes_.push_back(std::make_unique<Scope>(parent));
  }
  ~ScopeGuard() { analyzer_.localScopes_.pop_back(); }
  ScopeGuard(const ScopeGuard &) = delete;
  ScopeGuard &operator=(const ScopeGuard &) = delete;

private:
  SemanticAnalyzer &analyzer_;
};

SemanticAnalyzer::SemanticAnalyzer(TypeContext &types, DiagnosticEngine &diags)
    : types_(types), diagnostics_(diags),
      topLevel_(std::make_unique<FunctionContext>()),
      current_(topLevel_.get()) {
  // Built-in functions.
  Symbol copy;
  copy.name = "copy";
  copy.kind = Symbol::Kind::Builtin;
  copy.isFunction = true;
  SymbolId copyId = addSymbol(copy);
  global_.declare("copy", copyId);
  // print(x): writes x and a newline to standard output. x is a str (an
  // f-string too), an integer, a float or a bool, formatted as in f-strings.
  Symbol print;
  print.name = "print";
  print.kind = Symbol::Kind::Builtin;
  print.isFunction = true;
  SymbolId printId = addSymbol(print);
  global_.declare("print", printId);
  // range(n) / range(a, b) / range(a, b, step): only in `for` and `in`.
  Symbol range;
  range.name = "range";
  range.kind = Symbol::Kind::Builtin;
  range.isFunction = true;
  SymbolId rangeId = addSymbol(range);
  global_.declare("range", rangeId);
}

SemanticAnalyzer::~SemanticAnalyzer() = default;

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------
void SemanticAnalyzer::error(const Node &where, std::string message) {
  diagnostics_.error(where.range(), std::move(message));
}

void SemanticAnalyzer::note(SourceRange where, std::string message) {
  diagnostics_.note(where, std::move(message));
}

// ---------------------------------------------------------------------------
// Symbols and scopes
// ---------------------------------------------------------------------------
SymbolId SemanticAnalyzer::addSymbol(Symbol symbol) {
  symbols_.push_back(std::move(symbol));
  return SymbolId{static_cast<std::uint32_t>(symbols_.size() - 1)};
}

bool SemanticAnalyzer::declare(const std::string &name, SymbolId id,
                               const Node &where) {
  Scope &scope = localScopes_.empty() ? global_ : *localScopes_.back();
  if (scope.declare(name, id))
    return true;
  const Symbol &previous = symbols_[scope.lookupLocal(name)->value];
  if (previous.kind == Symbol::Kind::Builtin) {
    error(where, quoteForMessage(name) +
                     " is a built-in function and can't be redefined");
    return false;
  }
  error(where, "redefinition of " + quoteForMessage(name));
  note(previous.location,
       "the previous declaration of " + quoteForMessage(name) + " is here");
  return false;
}

std::optional<SymbolId> SemanticAnalyzer::lookup(std::string_view name) const {
  const Scope &scope = localScopes_.empty() ? global_ : *localScopes_.back();
  return scope.lookup(name);
}

const Symbol &SemanticAnalyzer::symbol(SymbolId id) const {
  assert(id.value < symbols_.size() && "unknown SymbolId");
  return symbols_[id.value];
}

std::optional<SymbolId>
SemanticAnalyzer::symbolFor(const NameExpr &name) const {
  auto it = resolutions_.find(&name);
  if (it == resolutions_.end())
    return std::nullopt;
  return it->second;
}

std::optional<SymbolId>
SemanticAnalyzer::declaredSymbol(const DeclareVar &decl) const {
  auto it = declarations_.find(&decl);
  if (it == declarations_.end())
    return std::nullopt;
  return it->second;
}

const std::vector<SymbolId> &
SemanticAnalyzer::parameterSymbols(const FunctionDef &function) const {
  static const std::vector<SymbolId> none;
  auto it = functions_.find(&function);
  return it == functions_.end() ? none : it->second->params;
}

std::string SemanticAnalyzer::dumpSymbolTable() const {
  std::ostringstream out;
  for (const Symbol &s : symbols_) {
    const char *kind = "variable";
    switch (s.kind) {
    case Symbol::Kind::Variable:
      kind = s.isLocal ? "local" : "global";
      break;
    case Symbol::Kind::Parameter:
      kind = "parameter";
      break;
    case Symbol::Kind::Function:
      kind = "function";
      break;
    case Symbol::Kind::Builtin:
      kind = "built-in";
      break;
    }
    out << s.name << " : "
        << (s.kind == Symbol::Kind::Builtin ? "built-in"
                                            : Detail::displayOrUnknown(s.type))
        << "  (" << kind << ", depth " << s.scopeDepth
        << (s.isConst ? ", const" : "") << ")\n";
  }
  return out.str();
}

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------
const Type *SemanticAnalyzer::resolveType(const TypeExpr &node) {
  const std::string &name = node.name();
  const Type *type = types_.errorType();
  if (name == "matrix") {
    auto dims = node.dims();
    if (node.args().size() != 1) {
      error(node, "'matrix' needs one element type, e.g. matrix<float>");
    } else if (dims.size() != 0 && dims.size() != 2) {
      error(node, "a matrix shape needs two dimensions, rows and columns:");
    } else {
      const TypeExpr &elementNode = *node.args()[0];
      const Type *element = resolveType(elementNode);
      if (!element->isError() && !element->isNumeric()) {
        error(elementNode,
              "matrix elements must be numbers, not " + typeName(element));
      } else if (!element->isError()) {
        std::optional<std::int64_t> rows, cols;
        if (dims.size() == 2) {
          rows = dims[0];
          cols = dims[1];
        }
        type = types_.matrixType(element, rows, cols);
      }
    }
  } else if (name == "ptr") {
    // Only the parser builds this, from `T*`, so it always has one argument.
    const TypeExpr &pointeeNode = *node.args()[0];
    const Type *pointee = resolveType(pointeeNode);
    if (pointee->kind() == Type::Kind::Void)
      error(node, "can't point to 'void'");
    else if (!pointee->isError())
      type = types_.pointerType(pointee);
  } else if (const Type *primitive = types_.primitive(name)) {
    if (!node.args().empty())
      error(node,
            "type " + quoteForMessage(name) + " doesn't take type arguments");
    type = primitive;
  } else {
    error(node, "unknown type " + quoteForMessage(name));
  }

  node.setResolvedType(type);
  return type;
}

bool SemanticAnalyzer::checkAssignment(const Type &target,
                                       const Type &value) const {
  if (&target == &value || target.isError() || value.isError())
    return true;
  if (target.kind() == Type::Kind::Int && value.kind() == Type::Kind::Int)
    return true;
  if (target.kind() == Type::Kind::Float && value.isNumeric())
    return true;
  // `none` goes into any pointer: `int* p = none;`.
  if (target.kind() == Type::Kind::Pointer && value.kind() == Type::Kind::None)
    return true;
  const auto *targetMatrix = dynCast<MatrixType>(&target);
  const auto *valueMatrix = dynCast<MatrixType>(&value);
  if (targetMatrix && valueMatrix)
    return targetMatrix->element() == valueMatrix->element() &&
           dimensionsAgree(targetMatrix->rows(), valueMatrix->rows()) &&
           dimensionsAgree(targetMatrix->cols(), valueMatrix->cols());
  return false;
}

const Type *SemanticAnalyzer::commonNumericType(const Type &lhs,
                                                const Type &rhs) {
  const auto *lf = dynCast<FloatType>(&lhs);
  const auto *rf = dynCast<FloatType>(&rhs);
  if (lf || rf)
    return types_.floatType(
        std::max(lf ? lf->bits() : 0u, rf ? rf->bits() : 0u));
  const auto &li = static_cast<const IntType &>(lhs);
  const auto &ri = static_cast<const IntType &>(rhs);
  if (li.bits() != ri.bits())
    return li.bits() > ri.bits() ? &li : &ri;
  // Same width: unsigned wins, as in C, so `x + 1` and `x > 0` on a u64 stay
  // unsigned (the literal is an int).
  return types_.intType(li.bits(), li.isSigned() && ri.isSigned());
}

const Type *SemanticAnalyzer::checkArithmetic(BinaryOp op, const Type &lhs,
                                              const Type &rhs) {
  if (lhs.isError() || rhs.isError())
    return types_.errorType();
  if (lhs.isNumeric() && rhs.isNumeric()) {
    const Type *common = commonNumericType(lhs, rhs);
    // `/` is true division; `//` keeps integers.
    if (op == BinaryOp::Div && common->kind() == Type::Kind::Int)
      return types_.floatType(64);
    return common;
  }
  if (op == BinaryOp::Add && lhs.kind() == Type::Kind::Str &&
      rhs.kind() == Type::Kind::Str)
    return types_.strType();

  const auto *lm = dynCast<MatrixType>(&lhs);
  const auto *rm = dynCast<MatrixType>(&rhs);
  if (lm && rm && (op == BinaryOp::Add || op == BinaryOp::Sub)) {
    if (lm->element() != rm->element() ||
        !dimensionsAgree(lm->rows(), rm->rows()) ||
        !dimensionsAgree(lm->cols(), rm->cols()))
      return nullptr;
    return types_.matrixType(lm->element(),
                             mergeDimension(lm->rows(), rm->rows()),
                             mergeDimension(lm->cols(), rm->cols()));
  }
  // Scaling: matrix * number, number * matrix, matrix / number.
  if (lm && rhs.isNumeric() && (op == BinaryOp::Mul || op == BinaryOp::Div))
    return lm;
  if (rm && lhs.isNumeric() && op == BinaryOp::Mul)
    return rm;
  return nullptr;
}

bool SemanticAnalyzer::checkComparison(BinaryOp op, const Type &lhs,
                                       const Type &rhs) const {
  if (lhs.isError() || rhs.isError())
    return true;
  // Matrices: only == and !=, for the same element type and shapes that can
  // agree. Equal means the same shape and values (see Runtime::matequal).
  // Comparing doesn't consume either matrix.
  const auto *lm = dynCast<MatrixType>(&lhs);
  const auto *rm = dynCast<MatrixType>(&rhs);
  if (lm || rm)
    return (op == BinaryOp::Eq || op == BinaryOp::Ne) && lm && rm &&
           lm->element() == rm->element() &&
           dimensionsAgree(lm->rows(), rm->rows()) &&
           dimensionsAgree(lm->cols(), rm->cols());
  bool bothNumeric = lhs.isNumeric() && rhs.isNumeric();
  // A pointer compares with `none` (and `none` with `none`).
  auto pointerLike = [](const Type &t) {
    return t.kind() == Type::Kind::Pointer || t.kind() == Type::Kind::None;
  };
  bool nullCheck = pointerLike(lhs) && pointerLike(rhs) &&
                   (lhs.kind() == Type::Kind::None ||
                    rhs.kind() == Type::Kind::None);
  if (op == BinaryOp::Eq || op == BinaryOp::Ne)
    return bothNumeric || &lhs == &rhs || nullCheck;
  return bothNumeric ||
         (lhs.kind() == Type::Kind::Str && rhs.kind() == Type::Kind::Str);
}

// ---------------------------------------------------------------------------
// Module and functions
// ---------------------------------------------------------------------------
bool SemanticAnalyzer::analyzeModule(const Module &module) {
  errorCountAtStart_ = diagnostics_.errorCount();
  // Pass 1: every function's signature, so calls may come before definitions.
  for (const auto &stmt : module.body)
    if (stmt->kind() == NodeKind::FunctionDef)
      declareFunctionSignature(static_cast<const FunctionDef &>(*stmt));
  // Pass 2: everything, in order.
  for (const auto &stmt : module.body)
    analyzeStatement(*stmt);
  // Pass 3: pointer escapes, which need every function's summary.
  runEscapeChecks();
  return diagnostics_.errorCount() == errorCountAtStart_;
}

bool SemanticAnalyzer::analyzeFunction(const FunctionDef &function) {
  std::size_t before = diagnostics_.errorCount();
  declareFunctionSignature(function);
  analyzeFunctionBody(function);
  runEscapeChecks();
  return diagnostics_.errorCount() == before;
}

void SemanticAnalyzer::declareFunctionSignature(const FunctionDef &function) {
  if (functions_.count(&function) != 0)
    return;
  auto info = std::make_unique<FunctionInfo>();
  for (const auto &param : function.params())
    info->paramTypes.push_back(resolveType(*param.type));
  info->returnType = resolveType(function.returnType());

  Symbol symbol;
  symbol.name = function.name();
  symbol.kind = Symbol::Kind::Function;
  symbol.isFunction = true;
  symbol.location = function.range();
  symbol.function = &function;
  symbol.type = types_.functionType(info->paramTypes, info->returnType);
  const Type *type = types_.functionType(info->paramTypes, info->returnType);
  function.setResolvedType(type); // set resolved type of the resolved params to
                                  // handle extern clashes
  if (function.isExtern() && localScopes_.empty()) {
    if (auto prev = global_.lookupLocal(function.name())) {
      const Symbol &p = symbols_[prev->value]; // p is the previous extern
      if (p.function && p.function->isExtern() &&
          p.function->externName() == function.externName() && p.type == type) {
        info->symbol = *prev; // Reuse symbol for the same function, previous
                              // symbol take priority
        functions_.emplace(&function, std::move(info));
        return;
      }
      // Reports different type as normal after
    }
  }
  function.setResolvedType(symbol.type);
  info->symbol = addSymbol(std::move(symbol));
  declare(function.name(), info->symbol, function);
  functions_.emplace(&function, std::move(info));
}

void SemanticAnalyzer::analyzeFunctionBody(const FunctionDef &function) {
  FunctionInfo &info = *functions_.at(&function);
  if (info.state != FunctionInfo::State::NotStarted)
    return;
  info.state = FunctionInfo::State::InProgress;

  // The body sees only module-level names. This may run in the middle of
  // another function (when a call needs this one's inferred return type), so
  // set the caller's scopes and context aside.
  auto callerScopes = std::move(localScopes_);
  localScopes_.clear();
  FunctionContext context;
  context.function = &function;
  context.info = &info;
  context.declaredReturn = info.returnType;
  FunctionContext *caller = current_;
  current_ = &context;
  {
    ScopeGuard scope(*this);
    auto params = function.params();
    for (std::size_t i = 0; i < params.size(); ++i) {
      Symbol param;
      param.name = params[i].name;
      param.type = info.paramTypes[i];
      param.kind = Symbol::Kind::Parameter;
      param.isParameter = true;
      param.isLocal = true;
      param.scopeDepth = 1;
      param.location = params[i].type->range();
      SymbolId id = addSymbol(std::move(param));
      declare(params[i].name, id, *params[i].type);
      info.params.push_back(id);
      // A pointer parameter starts out holding the caller's pointer.
      if (info.paramTypes[i]->kind() == Type::Kind::Pointer)
        context.pointerAssigns[id.value].push_back(
            {0, true, PointerSources{}, id.value});
    }
    if (!function.isExtern())
      analyzeBody(function.body());
  }
  current_ = caller;
  localScopes_ = std::move(callerScopes);
  // Escapes are checked once every function is done (runEscapeChecks).
  finishedFunctions_.push_back(
      std::make_unique<FunctionContext>(std::move(context)));

  if (info.returnType->kind() == Type::Kind::Auto) {
    info.returnType =
        context.inferredReturn ? context.inferredReturn : types_.voidType();
    Symbol &symbol = symbols_[info.symbol.value];
    symbol.type = types_.functionType(info.paramTypes, info.returnType);
    function.setResolvedType(symbol.type);
  }
  // Falling off the end of a function that returns a value would silently
  // return 0 (codegen) or nothing (interpreter).
  if (!function.isExtern() && !info.returnType->isError() &&
      info.returnType->kind() != Type::Kind::Void &&
      !alwaysReturns(function.body()))
    error(function, quoteForMessage(function.name()) +
                        " must return a value of type " +
                        typeName(info.returnType) +
                        " on every path, but can reach its end without one");
  info.state = FunctionInfo::State::Done;
}

const Type *SemanticAnalyzer::functionReturnType(const FunctionDef &function,
                                                 const Node &useSite) {
  FunctionInfo &info = *functions_.at(&function);
  if (info.returnType->kind() != Type::Kind::Auto)
    return info.returnType;

  if (info.state == FunctionInfo::State::NotStarted)
    analyzeFunctionBody(function);
  if (info.returnType->kind() != Type::Kind::Auto)
    return info.returnType;
  error(useSite, "can't infer the return type of " +
                     quoteForMessage(function.name()) +
                     " because it is used inside itself; declare it with "
                     "'-> type'");
  return types_.errorType();
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------
void SemanticAnalyzer::analyzeBody(
    std::span<const std::unique_ptr<Statement>> body) {
  for (const auto &stmt : body)
    analyzeStatement(*stmt);
}

bool SemanticAnalyzer::analyzeStatement(const Statement &stmt) {
  std::size_t before = diagnostics_.errorCount();
  ++current_->statementIndex;
  switch (stmt.kind()) {
  case NodeKind::ExprStmt:
    inferExpressionType(static_cast<const ExprStmt &>(stmt).expr());
    break;
  case NodeKind::DeclareVar:
    analyzeDeclareVar(static_cast<const DeclareVar &>(stmt));
    break;
  case NodeKind::FunctionDef: {
    const auto &function = static_cast<const FunctionDef &>(stmt);
    if (current_->function != nullptr || !localScopes_.empty()) {
      error(function, "nested functions are not supported yet; define " +
                          quoteForMessage(function.name()) +
                          " at the top level");
      break;
    }
    declareFunctionSignature(function);
    analyzeFunctionBody(function);
    break;
  }
  case NodeKind::AssignStmt:
    analyzeAssign(static_cast<const AssignStmt &>(stmt));
    break;
  case NodeKind::ReturnStmt:
    analyzeReturn(static_cast<const ReturnStmt &>(stmt));
    break;
  case NodeKind::IfStmt: {
    const auto &ifStmt = static_cast<const IfStmt &>(stmt);
    checkCondition(ifStmt.condition(), "'if'");
    {
      ScopeGuard scope(*this);
      analyzeBody(ifStmt.thenBody());
    }
    {
      ScopeGuard scope(*this);
      analyzeBody(ifStmt.elseBody());
    }
    break;
  }
  case NodeKind::WhileStmt: {
    const auto &whileStmt = static_cast<const WhileStmt &>(stmt);
    checkCondition(whileStmt.condition(), "'while'");
    ++current_->loopDepth;
    {
      ScopeGuard scope(*this);
      analyzeBody(whileStmt.body());
    }
    --current_->loopDepth;
    break;
  }
  case NodeKind::BreakStmt:
    if (current_->loopDepth == 0)
      error(stmt, "'break' outside a loop");
    break;
  case NodeKind::ForStmt:
    analyzeFor(static_cast<const ForStmt &>(stmt));
    break;
  case NodeKind::CaseStmt:
    analyzeCase(static_cast<const CaseStmt &>(stmt));
    break;
  case NodeKind::ThrowStmt: {
    const Expr &value = static_cast<const ThrowStmt &>(stmt).value();
    const Type *type = inferExpressionType(value);
    if (!type->isError() && type->kind() != Type::Kind::Str)
      error(value, "'throw' needs a str message, found " + typeName(type) +
                       " (e.g. throw f\"bad value {x}\";)");
    break;
  }
  case NodeKind::TryStmt:
    analyzeTry(static_cast<const TryStmt &>(stmt));
    break;
  default:
    break;
  }
  return diagnostics_.errorCount() == before;
}

// for name in range(...) { body }    (2026-11-29)
// The range is evaluated once; `name` is a fresh variable of the range's
// element type in each iteration (assigning to it doesn't change the
// iteration). Only range() can be iterated for now.
void SemanticAnalyzer::analyzeFor(const ForStmt &loop) {
  const Expr &iterable = loop.iterable();
  const Type *element = inferAllowingRange(iterable);
  if (!element->isError() && !isRangeCall(iterable)) {
    error(iterable, "'for' can only iterate over range(...) for now, e.g. "
                    "'for i in range(10)'; found " +
                        typeName(element));
    element = types_.errorType();
  }
  ScopeGuard scope(*this); // Holds the loop variable.
  Symbol variable;
  variable.name = loop.variable();
  variable.type = element;
  variable.kind = Symbol::Kind::Variable;
  variable.isLocal = true;
  variable.scopeDepth = static_cast<std::uint32_t>(localScopes_.size());
  variable.location = loop.range();
  SymbolId id = addSymbol(std::move(variable));
  declare(loop.variable(), id, loop);
  forVariables_[&loop] = id;
  ++current_->loopDepth;
  {
    ScopeGuard body(*this);
    analyzeBody(loop.body());
  }
  --current_->loopDepth;
}

// case subject { 1, 2 { ... } 3 { ... } else { ... } }    (2026-11-29)
// The subject is an integer, bool or str; each arm value is a constant
// (literal) of that type, at most once. The first arm with an equal value
// runs; no fallthrough.
void SemanticAnalyzer::analyzeCase(const CaseStmt &stmt) {
  const Type *subject = inferExpressionType(stmt.subject());
  Type::Kind kind = subject->kind();
  bool validSubject = kind == Type::Kind::Int || kind == Type::Kind::Bool ||
                      kind == Type::Kind::Str;
  if (!subject->isError() && !validSubject)
    error(stmt.subject(), "'case' needs an integer, bool or str subject, "
                          "found " +
                              typeName(subject));
  bool checkValues = !subject->isError() && validSubject;

  // Each value seen so far, as text ("3", "-1", "true", "s:abc").
  std::vector<std::pair<std::string, const Expr *>> seen;
  auto checkValue = [&](const Expr &value) {
    const Type *valueType = inferExpressionType(value);
    if (!checkValues || valueType->isError())
      return;
    std::optional<std::string> key;
    if (kind == Type::Kind::Int) {
      if (auto constant = integerConstant(value)) {
        if (auto overflow = constantOverflow(*subject, value)) {
          error(value, "the case subject has type " + typeName(subject) +
                           ", " + *overflow);
          return;
        }
        key = constantSpelling(*constant);
      }
    } else if (kind == Type::Kind::Bool &&
               value.kind() == NodeKind::BooleanLiteral) {
      key = static_cast<const BooleanLiteral &>(value).value() ? "true"
                                                                : "false";
    } else if (kind == Type::Kind::Str &&
               value.kind() == NodeKind::StringLiteral) {
      key = "s:" + static_cast<const StringLiteral &>(value).value();
    }
    if (!key) {
      error(value, "case values must be constants of the subject's type " +
                       typeName(subject) + ", found " +
                       (valueType->kind() == kind ? std::string("a ") +
                                                        "non-constant " +
                                                        typeName(valueType)
                                                  : typeName(valueType)));
      return;
    }
    for (const auto &[previous, where] : seen)
      if (previous == *key) {
        error(value, "duplicate case value");
        note(where->range(), "the same value is matched here first");
        return;
      }
    seen.emplace_back(*key, &value);
  };

  for (const CaseArm &arm : stmt.arms()) {
    for (const auto &value : arm.values)
      checkValue(*value);
    ScopeGuard scope(*this);
    analyzeBody(arm.body);
  }
  ScopeGuard scope(*this);
  analyzeBody(stmt.elseBody());
}

// try { ... } catch e { ... }    (2026-11-29)
// Each block is its own scope; `e` is a str that exists only in the catch
// block.
void SemanticAnalyzer::analyzeTry(const TryStmt &stmt) {
  {
    ScopeGuard scope(*this);
    analyzeBody(stmt.tryBody());
  }
  ScopeGuard scope(*this); // Holds the catch variable.
  if (!stmt.catchVariable().empty()) {
    Symbol variable;
    variable.name = stmt.catchVariable();
    variable.type = types_.strType();
    variable.kind = Symbol::Kind::Variable;
    variable.isLocal = true;
    variable.scopeDepth = static_cast<std::uint32_t>(localScopes_.size());
    variable.location = stmt.range();
    SymbolId id = addSymbol(std::move(variable));
    declare(stmt.catchVariable(), id, stmt);
    catchVariables_[&stmt] = id;
  }
  ScopeGuard body(*this);
  analyzeBody(stmt.catchBody());
}

std::optional<SymbolId>
SemanticAnalyzer::catchVariable(const TryStmt &stmt) const {
  auto it = catchVariables_.find(&stmt);
  if (it == catchVariables_.end())
    return std::nullopt;
  return it->second;
}

void SemanticAnalyzer::checkCondition(const Expr &condition,
                                      std::string_view what) {
  const Type *type = inferExpressionType(condition);
  if (!type->isError() && type != types_.boolType())
    error(condition, std::string(what) + " condition must be 'bool', found " +
                         typeName(type));
}

void SemanticAnalyzer::analyzeDeclareVar(const DeclareVar &decl) {
  const Type *declared = decl.type() ? resolveType(*decl.type()) : nullptr;
  if (declared && declared->kind() == Type::Kind::Void) {
    error(*decl.type(), "a variable can't have type 'void'");
    declared = types_.errorType();
  }
  const Type *value = decl.init() ? inferExpressionType(*decl.init()) : nullptr;
  if (value && value->kind() == Type::Kind::Void) {
    error(*decl.init(), "this expression has no value (its type is 'void')");
    value = types_.errorType();
  }
  if (declared && value && !checkAssignment(*declared, *value))
    error(*decl.init(), "cannot initialize " + quoteForMessage(decl.name()) +
                            " of type " + typeName(declared) +
                            " with a value of type " + typeName(value));
  else if (declared && value)
    if (auto overflow = constantOverflow(*declared, *decl.init()))
      error(*decl.init(), quoteForMessage(decl.name()) + " has type " +
                              typeName(declared) + ", " + *overflow);

  Symbol symbol;
  symbol.name = decl.name();
  symbol.type = declared ? declared : (value ? value : types_.errorType());
  symbol.kind = Symbol::Kind::Variable;
  symbol.isLocal = !localScopes_.empty();
  symbol.isConst = decl.isConst();
  // A module-level `static` is just a global; inside a function it is one
  // variable for every call.
  symbol.isStatic = decl.isStatic() && symbol.isLocal;
  bool isStatic = symbol.isStatic;
  symbol.scopeDepth = static_cast<std::uint32_t>(localScopes_.size());
  symbol.location = decl.range();
  decl.setResolvedType(symbol.type);
  SymbolId id = addSymbol(std::move(symbol));
  declare(decl.name(), id, decl);
  declarations_[&decl] = id;
  if (!decl.init() || decl.resolvedType()->kind() != Type::Kind::Pointer)
    return;
  if (isStatic) {
    // A static outlives the call, like a global.
    std::string target = "static local " + quoteForMessage(decl.name());
    if (const Symbol *local = addressedLocal(*decl.init()))
      error(*decl.init(), target + " can't hold the address of local " +
                              quoteForMessage(local->name));
    else
      recordEscapeCheck(*decl.init(), EscapeKind::Store, target);
    return;
  }
  recordPointerAssign(id.value, *decl.init());
}

const Type *SemanticAnalyzer::checkLValue(const Expr &target,
                                          std::string_view action) {
  std::string verb(action);
  if (target.kind() == NodeKind::UnaryExpr &&
      static_cast<const UnaryExpr &>(target).op() == UnaryOp::Deref)
    return inferExpressionType(target); // `*p`: inferUnary checks `p`.
  if (target.kind() != NodeKind::NameExpr) {
    inferExpressionType(target); // Still check what's inside.
    error(target, "cannot " + verb +
                      " this expression; it needs a variable or '*pointer'");
    return types_.errorType();
  }
  const auto &name = static_cast<const NameExpr &>(target);
  auto id = lookup(name.name());
  if (!id) {
    error(name, "use of undeclared name " + quoteForMessage(name.name()));
    name.setResolvedType(types_.errorType());
    return types_.errorType();
  }
  resolutions_[&name] = *id;
  const Symbol &symbol = symbols_[id->value];
  name.setResolvedType(symbol.type);
  if (symbol.isFunction) {
    error(name, "cannot " + verb + " function " + quoteForMessage(name.name()));
    return types_.errorType();
  }
  if (symbol.isConst) {
    error(name, "cannot " + verb + " constant " + quoteForMessage(name.name()));
    note(symbol.location,
         quoteForMessage(name.name()) + " is declared 'const' here");
    return types_.errorType();
  }
  return symbol.type;
}

const Symbol *SemanticAnalyzer::addressedLocal(const Expr &value) const {
  if (value.kind() != NodeKind::UnaryExpr)
    return nullptr;
  const auto &unary = static_cast<const UnaryExpr &>(value);
  if (unary.op() != UnaryOp::AddressOf ||
      unary.operand().kind() != NodeKind::NameExpr)
    return nullptr;
  auto id = symbolFor(static_cast<const NameExpr &>(unary.operand()));
  if (!id)
    return nullptr;
  const Symbol &symbol = symbols_[id->value];
  // A static local lives as long as the program: its address is safe.
  return (symbol.isLocal || symbol.isParameter) && !symbol.isStatic ? &symbol
                                                                    : nullptr;
}

void SemanticAnalyzer::analyzeAssign(const AssignStmt &assign) {
  const Type *value = inferExpressionType(assign.value());
  const Expr &target = assign.target();
  const Type *targetType = checkLValue(target, "assign to");
  if (targetType->isError())
    return;
  std::string targetName =
      target.kind() == NodeKind::NameExpr
          ? quoteForMessage(static_cast<const NameExpr &>(target).name())
          : std::string("the dereferenced pointer");
  const Type *result = value;
  if (assign.op() != AssignOp::Assign) {
    BinaryOp op = compoundToBinary(assign.op());
    result = checkArithmetic(op, *targetType, *value);
    if (!result) {
      error(assign,
            "invalid operands to '" + std::string(binaryOpSpelling(op)) +
                "=': " + typeName(targetType) + " and " + typeName(value));
      return;
    }
  }
  if (!checkAssignment(*targetType, *result)) {
    error(assign.value(), "cannot assign a value of type " + typeName(result) +
                              " to " + targetName + " of type " +
                              typeName(targetType));
    return;
  }
  // `x += 1000` on an i8 wraps by design, like any arithmetic; only a plain
  // `x = 1000` stores the constant as written.
  if (assign.op() == AssignOp::Assign)
    if (auto overflow = constantOverflow(*targetType, assign.value())) {
      error(assign.value(), targetName + " has type " + typeName(targetType) +
                                ", " + *overflow);
      return;
    }
  // A global outlives every local, so it can't hold a local's address.
  if (target.kind() == NodeKind::NameExpr) {
    auto id = symbolFor(static_cast<const NameExpr &>(target));
    // A static local outlives the call just like a global.
    bool isStatic = id && symbols_[id->value].isStatic;
    bool global = id && (symbols_[id->value].scopeDepth == 0 || isStatic);
    std::string targetDesc =
        (isStatic ? "static local " : "global ") + targetName;
    if (const Symbol *local = addressedLocal(assign.value()); local && global)
      error(assign.value(), targetDesc + " can't hold the address of local " +
                                quoteForMessage(local->name));
    else if (global && current_->function)
      recordEscapeCheck(assign.value(), EscapeKind::Store, targetDesc); // `g = q`.
    else if (id && assign.op() == AssignOp::Assign &&
             targetType->kind() == Type::Kind::Pointer)
      recordPointerAssign(id->value, assign.value()); // `q = &x`, `q = r`.
  } else if (assign.op() == AssignOp::Assign &&
             targetType->kind() == Type::Kind::Pointer &&
             target.kind() == NodeKind::UnaryExpr) {
    // `*pp = value`: checkEscapes() works out where pp may point.
    recordDerefAssign(static_cast<const UnaryExpr &>(target).operand(),
                      assign.value());
  }
}

// ---------------------------------------------------------------------------
// Indirect escapes
// ---------------------------------------------------------------------------
// What a pointer value may point to:
//   &x            x, if it is a (non-static) local or parameter; the address
//                 of a global or static is "unknown" (safe, but outside).
//   q             whatever pointer variable q may hold (followed later).
//   none          nothing.
//   f(...)        the call: what it returns is worked out from f's summary
//                 once every function is done; anything else f returns is
//                 "unknown".
//   anything else "unknown" (`*pp`, ...).
SemanticAnalyzer::PointerSources
SemanticAnalyzer::pointerSources(const Expr &value) const {
  PointerSources result;
  switch (value.kind()) {
  case NodeKind::NoneLiteral:
    break;
  case NodeKind::UnaryExpr: {
    const auto &unary = static_cast<const UnaryExpr &>(value);
    std::optional<SymbolId> id;
    if (unary.op() == UnaryOp::AddressOf &&
        unary.operand().kind() == NodeKind::NameExpr)
      id = symbolFor(static_cast<const NameExpr &>(unary.operand()));
    const Symbol *symbol = id ? &symbols_[id->value] : nullptr;
    if (symbol && (symbol->isLocal || symbol->isParameter) &&
        !symbol->isStatic)
      result.locals.push_back(id->value);
    else
      result.unknown = true;
    break;
  }
  case NodeKind::NameExpr: {
    auto id = symbolFor(static_cast<const NameExpr &>(value));
    const Symbol *symbol = id ? &symbols_[id->value] : nullptr;
    if (symbol && symbol->type &&
        symbol->type->kind() == Type::Kind::Pointer &&
        (symbol->isLocal || symbol->isParameter) && !symbol->isStatic)
      result.vars.push_back(id->value);
    else
      result.unknown = true; // A global or static pointer.
    break;
  }
  case NodeKind::CallExpr:
    result.unknown = true;
    result.calls.push_back(static_cast<const CallExpr *>(&value));
    break;
  default:
    result.unknown = true;
    break;
  }
  return result;
}

void SemanticAnalyzer::recordPointerAssign(std::uint32_t pointer,
                                           const Expr &value) {
  if (!current_->function)
    return; // Module level: there are no locals to point to.
  current_->pointerAssigns[pointer].push_back(
      {current_->statementIndex, localScopes_.size() == 1,
       pointerSources(value), std::nullopt});
}

void SemanticAnalyzer::recordDerefAssign(const Expr &through,
                                         const Expr &value) {
  if (!current_->function)
    return;
  std::optional<std::uint32_t> pointer;
  if (through.kind() == NodeKind::NameExpr)
    if (auto id = symbolFor(static_cast<const NameExpr &>(through)))
      pointer = id->value;
  PointerSources sources = pointerSources(value);
  current_->derefAssigns.push_back({pointer, sources});
  current_->escapeChecks.push_back({current_->statementIndex,
                                    localScopes_.size() == 1,
                                    EscapeKind::Through, std::move(sources),
                                    &value, {}, pointer});
}

void SemanticAnalyzer::recordEscapeCheck(const Expr &value, EscapeKind kind,
                                         std::string target,
                                         const FunctionDef *callee,
                                         std::size_t param) {
  if (!current_->function)
    return;
  current_->escapeChecks.push_back(
      {current_->statementIndex, localScopes_.size() == 1, kind,
       pointerSources(value), &value, std::move(target), std::nullopt, callee,
       param});
}

// One round over a finished function (see runEscapeChecks):
//   - For a check at the top level of the function, the last top-level
//     assignment before it replaces everything earlier, and nothing after
//     it counts: `q = &x; q = &g; return q;` is fine. Inside an `if` or a
//     loop every assignment counts (a later loop iteration sees it). A
//     copied pointer (`q = r`) counts all of r's assignments.
//   - `*pp = v` stores into whatever pp points to. If that is only this
//     function's own pointer variables, they may now hold v. If pp may lead
//     outside (a parameter, a global, anything not followed), v must not
//     hold a local's address.
//   - A call's result holds what the callee returns of its arguments (its
//     summary's paramReturned).
//   - Pointer parameters are followed too: one that may be returned, or
//     kept (stored outside, passed to a kept parameter), goes into the
//     summary for the callers.
bool SemanticAnalyzer::checkEscapes(FunctionContext &context, bool report) {
  FunctionInfo &info = *context.info;
  std::vector<bool> kept(info.params.size(), false);
  std::vector<bool> returned(info.params.size(), false);

  struct Found {
    std::vector<std::uint32_t> locals; // Addresses of these locals.
    std::vector<std::uint32_t> params; // The caller's pointer in these.
    bool unknown = false;
  };
  struct Visited {
    std::unordered_set<std::uint32_t> vars;
    std::unordered_set<const CallExpr *> calls;
  };
  std::function<void(std::uint32_t, std::optional<std::size_t>, Found &,
                     Visited &)>
      collect;
  // Adds what `sources` may point to.
  std::function<void(const PointerSources &, Found &, Visited &)> add =
      [&](const PointerSources &sources, Found &found, Visited &visited) {
        found.locals.insert(found.locals.end(), sources.locals.begin(),
                            sources.locals.end());
        found.unknown = found.unknown || sources.unknown;
        for (std::uint32_t var : sources.vars)
          collect(var, std::nullopt, found, visited);
        for (const CallExpr *call : sources.calls) {
          if (!visited.calls.insert(call).second)
            continue;
          auto args = callArgs_.find(call);
          if (args == callArgs_.end() ||
              call->callee().kind() != NodeKind::NameExpr)
            continue;
          auto id = symbolFor(static_cast<const NameExpr &>(call->callee()));
          if (!id || !symbols_[id->value].function)
            continue;
          auto callee = functions_.find(symbols_[id->value].function);
          if (callee == functions_.end())
            continue;
          const std::vector<bool> &calleeReturns =
              callee->second->paramReturned;
          for (std::size_t p = 0;
               p < calleeReturns.size() && p < args->second.size(); ++p)
            if (calleeReturns[p] && args->second[p])
              add(pointerSources(*args->second[p]), found, visited);
        }
      };
  // What `pp` may point to, for `*pp = ...`. Memoized; a pointer met again
  // while its own targets are being worked out counts as pointing nowhere.
  std::unordered_map<std::uint32_t, Found> targets;
  std::unordered_set<std::uint32_t> inProgress;
  auto targetsOf = [&](std::uint32_t pointer) -> const Found & {
    if (auto it = targets.find(pointer); it != targets.end())
      return it->second;
    static const Found nothing;
    if (!inProgress.insert(pointer).second)
      return nothing;
    Found found;
    Visited visited;
    collect(pointer, std::nullopt, found, visited);
    inProgress.erase(pointer);
    return targets[pointer] = std::move(found);
  };
  // Everything `pointer` may hold; with `before`, as of a top-level
  // statement with that index.
  collect = [&](std::uint32_t pointer, std::optional<std::size_t> before,
                Found &found, Visited &visited) {
    if (!visited.vars.insert(pointer).second)
      return;
    if (auto it = context.pointerAssigns.find(pointer);
        it != context.pointerAssigns.end()) {
      const auto &assigns = it->second;
      std::size_t from = 0;
      if (before)
        for (std::size_t i = 0; i < assigns.size(); ++i)
          if (assigns[i].topLevel && assigns[i].index < *before)
            from = i;
      for (std::size_t i = from; i < assigns.size(); ++i) {
        if (before && assigns[i].index >= *before)
          continue; // Runs after the check.
        if (assigns[i].paramRoot)
          found.params.push_back(*assigns[i].paramRoot);
        add(assigns[i].sources, found, visited);
      }
    }
    // Stores through pointers that may lead to this variable.
    for (const auto &store : context.derefAssigns) {
      if (!store.through || *store.through == pointer)
        continue;
      const Found &where = targetsOf(*store.through);
      if (std::find(where.locals.begin(), where.locals.end(), pointer) !=
          where.locals.end())
        add(store.sources, found, visited);
    }
  };
  auto paramIndex = [&](std::uint32_t symbol) -> std::optional<std::size_t> {
    for (std::size_t i = 0; i < info.params.size(); ++i)
      if (info.params[i].value == symbol)
        return i;
    return std::nullopt;
  };

  std::string function = quoteForMessage(context.function->name());
  for (const auto &check : context.escapeChecks) {
    if (check.kind == EscapeKind::Through && check.through) {
      // A store through a pointer that stays inside this function only
      // changes this function's pointer variables (followed by collect).
      const Found &where = targetsOf(*check.through);
      if (!where.unknown && where.params.empty())
        continue;
    }
    if (check.kind == EscapeKind::Argument) {
      // Only a parameter the callee keeps.
      auto callee = functions_.find(check.callee);
      if (callee == functions_.end() ||
          check.param >= callee->second->paramKept.size() ||
          !callee->second->paramKept[check.param])
        continue;
    }
    Found found;
    Visited visited;
    PointerSources direct = check.sources;
    direct.vars.clear();
    add(direct, found, visited);
    for (std::uint32_t var : check.sources.vars)
      collect(var, check.topLevel ? std::optional<std::size_t>(check.index)
                                  : std::nullopt,
              found, visited);
    for (std::uint32_t param : found.params)
      if (auto index = paramIndex(param))
        (check.kind == EscapeKind::Return ? returned : kept)[*index] = true;
    if (!report || found.locals.empty())
      continue;

    std::string local = quoteForMessage(symbols_[found.locals.front()].name);
    // "('q' may hold it)" when the value is a variable, not `&x` itself.
    std::string valueName =
        check.value->kind() == NodeKind::NameExpr
            ? quoteForMessage(
                  static_cast<const NameExpr &>(*check.value).name())
            : std::string();
    std::string via;
    if (!valueName.empty())
      via = " (" + valueName + " may hold it)";
    else if (check.value->kind() != NodeKind::UnaryExpr)
      via = " (this value may hold it)";
    switch (check.kind) {
    case EscapeKind::Return:
      if (!valueName.empty())
        error(*check.value, "returning " + valueName +
                                ", which may hold the address of local " +
                                local + ", from " + function);
      else
        error(*check.value, "returning a pointer that may hold the address "
                            "of local " + local + " from " + function);
      break;
    case EscapeKind::Store:
      error(*check.value, check.target + // "global 'g'" / "static local 's'"
                              " can't hold the address of local " + local +
                              via);
      break;
    case EscapeKind::Argument:
      error(*check.value, check.target + ", so it can't be given the "
                                         "address of local " + local + via);
      break;
    case EscapeKind::Through: {
      std::string pp =
          check.through ? quoteForMessage(symbols_[*check.through].name)
                        : std::string("this pointer");
      error(*check.value, "storing the address of local " + local +
                              " through " + pp +
                              ", which may point outside " + function + via);
      break;
    }
    }
  }
  bool changed = kept != info.paramKept || returned != info.paramReturned;
  info.paramKept = std::move(kept);
  info.paramReturned = std::move(returned);
  return changed;
}

// Summaries depend on each other (a function keeps a parameter if it passes
// it to a kept parameter; a call returns what the callee's summary says), so
// they are worked out in rounds until nothing changes, which also covers
// recursion. Summaries only ever grow, so this ends. Then one more round
// reports the escapes.
void SemanticAnalyzer::runEscapeChecks() {
  constexpr int kMaxRounds = 64;
  for (int round = 0; round < kMaxRounds; ++round) {
    bool changed = false;
    for (auto &context : finishedFunctions_)
      changed = checkEscapes(*context, /*report=*/false) || changed;
    if (!changed)
      break;
  }
  for (auto &context : finishedFunctions_)
    checkEscapes(*context, /*report=*/true);
  finishedFunctions_.clear();
}

void SemanticAnalyzer::analyzeReturn(const ReturnStmt &ret) {
  const Type *value = ret.value() ? inferExpressionType(*ret.value()) : nullptr;
  FunctionContext &context = *current_;
  if (context.function == nullptr) {
    error(ret, "'return' outside a function");
    return;
  }
  std::string function = quoteForMessage(context.function->name());
  const Type *declared = context.declaredReturn;
  // The local's storage ends when the function returns.
  if (ret.value()) {
    if (const Symbol *local = addressedLocal(*ret.value()))
      error(*ret.value(), "returning the address of local " +
                              quoteForMessage(local->name) + " from " +
                              function);
    else
      recordEscapeCheck(*ret.value(), EscapeKind::Return, {}); // checkEscapes()
  }
  if (declared->kind() == Type::Kind::Auto) {
    const Type *type = value ? value : types_.voidType();
    if (!context.inferredReturn) {
      context.inferredReturn = type;
      context.firstReturn = &ret;
      return;
    }
    if (type == context.inferredReturn || type->isError() ||
        context.inferredReturn->isError())
      return;
    // Numbers widen to a type that holds both (u8 and int give int, int and
    // float give float), whichever `return` comes first. Other types must
    // convert to the first one, and `return;` and `return x;` don't mix.
    bool bothHaveValues = type->kind() != Type::Kind::Void &&
                          context.inferredReturn->kind() != Type::Kind::Void;
    if (bothHaveValues && type->isNumeric() &&
        context.inferredReturn->isNumeric()) {
      context.inferredReturn =
          commonNumericType(*context.inferredReturn, *type);
      return;
    }
    if (bothHaveValues && checkAssignment(*context.inferredReturn, *type))
      return;
    error(ret, "inconsistent return types in " + function + ": " +
                   typeName(context.inferredReturn) + " and " + typeName(type));
    note(context.firstReturn->range(),
         "the first 'return' gives " + typeName(context.inferredReturn));
    return;
  }
  if (declared->kind() == Type::Kind::Void) {
    if (value)
      error(*ret.value(),
            function + " returns 'void', so its 'return' can't have a value");
    return;
  }
  if (!value) {
    error(ret, function + " must return a value of type " + typeName(declared));
    return;
  }
  if (!checkAssignment(*declared, *value)) {
    error(*ret.value(), function + " returns " + typeName(declared) +
                            ", but this value is " + typeName(value));
    return;
  }
  // Integers convert by truncating, so a constant that doesn't fit would
  // come back as a different number (300 as a u8 is 44).
  if (const auto *target = dynCast<IntType>(declared))
    if (auto constant = integerConstant(*ret.value());
        constant && !fitsIn(*constant, *target))
      error(*ret.value(), function + " returns " + typeName(declared) +
                              ", which can't hold " +
                              constantSpelling(*constant));
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------
bool SemanticAnalyzer::analyzeExpression(const Expr &expr) {
  return !inferExpressionType(expr)->isError();
}

const Type *SemanticAnalyzer::inferExpressionType(const Expr &expr) {
  const Type *type = types_.errorType();
  switch (expr.kind()) {
  case NodeKind::NameExpr:
    type = inferName(static_cast<const NameExpr &>(expr));
    break;
  case NodeKind::IntegerLiteral:
    if (static_cast<const IntegerLiteral &>(expr).isByte())
      type = types_.byteType();
    else if (static_cast<const IntegerLiteral &>(expr).isU64())
      type = types_.intType(64, /*isSigned=*/false);
    else
      type = types_.intType();
    break;
  case NodeKind::FloatLiteral:
    type = types_.floatType(
        static_cast<const FloatLiteral &>(expr).isF32() ? 32 : 64);
    break;
  case NodeKind::StringLiteral:
    type = types_.strType();
    break;
  case NodeKind::InterpolatedString:
    // Each `{value}` becomes text: integers, floats, bools and strings can.
    // A matrix would need a whole table; print matrix_sum(copy(m)) instead.
    // Only floats take a format spec, `.N` or `.Nf` (N decimals, up to 20).
    for (const StringPart &part :
         static_cast<const InterpolatedString &>(expr).parts()) {
      if (!part.value)
        continue;
      const Type *valueType = inferExpressionType(*part.value);
      if (valueType->isError())
        continue;
      Type::Kind kind = valueType->kind();
      if (kind != Type::Kind::Int && kind != Type::Kind::Float &&
          kind != Type::Kind::Bool && kind != Type::Kind::Str) {
        error(*part.value, "can't put a value of type " + typeName(valueType) +
                               " in an interpolated string");
        continue;
      }
      if (!part.spec.empty() &&
          (kind != Type::Kind::Float || !floatPrecision(part.spec)))
        error(*part.value,
              "unsupported format spec " + quoteForMessage(":" + part.spec) +
                  (kind == Type::Kind::Float
                       ? "; use ':.N' or ':.Nf' for N decimals (up to 20)"
                       : "; only float values take a format spec"));
    }
    type = types_.strType();
    break;
  case NodeKind::BooleanLiteral:
    type = types_.boolType();
    break;
  case NodeKind::NoneLiteral:
    type = types_.noneType();
    break;
  case NodeKind::UnaryExpr:
    type = inferUnary(static_cast<const UnaryExpr &>(expr));
    break;
  case NodeKind::BinaryExpr:
    type = inferBinary(static_cast<const BinaryExpr &>(expr));
    break;
  case NodeKind::CallExpr:
    type = inferCall(static_cast<const CallExpr &>(expr));
    break;
  case NodeKind::CastExpr:
    type = inferCast(static_cast<const CastExpr &>(expr));
    break;
  case NodeKind::SizeOfExpr: {
    const TypeExpr &target = static_cast<const SizeOfExpr &>(expr).target();
    const Type *measured = resolveType(target);
    if (measured->isError())
      break; // resolveType reported it.
    if (!sizeOfType(measured)) {
      error(target, "can't take the size of " + typeName(measured) +
                        "; it has no storage");
      break;
    }
    type = types_.intType();
    break;
  }
  default:
    break;
  }
  expr.setResolvedType(type);
  return type;
}

const Type *SemanticAnalyzer::inferName(const NameExpr &name) {
  auto id = lookup(name.name());
  if (!id) {
    error(name, "use of undeclared name " + quoteForMessage(name.name()));
    return types_.errorType();
  }
  resolutions_[&name] = *id;
  const Symbol &symbol = symbols_[id->value];
  if (symbol.kind == Symbol::Kind::Builtin) {
    error(name, quoteForMessage(name.name()) + " is a built-in function");
    return types_.errorType();
  }
  if (symbol.kind == Symbol::Kind::Function) {
    error(name, "function " + quoteForMessage(name.name()) +
                    " can't be used as a value");
    return types_.errorType();
  }
  return symbol.type;
}

const Type *SemanticAnalyzer::inferUnary(const UnaryExpr &unary) {
  // `&x` checks its operand as an assignment target, not as a value.
  if (unary.op() == UnaryOp::AddressOf) {
    const Type *target = checkLValue(unary.operand(), "take the address of");
    if (target->isError())
      return target;
    // Destructive analysis must not consume a variable a pointer may see.
    if (unary.operand().kind() == NodeKind::NameExpr)
      if (auto id = symbolFor(static_cast<const NameExpr &>(unary.operand())))
        symbols_[id->value].addressTaken = true;
    return types_.pointerType(target);
  }

  const Type *operand = inferExpressionType(unary.operand());
  if (operand->isError())
    return operand; // Already reported; don't cascade.
  switch (unary.op()) {
  case UnaryOp::AddressOf:
    break; // Handled above.
  case UnaryOp::Deref:
    if (operand->isOpAsterisk())
      return static_cast<const PointerType *>(operand)->pointee();
    error(unary, "can't dereference a value of type " + typeName(operand) +
                     "; it isn't a pointer");
    return types_.errorType();
  case UnaryOp::Neg:
    if (operand->isNumeric() || operand->kind() == Type::Kind::Matrix)
      return operand;
    break;
  case UnaryOp::Inv:
    if (operand->kind() == Type::Kind::Int)
      return operand;
    break;
  case UnaryOp::Not:
    if (operand == types_.boolType())
      return operand;
    break;
  case UnaryOp::PreInc:
  case UnaryOp::PostInc:
  case UnaryOp::PreDec:
  case UnaryOp::PostDec: {
    if (!operand->isNumeric())
      break;
    std::string op(unaryOpSpelling(unary.op()));
    // `(*p)++` changes what p points to; inferUnary already checked `p`.
    if (unary.operand().kind() == NodeKind::UnaryExpr &&
        static_cast<const UnaryExpr &>(unary.operand()).op() == UnaryOp::Deref)
      return operand;
    if (unary.operand().kind() != NodeKind::NameExpr) {
      error(unary, "'" + op + "' needs a variable or '*pointer'");
      return types_.errorType();
    }
    const auto &name = static_cast<const NameExpr &>(unary.operand());
    if (auto id = symbolFor(name); id && symbols_[id->value].isConst) {
      error(unary, "cannot modify constant " + quoteForMessage(name.name()));
      note(symbols_[id->value].location,
           quoteForMessage(name.name()) + " is declared 'const' here");
      return types_.errorType();
    }
    return operand;
  }
  }
  error(unary, "invalid operand to '" +
                   std::string(unaryOpSpelling(unary.op())) +
                   "': " + typeName(operand));
  return types_.errorType();
}

const Type *SemanticAnalyzer::inferBinary(const BinaryExpr &binary) {
  // `a + b + c + ...` nests to the left, as deep as the chain is long. Walk
  // down that left spine with a loop and combine on the way back up, so a
  // 10000-term chain doesn't need 10000 nested calls (it overflowed the stack).
  // Everything else nests at most Parser::kMaxNestingDepth deep.
  std::vector<const BinaryExpr *> spine{&binary};
  while (spine.back()->lhs().kind() == NodeKind::BinaryExpr)
    spine.push_back(static_cast<const BinaryExpr *>(&spine.back()->lhs()));
  const Type *lhs = inferExpressionType(spine.back()->lhs());
  for (auto it = spine.rbegin(); it != spine.rend(); ++it) {
    BinaryOp op = (*it)->op();
    const Type *rhs = op == BinaryOp::In || op == BinaryOp::NotIn
                          ? inferAllowingRange((*it)->rhs())
                          : inferExpressionType((*it)->rhs());
    lhs = combineBinary(**it, lhs, rhs);
    (*it)->setResolvedType(lhs);
  }
  return lhs;
}

const Type *SemanticAnalyzer::combineBinary(const BinaryExpr &binary,
                                            const Type *lhs, const Type *rhs) {
  if (lhs->isError() || rhs->isError())
    return types_.errorType();
  BinaryOp op = binary.op();
  std::string spelling(binaryOpSpelling(op));

  switch (op) {
  case BinaryOp::MatMul:
    return inferMatMul(binary, lhs, rhs);
  case BinaryOp::Add:
  case BinaryOp::Sub:
  case BinaryOp::Mul:
  case BinaryOp::Div:
  case BinaryOp::FloorDiv:
  case BinaryOp::Mod:
  case BinaryOp::Pow:
    if (const Type *result = checkArithmetic(op, *lhs, *rhs))
      return result;
    if (op == BinaryOp::Mul && lhs->kind() == Type::Kind::Matrix &&
        rhs->kind() == Type::Kind::Matrix)
      error(binary, "'*' isn't defined for two matrices; use '@' for matrix "
                    "multiplication");
    else
      error(binary, "invalid operands to '" + spelling + "': " + typeName(lhs) +
                        " and " + typeName(rhs));
    return types_.errorType();
  case BinaryOp::Eq:
  case BinaryOp::Ne:
  case BinaryOp::Lt:
  case BinaryOp::Le:
  case BinaryOp::Gt:
  case BinaryOp::Ge:
    if (checkComparison(op, *lhs, *rhs))
      return types_.boolType();
    error(binary, "cannot compare " + typeName(lhs) + " and " + typeName(rhs) +
                      " with '" + spelling + "'");
    return types_.errorType();
  case BinaryOp::And:
  case BinaryOp::Or:
    if (lhs == types_.boolType() && rhs == types_.boolType())
      return types_.boolType();
    error(binary, "'" + spelling + "' needs 'bool' operands, found " +
                      typeName(lhs) + " and " + typeName(rhs));
    return types_.errorType();
  case BinaryOp::BitAnd:
  case BinaryOp::BitOr:
  case BinaryOp::BitXor:
  case BinaryOp::Shl:
  case BinaryOp::Shr:
    if (lhs->kind() == Type::Kind::Int && rhs->kind() == Type::Kind::Int)
      return commonNumericType(*lhs, *rhs);
    error(binary, "'" + spelling + "' needs integer operands, found " +
                      typeName(lhs) + " and " + typeName(rhs));
    return types_.errorType();
  case BinaryOp::Is:
  case BinaryOp::IsNot: {
    // Identity: do two pointers point to the same variable? `p is none` is
    // the null check. Values compare with `==`.
    auto pointerLike = [](const Type *t) {
      return t->kind() == Type::Kind::Pointer || t->kind() == Type::Kind::None;
    };
    if (pointerLike(lhs) && pointerLike(rhs) &&
        (lhs == rhs || lhs->kind() == Type::Kind::None ||
         rhs->kind() == Type::Kind::None))
      return types_.boolType();
    error(binary, "'" + spelling + "' compares pointers (and none), found " +
                      typeName(lhs) + " and " + typeName(rhs) +
                      "; use '==' to compare values");
    return types_.errorType();
  }
  case BinaryOp::In:
  case BinaryOp::NotIn:
    // `x in range(a, b, step)`: is x one of the values the range produces?
    if (!isRangeCall(binary.rhs())) {
      error(binary.rhs(), "'" + spelling + "' needs a range on its right, "
                          "e.g. 'x in range(1, 10)'; found " +
                              typeName(rhs));
      return types_.errorType();
    }
    if (lhs->kind() != Type::Kind::Int ||
        (static_cast<const IntType *>(lhs)->bits() == 64 &&
         !static_cast<const IntType *>(lhs)->isSigned())) {
      error(binary.lhs(), "'" + spelling + "' tests an integer against a "
                          "range, found " +
                              typeName(lhs));
      return types_.errorType();
    }
    return types_.boolType();
  }
  return types_.errorType();
}

const Type *SemanticAnalyzer::inferMatMul(const BinaryExpr &binary,
                                          const Type *lhs, const Type *rhs) {
  const auto *lm = dynCast<MatrixType>(lhs);
  const auto *rm = dynCast<MatrixType>(rhs);
  if (!lm || !rm) {
    error(binary, "'@' needs two matrices, found " + typeName(lhs) + " and " +
                      typeName(rhs));
    return types_.errorType();
  }
  if (lm->element() != rm->element()) {
    error(binary, "can't multiply matrices with different element types: " +
                      typeName(lhs) + " @ " + typeName(rhs));
    return types_.errorType();
  }
  if (!dimensionsAgree(lm->cols(), rm->rows())) {
    error(binary, "matrix shapes don't match for '@': " + typeName(lhs) +
                      " has " + std::to_string(*lm->cols()) + " columns but " +
                      typeName(rhs) + " has " + std::to_string(*rm->rows()) +
                      " rows");
    return types_.errorType();
  }
  return types_.matrixType(lm->element(), lm->rows(), rm->cols());
}

const Type *SemanticAnalyzer::inferCall(const CallExpr &call) {
  // Only this call may be a range(); its arguments may not.
  bool rangeHere = std::exchange(rangeAllowed_, false);
  // Arguments are always checked, so mistakes inside them are reported.
  std::vector<const Type *> argTypes;
  for (const auto &arg : call.args())
    argTypes.push_back(inferExpressionType(*arg));
  if (!call.typeArgs().empty())
    error(call, "type arguments are not supported yet");

  const Expr &callee = call.callee();
  if (callee.kind() != NodeKind::NameExpr) {
    error(callee, "only named functions can be called");
    return types_.errorType();
  }
  const auto &name = static_cast<const NameExpr &>(callee);
  std::string quotedName = quoteForMessage(name.name());
  auto id = lookup(name.name());
  if (!id) {
    error(name, "call to undeclared function " + quotedName);
    name.setResolvedType(types_.errorType());
    return types_.errorType();
  }
  resolutions_[&name] = *id;
  const Symbol &symbol = symbols_[id->value];

  if (symbol.kind == Symbol::Kind::Builtin && symbol.name == "range") {
    if (!rangeHere) {
      error(call, "range() can only be used in 'for x in range(...)' or "
                  "'x in range(...)'");
      return types_.errorType();
    }
    return inferRange(call, argTypes);
  }
  if (symbol.kind == Symbol::Kind::Builtin && symbol.name == "print") {
    if (argTypes.size() != 1 || !call.paramNames().empty()) {
      error(call, "print() takes exactly one argument");
      return types_.voidType();
    }
    const Type *type = argTypes[0];
    if (!type->isError() && type->kind() != Type::Kind::Int &&
        type->kind() != Type::Kind::Float &&
        type->kind() != Type::Kind::Bool && type->kind() != Type::Kind::Str)
      error(*call.args()[0],
            "print() takes a str, integer, float or bool, not " +
                typeName(type) +
                (type->kind() == Type::Kind::Matrix
                     ? "; print matrix_sum(copy(m)) or a value from it"
                     : ""));
    return types_.voidType();
  }
  if (symbol.kind == Symbol::Kind::Builtin) { // copy(x)
    if (argTypes.size() != 1 || !call.paramNames().empty()) {
      error(call, "copy() takes exactly one argument");
      return types_.errorType();
    }
    return argTypes[0];
  }
  if (!symbol.isFunction) {
    error(name, quotedName + " is not a function; its type is " +
                    typeName(symbol.type));
    return types_.errorType();
  }
  name.setResolvedType(symbol.type);

  const FunctionDef &function = *symbol.function;
  const FunctionInfo &info = *functions_.at(&function);
  auto params = function.params();
  auto args = call.args();
  auto names = call.paramNames();

  // Match arguments to parameters: positional first, then by name.
  std::vector<int> argForParam(params.size(), -1);
  bool tooMany = false;
  for (std::size_t i = 0; i < args.size(); ++i) {
    std::size_t index = i;
    if (!names.empty() && !names[i].empty()) {
      auto it = std::find_if(
          params.begin(), params.end(),
          [&](const FunctionDef::Param &p) { return p.name == names[i]; });
      if (it == params.end()) {
        error(*args[i], quotedName + " has no parameter named " +
                            quoteForMessage(names[i]));
        continue;
      }
      index = static_cast<std::size_t>(it - params.begin());
    } else if (index >= params.size()) {
      if (!tooMany)
        error(*args[i], "too many arguments to " + quotedName + ": it takes " +
                            std::to_string(params.size()));
      tooMany = true;
      continue;
    }
    if (argForParam[index] != -1) {
      error(*args[i], "parameter " + quoteForMessage(params[index].name) +
                          " of " + quotedName + " is given twice");
      continue;
    }
    argForParam[index] = static_cast<int>(i);
  }
  for (std::size_t p = 0; p < params.size(); ++p) {
    if (argForParam[p] == -1) {
      error(call, "missing argument for parameter " +
                      quoteForMessage(params[p].name) + " of " + quotedName);
      continue;
    }
    const Expr &arg = *args[static_cast<std::size_t>(argForParam[p])];
    const Type *argType = argTypes[static_cast<std::size_t>(argForParam[p])];
    if (!checkAssignment(*info.paramTypes[p], *argType))
      error(arg, "argument for " + quoteForMessage(params[p].name) + " of " +
                     quotedName + " must be " + typeName(info.paramTypes[p]) +
                     ", found " + typeName(argType));
    // Like declarations and returns: f(300) for a u8 parameter would pass 44.
    else if (auto overflow = constantOverflow(*info.paramTypes[p], arg))
      error(arg, "argument for " + quoteForMessage(params[p].name) + " of " +
                     quotedName + " has type " + typeName(info.paramTypes[p]) +
                     ", " + *overflow);
  }
  // For the escape checks: the arguments by parameter, and a check for each
  // pointer given to a parameter (it matters if the callee keeps it, which
  // is known once every function is done).
  std::vector<const Expr *> byParam(params.size(), nullptr);
  for (std::size_t p = 0; p < params.size(); ++p) {
    if (argForParam[p] == -1)
      continue;
    byParam[p] = args[static_cast<std::size_t>(argForParam[p])].get();
    if (!function.isExtern() &&
        info.paramTypes[p]->kind() == Type::Kind::Pointer)
      recordEscapeCheck(*byParam[p], EscapeKind::Argument,
                        quotedName + " keeps its parameter " +
                            quoteForMessage(params[p].name) +
                            " after it returns",
                        &function, p);
  }
  callArgs_[&call] = std::move(byParam);
  return functionReturnType(function, call);
}

const Type *SemanticAnalyzer::inferAllowingRange(const Expr &expr) {
  rangeAllowed_ = true;
  const Type *type = inferExpressionType(expr); // inferCall clears the flag.
  rangeAllowed_ = false;
  return type;
}

// range(n) is 0, 1, ..., n-1; range(a, b) is a, ..., b-1; range(a, b, step)
// counts by `step`, down when it is negative (as in Python). Integer
// arguments only, and not u64: the loop and `in` work in 64-bit signed
// arithmetic. A step of 0 is an error (at run time if it isn't a constant).
const Type *SemanticAnalyzer::inferRange(
    const CallExpr &call, const std::vector<const Type *> &argTypes) {
  if (argTypes.empty() || argTypes.size() > 3 || !call.paramNames().empty()) {
    error(call, "range() takes 1 to 3 positional arguments: range(n), "
                "range(a, b) or range(a, b, step)");
    return types_.errorType();
  }
  const Type *element = nullptr;
  for (std::size_t i = 0; i < argTypes.size(); ++i) {
    const Type *arg = argTypes[i];
    if (arg->isError())
      return types_.errorType();
    const auto *intType = dynCast<IntType>(arg);
    if (!intType || (intType->bits() == 64 && !intType->isSigned())) {
      error(*call.args()[i], "range() needs integer arguments (not u64), "
                             "found " +
                                 typeName(arg));
      return types_.errorType();
    }
    element = element ? commonNumericType(*element, *arg) : arg;
  }
  if (argTypes.size() == 3)
    if (auto step = integerConstant(*call.args()[2]);
        step && step->magnitude == 0) {
      error(*call.args()[2], "range() step can't be 0");
      return types_.errorType();
    }
  return element;
}

bool SemanticAnalyzer::isRangeCall(const Expr &expr) const {
  if (expr.kind() != NodeKind::CallExpr)
    return false;
  const Expr &callee = static_cast<const CallExpr &>(expr).callee();
  if (callee.kind() != NodeKind::NameExpr)
    return false;
  auto id = symbolFor(static_cast<const NameExpr &>(callee));
  return id && symbols_[id->value].kind == Symbol::Kind::Builtin &&
         symbols_[id->value].name == "range";
}

std::optional<SymbolId>
SemanticAnalyzer::forVariable(const ForStmt &loop) const {
  auto it = forVariables_.find(&loop);
  if (it == forVariables_.end())
    return std::nullopt;
  return it->second;
}

const Type *SemanticAnalyzer::inferCast(const CastExpr &cast) {
  const Type *value = inferExpressionType(cast.value());
  const Type *target = resolveType(cast.target());
  if (value->isError() || target->isError() || value == target)
    return target;
  bool valueScalar = value->isNumeric() || value == types_.boolType();
  bool targetScalar = target->isNumeric() || target == types_.boolType();
  if (!(valueScalar && targetScalar))
    error(cast, "cannot cast " + typeName(value) + " to " + typeName(target));
  return target;
}

} // namespace MemoLang::sema
