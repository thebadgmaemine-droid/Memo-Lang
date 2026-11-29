#ifndef AST_H_
#define AST_H_

#include <cassert>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Source/SourceLocation.h"
#include "Support/Compiler.h"
#include "Typecontext.h"

//  Private data members are named [name]_
//  Nodes are move-only. Use clone() for deep copies.
//  * Preconditions use assert().
//
// Changes made 2026-10-14/15 for the new parser (everything else is the
// original design):
//  - New nodes: NameExpr, AssignStmt, ReturnStmt, IfStmt, WhileStmt,
//    BreakStmt, and struct Module (one parsed file). Each one has a visit()
//    in Visitor.
//  - New operators: BinaryOp::MatMul (`@`), UnaryOp::Not, AssignOp::Mod (`%=`).
//  - Fixed: FunctionDef::name_ was `static`, so every function shared one name.
//  - Fixed: the closing comment named the namespace `Memolang`.
//  - Assert-only loop variables are [[maybe_unused]]; Release builds remove
//    assert() and warned about unused variables.

namespace MemoLang {

// Forward declarations
class Type; // Semantic type

class Visitor;
class TypeExpr;
class NameExpr;
class IntegerLiteral;
class FloatLiteral;
class StringLiteral;
class InterpolatedString;
class BooleanLiteral;
class NoneLiteral;
class UnaryExpr;
class BinaryExpr;
class CallExpr;
class CastExpr;
class SizeOfExpr;
class ExprStmt;
class DeclareVar;
class FunctionDef;
class AssignStmt;
class ReturnStmt;
class IfStmt;
class WhileStmt;
class BreakStmt;
class ForStmt;
class CaseStmt;
class ThrowStmt;
class TryStmt;

// ---------------------------------------------------------------------------
// Enums
// ---------------------------------------------------------------------------
// TODO (not implemented yet): LambdaExpr. (Macros are expanded before
// parsing, by Macro/MacroExpander, so they need no node.)
enum class NodeKind {
  // Expressions
  NameExpr,
  IntegerLiteral,
  FloatLiteral,
  StringLiteral,
  InterpolatedString,
  BooleanLiteral,
  NoneLiteral, // Expressions stay between FirstExpr and LastExpr.
  UnaryExpr,
  BinaryExpr,
  CallExpr,
  SizeOfExpr,
  CastExpr,
  FirstExpr = NameExpr,
  LastExpr = CastExpr,

  // Statements
  ExprStmt,
  DeclareVar,
  FunctionDef,
  AssignStmt,
  ReturnStmt,
  IfStmt,
  WhileStmt,
  BreakStmt,
  ForStmt,
  CaseStmt,
  ThrowStmt,
  TryStmt,
  FirstStmt = ExprStmt,
  LastStmt = TryStmt,

  // Type expressions
  TypeExpr,
};

enum class BinaryOp {
  Add,
  Sub,
  Mul,
  Div,
  FloorDiv,
  Mod,
  Pow,
  MatMul, // `a @ b`: the operation destructive reads are designed around.
  Eq,
  Ne,
  Lt,
  Le,
  Gt,
  Ge,
  BitAnd,
  BitOr,
  BitXor,
  Shl,
  Shr,
  And,
  Or,
  Is,
  IsNot,
  In,
  NotIn,
};

enum class UnaryOp {
  PreInc,
  PostInc,
  PreDec,
  PostDec,
  Neg,
  Inv,
  Not,
  AddressOf, // `&x`
  Deref,     // `*p`
};

enum class AssignOp { Assign, Add, Sub, Mul, Div, Mod };

// Flags for DeclareVar (instead of two easily-swapped bools).
enum class DeclFlags : std::uint8_t {
  None = 0,
  Static = 1 << 0,
  Const = 1 << 1,
};
[[nodiscard]] constexpr DeclFlags operator|(DeclFlags a, DeclFlags b) noexcept {
  return static_cast<DeclFlags>(static_cast<std::uint8_t>(a) |
                                static_cast<std::uint8_t>(b));
}
[[nodiscard]] constexpr DeclFlags operator&(DeclFlags a, DeclFlags b) noexcept {
  return static_cast<DeclFlags>(static_cast<std::uint8_t>(a) &
                                static_cast<std::uint8_t>(b));
}

// ---------------------------------------------------------------------------
// Operator -> dunder method names
// Wow nice i can copy //
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
struct BinaryDunderNames {
  std::string_view forward;   // e.g. "__add__"  (empty: no dunder for this op)
  std::string_view reflected; // e.g. "__radd__"
};
[[nodiscard]] constexpr BinaryDunderNames
binaryDunderNames(BinaryOp op) noexcept {
  switch (op) {
  case BinaryOp::Add:
    return {"__add__", "__radd__"};
  case BinaryOp::Sub:
    return {"__sub__", "__rsub__"};
  case BinaryOp::Mul:
    return {"__mul__", "__rmul__"};
  case BinaryOp::Div:
    return {"__truediv__", "__rtruediv__"};
  case BinaryOp::FloorDiv:
    return {"__floordiv__", "__rfloordiv__"};
  case BinaryOp::Mod:
    return {"__mod__", "__rmod__"};
  case BinaryOp::Pow:
    return {"__pow__", "__rpow__"};
  case BinaryOp::MatMul:
    return {"__matmul__", "__rmatmul__"};
  case BinaryOp::Eq:
    return {"__eq__", "__eq__"};
  case BinaryOp::Ne:
    return {"__ne__", "__ne__"};
  case BinaryOp::Lt:
    return {"__lt__", "__gt__"};
  case BinaryOp::Le:
    return {"__le__", "__ge__"};
  case BinaryOp::Gt:
    return {"__gt__", "__lt__"};
  case BinaryOp::Ge:
    return {"__ge__", "__le__"};
  case BinaryOp::BitAnd:
    return {"__and__", "__rand__"};
  case BinaryOp::BitOr:
    return {"__or__", "__ror__"};
  case BinaryOp::BitXor:
    return {"__xor__", "__rxor__"};
  case BinaryOp::Shl:
    return {"__lshift__", "__rlshift__"};
  case BinaryOp::Shr:
    return {"__rshift__", "__rrshift__"};
  case BinaryOp::And:
  case BinaryOp::Or:
  case BinaryOp::Is:
  case BinaryOp::IsNot:
  case BinaryOp::In:
  case BinaryOp::NotIn:
    break;
  }
  return {};
}

// ---------------------------------------------------------------------------
// Visitor: one visit() per concrete node. Codegen, type checking, printing,
// etc. are all Visitors implemented outside this header.
// ---------------------------------------------------------------------------
class Visitor {
public:
  virtual ~Visitor() = default;

  virtual void visit(const TypeExpr &) = 0;
  virtual void visit(const NameExpr &) = 0;
  virtual void visit(const IntegerLiteral &) = 0;
  virtual void visit(const FloatLiteral &) = 0;
  virtual void visit(const StringLiteral &) = 0;
  virtual void visit(const InterpolatedString &) = 0;
  virtual void visit(const BooleanLiteral &) = 0;
  virtual void visit(const UnaryExpr &) = 0;
  virtual void visit(const BinaryExpr &) = 0;
  virtual void visit(const CallExpr &) = 0;
  virtual void visit(const CastExpr &) = 0;
  virtual void visit(const SizeOfExpr &) = 0;
  virtual void visit(const ExprStmt &) = 0;
  virtual void visit(const DeclareVar &) = 0;
  virtual void visit(const FunctionDef &) = 0;
  virtual void visit(const AssignStmt &) = 0;
  virtual void visit(const ReturnStmt &) = 0;
  virtual void visit(const IfStmt &) = 0;
  virtual void visit(const WhileStmt &) = 0;
  virtual void visit(const BreakStmt &) = 0;
  virtual void visit(const ForStmt &) = 0;
  virtual void visit(const CaseStmt &) = 0;
  virtual void visit(const ThrowStmt &) = 0;
  virtual void visit(const TryStmt &) = 0;
  virtual void visit(const NoneLiteral &) = 0;
  enum class State { // State is along with visitors, then revisited in analysis
                     // for consume flags
    Live,
    Consumed,
    MaybeConsumed,
  };
};

// ---------------------------------------------------------------------------
// Node
// ---------------------------------------------------------------------------
// Line and column only. Nodes store a full SourceRange (see Node::range());
// this is kept for code that only needs where a node starts.
struct SourceLoc {
  std::uint32_t line = 0; // 1-based; 0 = unknown
  std::uint32_t column = 0;
};

class Node {
public:
  virtual ~Node() = default;   // Base virtual
  Node(const Node &) = delete; // AST nodes are move-only; use clone().
  Node &operator=(const Node &) = delete;

  [[nodiscard]] NodeKind kind() const noexcept { return kind_; }

  // Where the node starts.
  [[nodiscard]] SourceLoc loc() const noexcept {
    return {range_.begin.line, range_.begin.column};
  }
  // The node's whole source text, from its first character to one past its
  // last, with byte offsets, so diagnostics can underline it. Set by the
  // parser (2026-11-12; before that nodes only had line and column).
  [[nodiscard]] SourceRange range() const noexcept { return range_; }
  void setRange(SourceRange range) noexcept { range_ = range; }
  // Sets only the start line and column (no offsets, empty range). Prefer
  // setRange().
  void setLoc(SourceLoc loc) noexcept {
    range_.begin.line = loc.line;
    range_.begin.column = loc.column;
    range_.end = range_.begin;
  }

  // The resolved type is analysis output, not part of the tree's structure,
  // so passes may set it through a const tree.
  [[nodiscard]] const Type *resolvedType() const noexcept {
    return resolvedType_;
  }
  void setResolvedType(const Type *t) const noexcept { resolvedType_ = t; }

  virtual void accept(Visitor &v) const = 0;

protected:
  explicit Node(NodeKind k) noexcept : kind_(k) {}
  Node(Node &&) noexcept = default;
  Node &operator=(Node &&) noexcept = default;

private:
  NodeKind kind_;
  SourceRange range_{};
  mutable const Type *resolvedType_ = nullptr;
};
class TypeExpr final : public Node {
public:
  explicit TypeExpr(std::string name,
                    std::vector<std::unique_ptr<TypeExpr>> args = {}, std::vector<std::int64_t> dims = {})
      : Node(NodeKind::TypeExpr), dims_(std::move(dims)),
        name_(std::move(name)), args_(std::move(args)) {
    for ([[maybe_unused]] const auto &a : args_)
      assert(a && "TypeExpr argument must not be null");
  }
  [[nodiscard]] std::span<const std::int64_t> dims() const noexcept MEMOLANG_LIFETIMEBOUND { return dims_; }
  [[nodiscard]] const std::string &name() const noexcept MEMOLANG_LIFETIMEBOUND { return name_; }
  std::span<const std::unique_ptr<TypeExpr>> args() const noexcept MEMOLANG_LIFETIMEBOUND {
    return args_;
  }

  [[nodiscard]] std::unique_ptr<TypeExpr> clone() const {
    std::vector<std::unique_ptr<TypeExpr>> copy;
    copy.reserve(args_.size());
    for (const auto &a : args_)
      copy.push_back(a->clone());
    auto result = std::make_unique<TypeExpr>(name_, std::move(copy), dims_);
    result->setRange(range());
    return result;
  }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::vector<std::int64_t> dims_;
  std::string name_;
  std::vector<std::unique_ptr<TypeExpr>> args_;
};

// ---------------------------------------------------------------------------
// Expr
// ---------------------------------------------------------------------------
class Expr : public Node {
public:
  [[nodiscard]] virtual std::unique_ptr<Expr> clone() const = 0;

protected:
  explicit Expr(NodeKind k) noexcept : Node(k) {}
};

// The decimals a format spec asks for: "" -> -1 (the default form), ".2" or
// ".2f" -> 2, and nothing for any other spec (semantic analysis reports it).
// Only floats take a spec. At most 20 decimals.
[[nodiscard]] inline std::optional<int> floatPrecision(std::string_view spec) {
  if (spec.empty())
    return -1;
  if (spec.size() >= 2 && spec.back() == 'f')
    spec.remove_suffix(1);
  if (spec.size() < 2 || spec.size() > 3 || spec.front() != '.')
    return std::nullopt;
  int digits = 0;
  for (char c : spec.substr(1)) {
    if (c < '0' || c > '9')
      return std::nullopt;
    digits = digits * 10 + (c - '0');
  }
  if (digits > 20)
    return std::nullopt;
  return digits;
}

// A piece of an interpolated string: literal text and/or an embedded
// expression.
struct StringPart {
  std::string literal;
  std::unique_ptr<Expr> value; // Nullable: null means a pure literal part.
  std::string spec;            // Format spec after ':'. Empty means plain.

  [[nodiscard]] StringPart clone() const {
    StringPart copy;
    copy.literal = literal;
    copy.value = value ? value->clone() : nullptr;
    copy.spec = spec;
    return copy;
  }
};

// A reference to a variable or function by name, e.g. `x` in `x + 1`.
class NameExpr final : public Expr {
public:
  explicit NameExpr(std::string name)
      : Expr(NodeKind::NameExpr), name_(std::move(name)) {
    assert(!name_.empty() && "name must not be empty");
  }

  [[nodiscard]] const std::string &name() const noexcept MEMOLANG_LIFETIMEBOUND { return name_; }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<NameExpr>(name_);
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::string name_;
};

// ---------------------------------------------------------------------------
// Literals
// ---------------------------------------------------------------------------
// `none`: the null pointer. Its type converts to any pointer type
// (TypeContext::noneType); following it is a run-time error.
// 2026-11-29: moved to the top of the literals. Its NodeKind must stay
// between FirstExpr and LastExpr (it is an expression), and clone() is
// required: macros and imports copy expressions.
class NoneLiteral final : public Expr {
public:
  NoneLiteral() : Expr(NodeKind::NoneLiteral) {}

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<NoneLiteral>();
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }
};

class IntegerLiteral final : public Expr {
public:
  // Range validation (int64 overflow, byte range) belongs in the parser;
  // the literal `-9223372036854775808` must be handled there. A literal too
  // large for int64 (up to 2^64 - 1) is a u64, and value() holds its bits.
  explicit IntegerLiteral(std::int64_t value, bool isByte = false,
                          bool isU64 = false)
      : Expr(NodeKind::IntegerLiteral), value_(value), isByte_(isByte),
        isU64_(isU64) {}

  [[nodiscard]] std::int64_t value() const noexcept { return value_; }
  [[nodiscard]] bool isByte() const noexcept { return isByte_; }
  [[nodiscard]] bool isU64() const noexcept { return isU64_; }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<IntegerLiteral>(value_, isByte_, isU64_);
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::int64_t value_;
  bool isByte_;
  bool isU64_;
};

class FloatLiteral final : public Expr {
public:
  explicit FloatLiteral(double value, bool isF32 = false)
      : Expr(NodeKind::FloatLiteral), value_(value), isF32_(isF32) {}

  [[nodiscard]] double value() const noexcept { return value_; }
  [[nodiscard]] bool isF32() const noexcept {
    return isF32_;
  } // Value is rounded to float on codegen.

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<FloatLiteral>(value_, isF32_);
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  double value_;
  bool isF32_;
};

class StringLiteral final : public Expr {
public:
  explicit StringLiteral(std::string value, bool isRegex = false)
      : Expr(NodeKind::StringLiteral), value_(std::move(value)),
        isRegex_(isRegex) {}

  [[nodiscard]] const std::string &value() const noexcept MEMOLANG_LIFETIMEBOUND { return value_; }
  [[nodiscard]] bool isRegex() const noexcept {
    return isRegex_;
  } // Pattern validity is checked later.

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<StringLiteral>(value_, isRegex_);
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::string value_;
  bool isRegex_;
};

class InterpolatedString final : public Expr {
public:
  explicit InterpolatedString(std::vector<StringPart> parts)
      : Expr(NodeKind::InterpolatedString), parts_(std::move(parts)) {}

  [[nodiscard]] std::span<const StringPart> parts() const noexcept MEMOLANG_LIFETIMEBOUND {
    return parts_;
  }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    std::vector<StringPart> copy;
    copy.reserve(parts_.size());
    for (const auto &p : parts_)
      copy.push_back(p.clone());
    auto c = std::make_unique<InterpolatedString>(std::move(copy));
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::vector<StringPart> parts_;
};

class BooleanLiteral final : public Expr {
public:
  explicit BooleanLiteral(bool value)
      : Expr(NodeKind::BooleanLiteral), value_(value) {}

  [[nodiscard]] bool value() const noexcept { return value_; }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<BooleanLiteral>(value_);
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  bool value_;
};



// ---------------------------------------------------------------------------
// Operators
// ---------------------------------------------------------------------------
class UnaryExpr final : public Expr {
public:
  UnaryExpr(UnaryOp op, std::unique_ptr<Expr> operand)
      : Expr(NodeKind::UnaryExpr), op_(op), operand_(std::move(operand)) {
    assert(operand_ && "UnaryExpr operand must not be null");
  }

  [[nodiscard]] UnaryOp op() const noexcept { return op_; }
  [[nodiscard]] const Expr &operand() const noexcept MEMOLANG_LIFETIMEBOUND { return *operand_; }
  [[nodiscard]] Expr &operand() noexcept MEMOLANG_LIFETIMEBOUND { return *operand_; }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<UnaryExpr>(op_, operand_->clone());
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  UnaryOp op_;
  std::unique_ptr<Expr> operand_;
};

class BinaryExpr final : public Expr {
public:
  BinaryExpr(BinaryOp op, std::unique_ptr<Expr> lhs, std::unique_ptr<Expr> rhs)
      : Expr(NodeKind::BinaryExpr), op_(op), lhs_(std::move(lhs)),
        rhs_(std::move(rhs)) {
    assert(lhs_ && rhs_ && "BinaryExpr operands must not be null");
  }

  [[nodiscard]] BinaryOp op() const noexcept { return op_; }
  [[nodiscard]] const Expr &lhs() const noexcept MEMOLANG_LIFETIMEBOUND { return *lhs_; }
  [[nodiscard]] Expr &lhs() noexcept MEMOLANG_LIFETIMEBOUND { return *lhs_; }
  [[nodiscard]] const Expr &rhs() const noexcept MEMOLANG_LIFETIMEBOUND { return *rhs_; }
  [[nodiscard]] Expr &rhs() noexcept MEMOLANG_LIFETIMEBOUND { return *rhs_; }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<BinaryExpr>(op_, lhs_->clone(), rhs_->clone());
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  BinaryOp op_;
  std::unique_ptr<Expr> lhs_;
  std::unique_ptr<Expr> rhs_;
};

class CastExpr final : public Expr {
public:
  CastExpr(std::unique_ptr<Expr> value, std::unique_ptr<TypeExpr> target)
      : Expr(NodeKind::CastExpr), value_(std::move(value)),
        target_(std::move(target)) {
    assert(value_ && target_ && "CastExpr value and target must not be null");
  }

  [[nodiscard]] const Expr &value() const noexcept MEMOLANG_LIFETIMEBOUND { return *value_; }
  [[nodiscard]] Expr &value() noexcept MEMOLANG_LIFETIMEBOUND { return *value_; }
  [[nodiscard]] const TypeExpr &target() const noexcept MEMOLANG_LIFETIMEBOUND { return *target_; }
  [[nodiscard]] TypeExpr &target() noexcept MEMOLANG_LIFETIMEBOUND { return *target_; }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<CastExpr>(value_->clone(), target_->clone());
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<Expr> value_;
  std::unique_ptr<TypeExpr> target_;
};

// ---------------------------------------------------------------------------
// SizeOfExpr: `sizeof(T)`, the size of a T in bytes, as an int. Takes a type,
// not a value, so it has its own node like CastExpr instead of a UnaryOp.
// ---------------------------------------------------------------------------
class SizeOfExpr final : public Expr {
public:
  explicit SizeOfExpr(std::unique_ptr<TypeExpr> target)
      : Expr(NodeKind::SizeOfExpr), target_(std::move(target)) {
    assert(target_ && "SizeOfExpr target must not be null");
  }

  [[nodiscard]] const TypeExpr &target() const noexcept MEMOLANG_LIFETIMEBOUND { return *target_; }
  [[nodiscard]] TypeExpr &target() noexcept MEMOLANG_LIFETIMEBOUND { return *target_; }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    auto c = std::make_unique<SizeOfExpr>(target_->clone());
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<TypeExpr> target_;
};

// ---------------------------------------------------------------------------
// CallExpr
// ---------------------------------------------------------------------------
class CallExpr final : public Expr {
public:
  CallExpr(std::unique_ptr<Expr> callee,
           std::vector<std::unique_ptr<Expr>> args,
           std::vector<std::unique_ptr<TypeExpr>> typeArgs = {},
           std::vector<std::string> paramNames = {})
      : Expr(NodeKind::CallExpr), callee_(std::move(callee)),
        args_(std::move(args)), typeArgs_(std::move(typeArgs)),
        paramNames_(std::move(paramNames)) {
    assert(callee_ && "CallExpr callee must not be null");
    for ([[maybe_unused]] const auto &a : args_)
      assert(a && "CallExpr argument must not be null");
    for ([[maybe_unused]] const auto &t : typeArgs_)
      assert(t && "CallExpr type argument must not be null");
    assert((paramNames_.empty() || paramNames_.size() == args_.size()) &&
           "paramNames must be empty or match args one-to-one");
  }

  [[nodiscard]] const Expr &callee() const noexcept MEMOLANG_LIFETIMEBOUND { return *callee_; }
  [[nodiscard]] Expr &callee() noexcept MEMOLANG_LIFETIMEBOUND { return *callee_; }
  [[nodiscard]] std::span<const std::unique_ptr<Expr>> args() const noexcept MEMOLANG_LIFETIMEBOUND {
    return args_;
  }
  [[nodiscard]] std::span<const std::unique_ptr<TypeExpr>>
  typeArgs() const noexcept MEMOLANG_LIFETIMEBOUND {
    return typeArgs_;
  }
  // Named arguments: empty, or one (possibly empty) name per argument.
  [[nodiscard]] std::span<const std::string> paramNames() const noexcept MEMOLANG_LIFETIMEBOUND {
    return paramNames_;
  }

  void setParamNames(std::vector<std::string> names) {
    assert((names.empty() || names.size() == args_.size()) &&
           "names must match args one-to-one");
    paramNames_ = std::move(names);
  }

  [[nodiscard]] std::unique_ptr<Expr> clone() const override {
    std::vector<std::unique_ptr<Expr>> a;
    a.reserve(args_.size());
    for (const auto &x : args_)
      a.push_back(x->clone());
    std::vector<std::unique_ptr<TypeExpr>> t;
    t.reserve(typeArgs_.size());
    for (const auto &x : typeArgs_)
      t.push_back(x->clone());
    auto c = std::make_unique<CallExpr>(callee_->clone(), std::move(a),
                                        std::move(t), paramNames_);
    c->setRange(range());
    return c;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<Expr> callee_;
  std::vector<std::unique_ptr<Expr>> args_;
  std::vector<std::unique_ptr<TypeExpr>> typeArgs_;
  std::vector<std::string> paramNames_;
};

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------
class Statement : public Node {
protected:
  explicit Statement(NodeKind k) noexcept : Node(k) {}
};

// An expression used as a statement, e.g. a bare call `foo();`.
class ExprStmt final : public Statement {
public:
  explicit ExprStmt(std::unique_ptr<Expr> expr)
      : Statement(NodeKind::ExprStmt), expr_(std::move(expr)) {
    assert(expr_ && "ExprStmt expression must not be null");
  }

  [[nodiscard]] const Expr &expr() const noexcept MEMOLANG_LIFETIMEBOUND { return *expr_; }
  [[nodiscard]] Expr &expr() noexcept MEMOLANG_LIFETIMEBOUND { return *expr_; }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<Expr> expr_;
};

class DeclareVar final : public Statement {
public:
  // `type` is nullable (inferred from init); `init` is nullable (declaration
  // only). At least one of them must be present.
  DeclareVar(std::string name, std::unique_ptr<TypeExpr> type,
             std::unique_ptr<Expr> init, DeclFlags flags = DeclFlags::None)
      : Statement(NodeKind::DeclareVar), name_(std::move(name)),
        type_(std::move(type)), init_(std::move(init)), flags_(flags) {
    assert(!name_.empty() && "variable name must not be empty");
    assert((type_ || init_) && "declaration needs a type or an initializer");
  }

  [[nodiscard]] const std::string &name() const noexcept MEMOLANG_LIFETIMEBOUND { return name_; }
  void setName(std::string name) { name_ = std::move(name); }
  [[nodiscard]] const TypeExpr *type() const noexcept MEMOLANG_LIFETIMEBOUND {
    return type_.get();
  } // May be null.
  [[nodiscard]] const Expr *init() const noexcept MEMOLANG_LIFETIMEBOUND {
    return init_.get();
  } // May be null.
  [[nodiscard]] bool isStatic() const noexcept {
    return (flags_ & DeclFlags::Static) != DeclFlags::None;
  }
  [[nodiscard]] bool isConst() const noexcept {
    return (flags_ & DeclFlags::Const) != DeclFlags::None;
  }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::string name_;
  std::unique_ptr<TypeExpr> type_;
  std::unique_ptr<Expr> init_;
  DeclFlags flags_;
};

class FunctionDef final : public Statement {
public:
  struct Param {
    std::string name;
    std::unique_ptr<TypeExpr> type; // Non-null.
  };

  // Non-empty externName means the function is extern and must have no body.
  FunctionDef(std::string name, std::vector<Param> params,
              std::unique_ptr<TypeExpr> returnType,
              std::vector<std::unique_ptr<Statement>> body,
              std::string externName = {})
      : Statement(NodeKind::FunctionDef), name_(std::move(name)),
        params_(std::move(params)), returnType_(std::move(returnType)),
        body_(std::move(body)), externName_(std::move(externName)) {
    assert(!name_.empty() && "function name must not be empty");
    assert(returnType_ && "return type must not be null");
    for ([[maybe_unused]] const auto &p : params_)
      assert(p.type && "parameter type must not be null");
    for ([[maybe_unused]] const auto &s : body_)
      assert(s && "body statement must not be null");
    assert((externName_.empty() || body_.empty()) &&
           "extern function must not have a body");
  }

  [[nodiscard]] const std::string &name() const noexcept MEMOLANG_LIFETIMEBOUND { return name_; }
  [[nodiscard]] std::span<const Param> params() const noexcept MEMOLANG_LIFETIMEBOUND {
    return params_;
  }
  [[nodiscard]] const TypeExpr &returnType() const noexcept MEMOLANG_LIFETIMEBOUND {
    return *returnType_;
  }
  [[nodiscard]] TypeExpr &returnType() noexcept MEMOLANG_LIFETIMEBOUND { return *returnType_; }
  [[nodiscard]] std::span<const std::unique_ptr<Statement>>
  body() const noexcept MEMOLANG_LIFETIMEBOUND {
    return body_;
  }
  [[nodiscard]] const std::string &externName() const noexcept MEMOLANG_LIFETIMEBOUND {
    return externName_;
  }
  [[nodiscard]] bool isExtern() const noexcept { return !externName_.empty(); }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::string name_; // Was `static` (one name shared by every function); fixed
                     // 2026-10-14.
  std::vector<Param> params_;
  std::unique_ptr<TypeExpr> returnType_;
  std::vector<std::unique_ptr<Statement>> body_;
  std::string externName_;
};

// ---------------------------------------------------------------------------
// Statement nodes added 2026-10-14 for the parser: assignment, return,
// if/else, while, break, plus Module.
// ---------------------------------------------------------------------------

// `target = value;` and the compound forms `+=`, `-=`, `*=`, `/=`, `%=`.
class AssignStmt final : public Statement {
public:
  AssignStmt(AssignOp op, std::unique_ptr<Expr> target,
             std::unique_ptr<Expr> value)
      : Statement(NodeKind::AssignStmt), op_(op), target_(std::move(target)),
        value_(std::move(value)) {
    assert(target_ && value_ && "AssignStmt target and value must not be null");
  }

  [[nodiscard]] AssignOp op() const noexcept { return op_; }
  [[nodiscard]] const Expr &target() const noexcept MEMOLANG_LIFETIMEBOUND { return *target_; }
  [[nodiscard]] const Expr &value() const noexcept MEMOLANG_LIFETIMEBOUND { return *value_; }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  AssignOp op_;
  std::unique_ptr<Expr> target_;
  std::unique_ptr<Expr> value_;
};

// `return;` or `return value;`
class ReturnStmt final : public Statement {
public:
  explicit ReturnStmt(std::unique_ptr<Expr> value) // value is nullable.
      : Statement(NodeKind::ReturnStmt), value_(std::move(value)) {}

  [[nodiscard]] const Expr *value() const noexcept MEMOLANG_LIFETIMEBOUND {
    return value_.get();
  } // May be null.

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<Expr> value_;
};

// `if cond { ... } else { ... }`. An `else if` chain is stored as an else body
// holding a single IfStmt.
class IfStmt final : public Statement {
public:
  IfStmt(std::unique_ptr<Expr> condition,
         std::vector<std::unique_ptr<Statement>> thenBody,
         std::vector<std::unique_ptr<Statement>> elseBody = {})
      : Statement(NodeKind::IfStmt), condition_(std::move(condition)),
        thenBody_(std::move(thenBody)), elseBody_(std::move(elseBody)) {
    assert(condition_ && "IfStmt condition must not be null");
  }

  [[nodiscard]] const Expr &condition() const noexcept MEMOLANG_LIFETIMEBOUND { return *condition_; }
  [[nodiscard]] std::span<const std::unique_ptr<Statement>>
  thenBody() const noexcept MEMOLANG_LIFETIMEBOUND {
    return thenBody_;
  }
  [[nodiscard]] std::span<const std::unique_ptr<Statement>>
  elseBody() const noexcept MEMOLANG_LIFETIMEBOUND {
    return elseBody_;
  }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<Expr> condition_;
  std::vector<std::unique_ptr<Statement>> thenBody_;
  std::vector<std::unique_ptr<Statement>> elseBody_;
};

// `while cond { ... }`
class WhileStmt final : public Statement {
public:
  WhileStmt(std::unique_ptr<Expr> condition,
            std::vector<std::unique_ptr<Statement>> body)
      : Statement(NodeKind::WhileStmt), condition_(std::move(condition)),
        body_(std::move(body)) {
    assert(condition_ && "WhileStmt condition must not be null");
  }

  [[nodiscard]] const Expr &condition() const noexcept MEMOLANG_LIFETIMEBOUND { return *condition_; }
  [[nodiscard]] std::span<const std::unique_ptr<Statement>>
  body() const noexcept MEMOLANG_LIFETIMEBOUND {
    return body_;
  }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<Expr> condition_;
  std::vector<std::unique_ptr<Statement>> body_;
};

class BreakStmt final : public Statement {
public:
  BreakStmt() : Statement(NodeKind::BreakStmt) {}

  void accept(Visitor &v) const override { v.visit(*this); }
};

// `for name in iterable { ... }`. Parsed only so far: semantic analysis
// reports it as not supported yet.
class ForStmt final : public Statement {
public:
  ForStmt(std::string variable, std::unique_ptr<Expr> iterable,
          std::vector<std::unique_ptr<Statement>> body)
      : Statement(NodeKind::ForStmt), variable_(std::move(variable)),
        iterable_(std::move(iterable)), body_(std::move(body)) {
    assert(iterable_ && "ForStmt iterable must not be null");
  }

  [[nodiscard]] const std::string &variable() const noexcept MEMOLANG_LIFETIMEBOUND {
    return variable_;
  }
  [[nodiscard]] const Expr &iterable() const noexcept MEMOLANG_LIFETIMEBOUND { return *iterable_; }
  [[nodiscard]] std::span<const std::unique_ptr<Statement>>
  body() const noexcept MEMOLANG_LIFETIMEBOUND {
    return body_;
  }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::string variable_;
  std::unique_ptr<Expr> iterable_;
  std::vector<std::unique_ptr<Statement>> body_;
};

// `case x { 1, 2 { ... } 3 { ... } else { ... } }`. No fallthrough: only the
// matching arm runs. Parsed only so far: semantic analysis reports it as not
// supported yet.
struct CaseArm {
  std::vector<std::unique_ptr<Expr>> values;
  std::vector<std::unique_ptr<Statement>> body;
  SourceRange range; // From the first value to the end of the block.
};

class CaseStmt final : public Statement {
public:
  CaseStmt(std::unique_ptr<Expr> subject, std::vector<CaseArm> arms,
           std::vector<std::unique_ptr<Statement>> elseBody, bool hasElse)
      : Statement(NodeKind::CaseStmt), subject_(std::move(subject)),
        arms_(std::move(arms)), elseBody_(std::move(elseBody)),
        hasElse_(hasElse) {
    assert(subject_ && "CaseStmt subject must not be null");
  }

  [[nodiscard]] const Expr &subject() const noexcept MEMOLANG_LIFETIMEBOUND { return *subject_; }
  [[nodiscard]] std::span<const CaseArm> arms() const noexcept MEMOLANG_LIFETIMEBOUND { return arms_; }
  [[nodiscard]] std::span<const std::unique_ptr<Statement>>
  elseBody() const noexcept MEMOLANG_LIFETIMEBOUND {
    return elseBody_;
  }
  // `else {}` with an empty body still counts, for the missing-return check.
  [[nodiscard]] bool hasElse() const noexcept { return hasElse_; }

  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<Expr> subject_;
  std::vector<CaseArm> arms_;
  std::vector<std::unique_ptr<Statement>> elseBody_;
  bool hasElse_;
};

// `throw message;` (2026-11-29): `message` is a str. The nearest enclosing
// `try` (in this function or a caller) catches it; uncaught, the program
// stops with "uncaught exception: <message>". Built-in run-time errors
// (shape mismatch, division by zero, ...) are not exceptions and can't be
// caught.
class ThrowStmt final : public Statement {
public:
  explicit ThrowStmt(std::unique_ptr<Expr> value)
      : Statement(NodeKind::ThrowStmt), value_(std::move(value)) {
    assert(value_ && "ThrowStmt value must not be null");
  }
  [[nodiscard]] const Expr &value() const noexcept MEMOLANG_LIFETIMEBOUND {
    return *value_;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::unique_ptr<Expr> value_;
};

// `try { ... } catch e { ... }` or `catch { ... }` (2026-11-29). If the
// `try` block throws, the rest of it is skipped and the `catch` block runs,
// with `e` (a str) holding the message.
class TryStmt final : public Statement {
public:
  TryStmt(std::vector<std::unique_ptr<Statement>> tryBody,
          std::string catchVariable,
          std::vector<std::unique_ptr<Statement>> catchBody)
      : Statement(NodeKind::TryStmt), tryBody_(std::move(tryBody)),
        catchVariable_(std::move(catchVariable)),
        catchBody_(std::move(catchBody)) {}

  [[nodiscard]] std::span<const std::unique_ptr<Statement>>
  tryBody() const noexcept MEMOLANG_LIFETIMEBOUND {
    return tryBody_;
  }
  // Empty for `catch { ... }`.
  [[nodiscard]] const std::string &
  catchVariable() const noexcept MEMOLANG_LIFETIMEBOUND {
    return catchVariable_;
  }
  [[nodiscard]] std::span<const std::unique_ptr<Statement>>
  catchBody() const noexcept MEMOLANG_LIFETIMEBOUND {
    return catchBody_;
  }
  void accept(Visitor &v) const override { v.visit(*this); }

private:
  std::vector<std::unique_ptr<Statement>> tryBody_;
  std::string catchVariable_;
  std::vector<std::unique_ptr<Statement>> catchBody_;
};

// One parsed source file.
// `import "lib.memo";` or `import lib;` at the top of a file. The driver
// (Driver/ModuleLoader.h) loads the file and merges its top-level code into
// the importing module before semantic analysis.
struct Import {
  std::string path;  // As written: "lib.memo", or "lib" for `import lib;`.
  SourceRange range; // The whole import statement.
};

struct Module {
  std::string name;
  std::vector<Import> imports; // In source order.
  std::vector<std::unique_ptr<Statement>> body;
};

} // namespace MemoLang

#endif // AST_H_
