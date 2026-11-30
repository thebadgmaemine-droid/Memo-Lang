// ---------------------------------------------------------------------------
// parser.cpp: stage 2 of the compiler pipeline
//
//   source text -> Lexer -> tokens -> [Parser] -> AST
//
// The parser reads tokens from the lexer and builds the abstract syntax tree
// (the node classes in AST.h). It is a recursive-descent parser: each grammar
// rule (statement, if, block, expression, ...) is one function, and the
// functions call each other the way the rules nest. The full grammar is
// written out in docs/STATUS.md.
//
// Binary operators use precedence climbing, the same idea as ParseBinOpRHS in
// the old Kaleidoscope parser. parseExpression(minPrecedence) reads one
// operand, then keeps taking operators whose precedence is at least
// minPrecedence. The right-hand side is parsed with (precedence + 1), so for
// `a + b * c`:
//   - read `a`; `+` (level 9) >= 1, so parse its right side with minimum 10
//       - read `b`; `*` (level 10) >= 10, so it binds here: b * c
//   - result: a + (b * c)
// For `a - b - c`, the second `-` (9) is below 10, so the inner call stops and
// the outer loop takes it: (a - b) - c. That is what left-associative means.
//
// Error recovery: when a statement is broken, the parser reports one error,
// then synchronize() skips to a likely statement boundary (`;`, `}`, or a
// keyword such as `return`) and carries on. One run finds every mistake
// without a cascade of follow-on errors; tests/errors/syntax.memo checks this.
//
// Nesting limit: each nested construct uses stack space. NestingGuard counts
// the depth; past Parser::kMaxNestingDepth (256) the parser reports one error
// and stops, instead of crashing with a stack overflow.
//
// History: written 2026-10-14, replacing the Kaleidoscope-style parser.h
// (git commit dae18ee). 2026-10-15: nesting limit and fatal stop (found by the
// stress tests); long text shortened in error messages.
// ---------------------------------------------------------------------------

#include <charconv>
#include <limits>
#include <system_error>

#include <optional>

#include "Diag/diagengine.h"
#include "Lex/lexer.h"
#include "SourceLocation.h"
#include "SourceManager.h"
#include "diag.h"
#include "tokenkind.h"
#include "Parser/parser.h"
#include "Support/Compiler.h"

namespace MemoLang {
namespace {

// Binary operator precedence, lowest first. `not` sits between `and` and the
// comparisons, as in Python: `not a == b` means `not (a == b)`.
// Not that the design specifications do not include = for string comparisons for now.
constexpr int kPrecOr = 1;
constexpr int kPrecAnd = 2;
constexpr int kPrecNot = 3;
constexpr int kPrecCompare = 4;
constexpr int kPrecBitOr = 5;
constexpr int kPrecBitXor = 6;
constexpr int kPrecBitAnd = 7;
constexpr int kPrecShift = 8;
constexpr int kPrecAdditive = 9;
constexpr int kPrecMultiplicative = 10; // * / // % @

// Raises the parser's nesting depth for the lifetime of one recursive call.
class NestingGuard {
public:
  explicit NestingGuard(int &depth MEMOLANG_LIFETIMEBOUND) noexcept : depth_(depth) { ++depth_; }
  ~NestingGuard() { --depth_; }
  NestingGuard(const NestingGuard &) = delete;
  NestingGuard &operator=(const NestingGuard &) = delete;

private:
  int &depth_;
};

// How a token kind appears in "expected X" messages.
// Output when error, use this to identify.
std::string describe(TokenKind kind) {
  switch (kind) {
  case TokenKind::TOK_EOF:
  case TokenKind::TOK_IDENTIFIER:
  case TokenKind::TOK_INTEGER:
  case TokenKind::TOK_FLOAT:
  case TokenKind::TOK_STRING:
  case TokenKind::TOK_KEYWORDTYPE:
  case TokenKind::UNKNOWN_TOKEN_SYNTAX_ERROR:
    return std::string(tokenKindName(kind));
  default:
    return "'" + std::string(tokenKindName(kind)) + "'";
  }
}

// Tokens that can only begin a statement. Error recovery stops in front of them.
bool startsStatement(TokenKind kind) {
  switch (kind) {
  case TokenKind::TOK_DEFINE:
  case TokenKind::TOK_EXTERN:
  case TokenKind::TOK_RETURN:
  case TokenKind::TOK_IF:
  case TokenKind::TOK_WHILE:
  case TokenKind::TOK_FOR:
  case TokenKind::TOK_BREAK:
  case TokenKind::TOK_CONST:
  case TokenKind::TOK_STATIC:
  case TokenKind::TOK_KEYWORDTYPE:
  case TokenKind::TOK_IMPORT:
  case TokenKind::TOK_TRY:
  case TokenKind::TOK_CATCH:
  case TokenKind::TOK_THROW:
  case TokenKind::TOK_CASE:
    return true;
  default:
    return false;
  }
}

// For a float literal std::from_chars reported out of range: true if it is too
// large (an error), false if too small (it rounds to zero, which is accepted).
// Decides from the decimal exponent: digits before the point plus 'e'.
bool floatLiteralOverflows(std::string_view text) {
  std::size_t e = text.find_first_of("eE");
  std::string_view mantissa = text.substr(0, e);
  long long exponent = 0;
  if (e != std::string_view::npos) {
    std::string_view expText = text.substr(e + 1);
    bool negative = !expText.empty() && expText[0] == '-';
    if (!expText.empty() && (expText[0] == '+' || expText[0] == '-'))
      expText.remove_prefix(1);
    auto [end, ec] = std::from_chars(
        expText.data(), expText.data() + expText.size(), exponent);
    if (ec != std::errc())
      return !negative; // Exponent too large to read: its sign decides.
    if (negative)
      exponent = -exponent;
  }
  std::size_t point = mantissa.find('.');
  std::string_view intPart = mantissa.substr(0, point);
  std::string_view fracPart = point == std::string_view::npos
                                  ? std::string_view{}
                                  : mantissa.substr(point + 1);
  std::size_t firstNonZero = intPart.find_first_not_of('0');
  long long order;
  if (firstNonZero != std::string_view::npos)
    order = static_cast<long long>(intPart.size() - firstNonZero);
  else
    order = -static_cast<long long>(fracPart.find_first_not_of('0'));
  return order + exponent > 0;
}
// assigns the operand with tokens
std::optional<AssignOp> assignOp(TokenKind kind) {
  switch (kind) {
  case TokenKind::TOK_ASSIGN:
    return AssignOp::Assign;
  case TokenKind::TOK_PLUSEQUAL:
    return AssignOp::Add;
  case TokenKind::TOK_MINUSEQUAL:
    return AssignOp::Sub;
  case TokenKind::TOK_STAREQUAL:
    return AssignOp::Mul;
  case TokenKind::TOK_SLASHEQUAL:
    return AssignOp::Div;
  case TokenKind::TOK_PERCENTEQUAL:
    return AssignOp::Mod;
  default:
    return std::nullopt;
  }
}

// The value of an integer literal's spelling (decimal, 0x..., 0b...), or
// nothing if it doesn't fit in 64 bits. Used for literals and for matrix
// dimensions in types (parseType).
std::optional<std::uint64_t> integerLiteralValue(std::string_view text) {
  int base = 10;
  if (text.size() > 2 && text[0] == '0') {
    if (text[1] == 'x' || text[1] == 'X')
      base = 16;
    else if (text[1] == 'b' || text[1] == 'B')
      base = 2;
    if (base != 10)
      text.remove_prefix(2);
  }
  std::uint64_t value = 0;
  auto [end, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value, base);
  if (ec != std::errc() || end != text.data() + text.size())
    return std::nullopt;
  return value;
}

// Past int64's range a literal is a u64 (it keeps the bits).
bool exceedsInt64(std::uint64_t value) {
  return value >
         static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
}

} // namespace

// Creates a node spanning from `begin` to the end of the last consumed token.
// Called once a node's last token has been consumed, so that is its end.
template <typename T, typename... Args>
std::unique_ptr<T> Parser::make(SourceLocation begin, Args &&...args) {
  auto node = std::make_unique<T>(std::forward<Args>(args)...);
  SourceLocation end = prevEnd_.isValid() ? prevEnd_ : begin;
  if (end.offset < begin.offset) // Synthetic node before its first token.
    end = begin;
  node->setRange({begin, end});
  return node;
}

Parser::Parser(TokenSource &tokens, DiagnosticEngine &diags)
    : tokens_(tokens), diags_(diags), tok_(pull()) {}

// The next token from the source. A `!` that reaches the parser isn't part
// of a macro use (the macro expander takes those), so it is reported here,
// as the lexer used to, and read as an error token.
Token Parser::pull() {
  Token token = tokens_.next();
  if (!token.is(TokenKind::TOK_BANG))
    return token;
  diags_.error(token.range(), "unexpected '!'; use 'not' for logical negation");
  return Token(TokenKind::UNKNOWN_TOKEN_SYNTAX_ERROR, token.range(),
               std::string(token.spelling()));
}
// ---------------------------------------------------------------------------
// Token stream
// ---------------------------------------------------------------------------
const Token &Parser::peekNext() {
  if (stopped_)
    return tok_; // EOF.
  if (!next_)
    next_ = pull();
  return *next_;
}

Token Parser::consume() {
  if (stopped_)
    return tok_; // Stay at EOF.
  Token previous = std::move(tok_);
  if (next_) {
    tok_ = std::move(*next_);
    next_.reset();
  } else {
    tok_ = pull();
  }
  prevEnd_ = previous.range().end;
  return previous;
}

bool Parser::accept(TokenKind kind) {
  if (!check(kind))
    return false;
  consume();
  return true;
}

bool Parser::expect(TokenKind kind, std::string_view context) {
  if (accept(kind))
    return true;
  if (check(TokenKind::UNKNOWN_TOKEN_SYNTAX_ERROR))
    return false; // The lexer already reported it.

  std::string message = "expected " + describe(kind);
  if (!context.empty()) {
    message += ' ';
    message += context;
  }
  // A missing ';' or ')' is easier to spot at the end of the previous line
  // than at the start of the next one.
  SourceRange where = tok_.range();
  if (prevEnd_.isValid() && prevEnd_.line != tok_.location().line)
    where = {prevEnd_, prevEnd_};
  error(where, std::move(message));
  return false;
}

void Parser::error(SourceRange range, std::string message) {
  if (stopped_)
    return; // Errors while unwinding after a fatal error are noise.
  if (lastErrorOffset_ == range.begin.offset)
    return; // One error per location is enough.
  lastErrorOffset_ = range.begin.offset;
  diags_.error(range, std::move(message));
}

// Called right after entering a NestingGuard. Past the limit this is a fatal
// error: the parser reports it once, then treats the rest of the file as EOF so
// every caller unwinds without follow-on errors. Recovering instead would just
// hit the limit again further into the same deep construct.
bool Parser::tooDeep() {
  if (stopped_)
    return true;
  if (depth_ <= kMaxNestingDepth)
    return false;
  error(tok_.range(), "nesting is too deep (the limit is " +
                          std::to_string(kMaxNestingDepth) +
                          " levels); the rest of the file is not checked");
  stopped_ = true;
  tok_ = Token(TokenKind::TOK_EOF, tok_.range(), "");
  next_.reset();
  return true;
}

// ---------------------------------------------------------------------------
// Error recovery
// ---------------------------------------------------------------------------

// Skips to a likely statement boundary so one mistake doesn't produce a
// cascade of follow-on errors. Stops after a ';', before a '}', after a whole
// '{ ... }' group, or before a token that starts a new statement.
void Parser::synchronize(std::uint32_t statementStart) {
  bool moved = tok_.location().offset != statementStart;
  while (!check(TokenKind::TOK_EOF)) {
    if (accept(TokenKind::TOK_SEMICOLON))
      return;
    if (check(TokenKind::TOK_RBRACE))
      return;
    if (check(TokenKind::TOK_LBRACE)) {
      skipBalancedBraces();
      return;
    }
    if (moved && startsStatement(tok_.kind()))
      return;
    consume();
    moved = true;
  }
}

// Skips a `{ ... }` group, including nested groups. The current token must be '{'.
void Parser::skipBalancedBraces() {
  int depth = 0;
  do {
    if (check(TokenKind::TOK_LBRACE))
      ++depth;
    else if (check(TokenKind::TOK_RBRACE))
      --depth;
    consume();
  } while (depth > 0 && !check(TokenKind::TOK_EOF));
}

// Skips a statement the parser doesn't support yet (e.g. a `for` loop):
// everything up to a ';' outside parentheses, or up to the end of its first block.
void Parser::skipUnsupported() {
  consume(); // The keyword.
  int parens = 0;
  while (!check(TokenKind::TOK_EOF)) {
    if (check(TokenKind::TOK_LBRACE)) {
      skipBalancedBraces();
      return;
    }
    if (check(TokenKind::TOK_RBRACE))
      return;
    if (check(TokenKind::TOK_SEMICOLON) && parens <= 0) {
      consume();
      return;
    }
    if (check(TokenKind::TOK_LPAREN))
      ++parens;
    else if (check(TokenKind::TOK_RPAREN))
      --parens;
    consume();
  }
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

// module := { statement }
Module Parser::parseModule(std::string name) {
  Module module;
  module.name = std::move(name);
  while (!check(TokenKind::TOK_EOF)) {
    if (check(TokenKind::TOK_RBRACE)) {
      error(tok_.range(), "unexpected '}' with no matching '{'");
      consume();
      continue;
    }
    if (check(TokenKind::TOK_IMPORT)) {
      parseImport(module);
      continue;
    }
    parseStatementInto(module.body);
  }
  return module;
}

// import := 'import' ( STRING | IDENT ) ';'
// `import lib;` means `import "lib.memo";`. The path is relative to the
// importing file; the driver loads it (Driver/ModuleLoader.h).
void Parser::parseImport(Module &module) {
  SourceLocation begin = tok_.location();
  consume(); // 'import'
  std::string path;
  if (check(TokenKind::TOK_STRING)) {
    path = std::string(consume().spelling());
    if (path.empty()) {
      error(SourceRange{begin, prevEnd_}, "empty file name in 'import'");
      path.clear();
    }
  } else if (check(TokenKind::TOK_IDENTIFIER)) {
    path = std::string(consume().spelling()) + ".memo";
  } else {
    if (!check(TokenKind::UNKNOWN_TOKEN_SYNTAX_ERROR))
      error(tok_.range(), "expected a module name or a file name in quotes "
                          "after 'import'");
    synchronize(begin.offset);
    return;
  }
  if (!expect(TokenKind::TOK_SEMICOLON, "after import")) {
    synchronize(begin.offset);
    return;
  }
  if (!path.empty())
    module.imports.push_back({std::move(path), SourceRange{begin, prevEnd_}});
}

std::unique_ptr<Expr> Parser::parseEmbeddedExpression() {
  if (check(TokenKind::TOK_EOF)) {
    error(tok_.range(), "empty '{}' in an interpolated string; write '{{}}' "
                        "for literal braces");
    return nullptr;
  }
  auto expr = parseExpression();
  if (expr && !check(TokenKind::TOK_EOF)) {
    if (!check(TokenKind::UNKNOWN_TOKEN_SYNTAX_ERROR))
      error(tok_.range(), "unexpected " + describe(tok_.kind()) +
                              " in an interpolated expression");
    return nullptr;
  }
  return expr;
}

// Parses one statement and appends it to `out`. Constructs that produce no
// node (an empty `;`, unsupported statements, errors) append nothing.
void Parser::parseStatementInto(StmtList &out) {
  std::uint32_t start = tok_.location().offset;
  switch (tok_.kind()) {
  case TokenKind::TOK_SEMICOLON:
    consume(); // Empty statement.
    return;
  case TokenKind::TOK_LBRACE:
    error(tok_.range(), "a block can't stand on its own; it must follow 'def', "
                        "'if', 'else' or 'while'");
    skipBalancedBraces();
    return;
  case TokenKind::TOK_ELSE:
    error(tok_.range(), "'else' without a matching 'if'");
    consume();
    if (check(TokenKind::TOK_LBRACE))
      skipBalancedBraces();
    return;
  case TokenKind::TOK_FOR:
    // `for (init; cond; step)`: say what to write instead, and skip the
    // whole loop so its pieces don't each produce an error.
    if (peekNext().is(TokenKind::TOK_LPAREN)) {
      error(tok_.range(), "C-style 'for' is not supported; write "
                          "'for name in ...' or use 'while'");
      skipUnsupported();
      return;
    }
    break;
  case TokenKind::TOK_IMPORT: // Top-level imports never get here.
    error(tok_.range(), "'import' is only allowed at the top level of a file");
    skipUnsupported();
    return;
  case TokenKind::TOK_CATCH:
    // `try` takes its `catch`; one here has no `try` before it.
    error(tok_.range(), "'catch' without a matching 'try'");
    skipUnsupported();
    return;
  default:
    break;
  }
  if (auto stmt = parseStatement())
    out.push_back(std::move(stmt));
  else
    synchronize(start);
}

// statement := function_def | extern_def | var_decl | return_stmt | if_stmt
//            | while_stmt | 'break' ';' | expr_or_assign
std::unique_ptr<Statement> Parser::parseStatement() {
  NestingGuard guard(depth_);
  if (tooDeep())
    return nullptr;
  SourceLocation loc = tok_.location();
  switch (tok_.kind()) {
  case TokenKind::TOK_DEFINE:
    return parseFunctionDef(loc, false);
  case TokenKind::TOK_EXTERN:
    consume();
    if (!check(TokenKind::TOK_DEFINE)) {
      error(tok_.range(), "expected 'def' after 'extern'");
      return nullptr;
    }
    return parseFunctionDef(loc, true);
  case TokenKind::TOK_FOR:
    return parseFor();
  case TokenKind::TOK_CASE:
    return parseCase();
  case TokenKind::TOK_TRY:
    return parseTry();
  case TokenKind::TOK_THROW: {
    // throw := 'throw' expr ';'
    consume();
    auto value = parseExpression();
    if (!value || !expect(TokenKind::TOK_SEMICOLON, "after 'throw'"))
      return nullptr;
    return make<ThrowStmt>(loc, std::move(value));
  }
  case TokenKind::TOK_RETURN:
    return parseReturn();
  case TokenKind::TOK_IF:
    return parseIf();
  case TokenKind::TOK_WHILE:
    return parseWhile();
  case TokenKind::TOK_BREAK:
    consume();
    if (!expect(TokenKind::TOK_SEMICOLON, "after 'break'"))
      return nullptr;
    return make<BreakStmt>(loc);
  case TokenKind::TOK_STATIC: {
    consume();
    DeclFlags flags = DeclFlags::Static;
    if (accept(TokenKind::TOK_CONST))
      flags = flags | DeclFlags::Const;
    return parseVarDecl(loc, flags);
  }
  case TokenKind::TOK_CONST:
    consume();
    return parseVarDecl(loc, DeclFlags::Const);
  case TokenKind::TOK_KEYWORDTYPE:
    // `float(x);` is a call-style cast, not a declaration.
    if (peekNext().is(TokenKind::TOK_LPAREN))
      return parseExprOrAssign();
    return parseVarDecl(loc, DeclFlags::None);
  default:
    return parseExprOrAssign();
  }
}

// function_def := 'def' IDENT '(' params ')' [ '->' type ] block
// extern_def   := 'extern' 'def' IDENT '(' params ')' [ '->' type ] ';'
// Without '->', a def's return type is "auto" (inferred later by semantic
// analysis) and an extern's is "void".
std::unique_ptr<Statement> Parser::parseFunctionDef(SourceLocation loc,
                                                    bool isExtern) {
  consume(); // 'def'
  if (!check(TokenKind::TOK_IDENTIFIER)) {
    error(tok_.range(), "expected function name after 'def'");
    return nullptr;
  }
  std::string name(consume().spelling());
  if (!expect(TokenKind::TOK_LPAREN, "after function name"))
    return nullptr;

  std::vector<FunctionDef::Param> params;
  if (!parseParams(params))
    return nullptr;

  std::unique_ptr<TypeExpr> returnType;
  if (accept(TokenKind::TOK_ARROW)) {
    returnType = parseType();
    if (!returnType)
      return nullptr;
  } else {
    returnType = make<TypeExpr>(loc, isExtern ? "void" : "auto");
  }

  StmtList body;
  if (isExtern) {
    if (!expect(TokenKind::TOK_SEMICOLON, "after extern declaration"))
      return nullptr;
  } else if (!parseBlock(body)) {
    return nullptr;
  }

  std::string externName = isExtern ? name : std::string();
  return make<FunctionDef>(loc, std::move(name), std::move(params),
                           std::move(returnType), std::move(body),
                           std::move(externName));
}

// params := [ type IDENT { ',' type IDENT } ] ')'
bool Parser::parseParams(std::vector<FunctionDef::Param> &params) {
  if (accept(TokenKind::TOK_RPAREN))
    return true;
  do {
    auto type = parseType();
    if (!type)
      return false;
    if (!check(TokenKind::TOK_IDENTIFIER)) {
      error(tok_.range(), "expected parameter name after type");
      return false;
    }
    params.push_back({std::string(consume().spelling()), std::move(type)});
  } while (accept(TokenKind::TOK_COMMA));
  return expect(TokenKind::TOK_RPAREN, "after parameter list");
}

// type      := base_type { '*' | '**' }                     e.g. int, float**
// base_type := TYPE_NAME [ '<' type_arg { ',' type_arg } '>' ]
//                                                 e.g. matrix<float, 3, 4>
// type_arg  := type | INTEGER     (every type comes before every dimension)
// `T*` becomes the internal TypeExpr `ptr<T>`. Casts pass allowPointer =
// false so `x as int * 2` stays a multiplication.
std::unique_ptr<TypeExpr> Parser::parseType(bool allowPointer) {
  NestingGuard guard(depth_);
  if (tooDeep())
    return nullptr;
  if (!check(TokenKind::TOK_KEYWORDTYPE)) {
    if (check(TokenKind::TOK_IDENTIFIER))
      error(tok_.range(),
            "unknown type name " + quoteForMessage(tok_.spelling()));
    else
      error(tok_.range(), "expected a type name");
    return nullptr;
  }
  Token nameTok = consume();
  std::vector<std::unique_ptr<TypeExpr>> args;
  std::vector<std::int64_t> dims;
  // After a bad dimension, skip to the closing '>' so the rest of the list
  // (`float` in `matrix<3, float>`) isn't read as the start of a declaration.
  auto skipTypeArgs = [&] {
    int open = 1;
    while (open > 0 && !check(TokenKind::TOK_EOF) &&
           !check(TokenKind::TOK_SEMICOLON) && !check(TokenKind::TOK_LBRACE) &&
           !check(TokenKind::TOK_RBRACE)) {
      if (check(TokenKind::TOK_LESS))
        ++open;
      else if (check(TokenKind::TOK_GREATER))
        --open;
      else if (check(TokenKind::TOK_SHR))
        open -= 2;
      consume();
    }
  };
  if (accept(TokenKind::TOK_LESS)) {
    do {
      // A dimension: `matrix<float, 3, 4>`. Which types take dimensions, and
      // how many, is checked by semantic analysis.
      if (check(TokenKind::TOK_INTEGER)) {
        Token dimTok = consume();
        if (args.empty()) {
          error(dimTok.range(), "expected a type before the dimensions");
          skipTypeArgs();
          return nullptr;
        }
        auto value = integerLiteralValue(dimTok.spelling());
        if (!value || *value == 0 || exceedsInt64(*value)) {
          error(dimTok.range(), "dimension " +
                                    quoteForMessage(dimTok.spelling()) +
                                    " must be a positive i64");
          skipTypeArgs();
          return nullptr;
        }
        dims.push_back(static_cast<std::int64_t>(*value));
        continue; // In a do-while, this jumps to the ',' check.
      }
      if (check(TokenKind::TOK_MINUS)) {
        error(tok_.range(), "dimensions must be positive");
        skipTypeArgs();
        return nullptr;
      }
      if (!dims.empty()) {
        error(tok_.range(), "type arguments must come before the dimensions");
        skipTypeArgs();
        return nullptr;
      }
      auto arg = parseType();
      if (!arg)
        return nullptr;
      args.push_back(std::move(arg));
    } while (accept(TokenKind::TOK_COMMA));

    if (check(TokenKind::TOK_SHR)) {
      // `matrix<matrix<float>>`: the lexer reads `>>` as one token. Use up
      // the first '>' here and leave the second for the outer type.
      SourceRange rest = tok_.range();
      rest.begin.offset += 1;
      rest.begin.column += 1;
      tok_ = Token(TokenKind::TOK_GREATER, rest, ">");
    } else if (!expect(TokenKind::TOK_GREATER, "to close the type arguments")) {
      return nullptr;
    }
  }
  auto type = make<TypeExpr>(nameTok.location(),
                             std::string(nameTok.spelling()), std::move(args),
                             std::move(dims));
  if (!allowPointer)
    return type;

  // Each '*' wraps the type one level deeper; count it toward the nesting
  // limit as parsePostfix() does, since later passes recurse over it.
  struct RestoreDepth {
    int &depth;
    int added = 0;
    ~RestoreDepth() { depth -= added; }
  } pointerDepth{depth_};
  auto wrap = [&] {
    std::vector<std::unique_ptr<TypeExpr>> inner;
    inner.push_back(std::move(type));
    type = make<TypeExpr>(nameTok.location(), "ptr", std::move(inner));
    ++depth_;
    ++pointerDepth.added;
  };
  for (;;) {
    if (accept(TokenKind::TOK_STARMULT)) {
      wrap();
    } else if (accept(TokenKind::TOK_STARSTAR)) { // `int**` is one token.
      wrap();
      wrap();
    } else {
      break;
    }
    if (tooDeep())
      return nullptr;
  }
  return type;
}

// block := '{' { statement } '}'
bool Parser::parseBlock(StmtList &body) {
  if (!expect(TokenKind::TOK_LBRACE, "to start a block"))
    return false;
  while (!check(TokenKind::TOK_RBRACE) && !check(TokenKind::TOK_EOF))
    parseStatementInto(body);
  return expect(TokenKind::TOK_RBRACE, "to close the block");
}

// var_decl := [ 'static' ] [ 'const' ] [ type ] IDENT [ '=' expr ] ';'
// The type may be left out only when there is an initializer: `const n = 4;`
std::unique_ptr<Statement> Parser::parseVarDecl(SourceLocation loc,
                                                DeclFlags flags) {
  std::unique_ptr<TypeExpr> type;
  if (check(TokenKind::TOK_KEYWORDTYPE)) {
    type = parseType();
    if (!type)
      return nullptr;
  }
  if (!check(TokenKind::TOK_IDENTIFIER)) {
    error(tok_.range(), "expected variable name");
    return nullptr;
  }
  Token nameTok = consume();

  std::unique_ptr<Expr> init;
  if (accept(TokenKind::TOK_ASSIGN)) {
    init = parseExpression();
    if (!init)
      return nullptr;
  }
  if (!type && !init) {
    error(nameTok.range(), "variable " + quoteForMessage(nameTok.spelling()) +
                               " needs a type or an initial value");
    return nullptr;
  }
  if (!expect(TokenKind::TOK_SEMICOLON, "after variable declaration"))
    return nullptr;
  return make<DeclareVar>(loc, std::string(nameTok.spelling()), std::move(type),
                          std::move(init), flags);
}

// return_stmt := 'return' [ expr ] ';'
std::unique_ptr<Statement> Parser::parseReturn() {
  SourceLocation loc = consume().location();
  std::unique_ptr<Expr> value;
  if (!check(TokenKind::TOK_SEMICOLON)) {
    value = parseExpression();
    if (!value)
      return nullptr;
  }
  if (!expect(TokenKind::TOK_SEMICOLON, "after return statement"))
    return nullptr;
  return make<ReturnStmt>(loc, std::move(value));
}
// for_stmt := 'for' IDENT 'in' expr block
std::unique_ptr<Statement> Parser::parseFor() {
  SourceLocation loc = consume().location();      // 'for'
  if (!check(TokenKind::TOK_IDENTIFIER)) {
    error(tok_.range(), "expected a loop variable after 'for'");
    return nullptr;
  }
  Token var = consume();
  if (!expect(TokenKind::TOK_IN, "after the loop variable"))
    return nullptr;
  auto iterable = parseExpression();               // e.g. a range or a matrix
  if (!iterable)
    return nullptr;
  StmtList body;
  if (!parseBlock(body))                           // reports a missing '{'
    return nullptr;
  return make<ForStmt>(loc, std::string(var.spelling()), std::move(iterable),
                       std::move(body));
}
// case_stmt := 'case' expr '{' { case_arm } [ 'else' block ] '}'
// case_arm  := expr { ',' expr } block
// No fallthrough: only the matching arm's block runs.
std::unique_ptr<Statement> Parser::parseCase() {
  SourceLocation loc = consume().location(); // 'case'
  auto subject = parseExpression();
  if (!subject)
    return nullptr;
  if (!expect(TokenKind::TOK_LBRACE, "after the value in 'case'"))
    return nullptr;

  std::vector<CaseArm> arms;
  StmtList elseBody;
  bool hasElse = false;
  bool reportedMisplacedElse = false;
  while (!check(TokenKind::TOK_RBRACE) && !check(TokenKind::TOK_EOF)) {
    if (check(TokenKind::TOK_ELSE)) {
      Token elseTok = consume();
      // A second `else` is parsed into a scratch body, so the first one
      // stays the one the node keeps.
      StmtList extra;
      if (hasElse)
        error(elseTok.range(), "a 'case' can have only one 'else'");
      if (!parseBlock(hasElse ? extra : elseBody))
        return nullptr;
      hasElse = true;
      continue;
    }
    // Arms after the `else` are still parsed, so the `case`'s closing `}`
    // is found and one mistake gives one error.
    if (hasElse && !reportedMisplacedElse) {
      error(tok_.range(), "'else' must be the last arm of a 'case'");
      reportedMisplacedElse = true;
    }

    CaseArm arm;
    SourceLocation armLoc = tok_.location();
    do {
      auto value = parseExpression();
      if (!value)
        return nullptr;
      arm.values.push_back(std::move(value));
    } while (accept(TokenKind::TOK_COMMA));
    if (!parseBlock(arm.body))
      return nullptr;
    arm.range = SourceRange{armLoc, prevEnd_};
    arms.push_back(std::move(arm));
  }

  if (!expect(TokenKind::TOK_RBRACE, "to close the 'case'"))
    return nullptr;
  return make<CaseStmt>(loc, std::move(subject), std::move(arms),
                        std::move(elseBody), hasElse);
}
// if_stmt := 'if' expr block [ 'else' ( if_stmt | block ) ]
// Parentheses around the condition are optional: they parse as a normal
// parenthesized expression.
std::unique_ptr<Statement> Parser::parseIf() {
  NestingGuard guard(depth_); // `else if` chains recurse here directly.
  if (tooDeep())
    return nullptr;
  SourceLocation loc = consume().location();
  auto condition = parseExpression();
  if (!condition)
    return nullptr;

  StmtList thenBody;
  StmtList elseBody;
  if (!parseBlock(thenBody))
    return nullptr;
  if (accept(TokenKind::TOK_ELSE)) {
    if (check(TokenKind::TOK_IF)) {
      auto elseIf = parseIf();
      if (!elseIf)
        return nullptr;
      elseBody.push_back(std::move(elseIf));
    } else if (!parseBlock(elseBody)) {
      return nullptr;
    }
  }
  return make<IfStmt>(loc, std::move(condition), std::move(thenBody),
                      std::move(elseBody));
}

// while_stmt := 'while' expr block
std::unique_ptr<Statement> Parser::parseWhile() {
  SourceLocation loc = consume().location();
  auto condition = parseExpression();
  if (!condition)
    return nullptr;
  StmtList body;
  if (!parseBlock(body))
    return nullptr;
  return make<WhileStmt>(loc, std::move(condition), std::move(body));
}

// try := 'try' block 'catch' [ IDENT ] block
std::unique_ptr<Statement> Parser::parseTry() {
  SourceLocation loc = consume().location();
  StmtList tryBody;
  if (!parseBlock(tryBody))
    return nullptr;
  if (!check(TokenKind::TOK_CATCH)) {
    error(tok_.range(), "expected 'catch' after the 'try' block");
    return nullptr;
  }
  consume();
  std::string variable;
  if (check(TokenKind::TOK_IDENTIFIER))
    variable = std::string(consume().spelling());
  StmtList catchBody;
  if (!parseBlock(catchBody))
    return nullptr;
  return make<TryStmt>(loc, std::move(tryBody), std::move(variable),
                       std::move(catchBody));
}

// expr_or_assign := expr [ assign_op expr ] ';'
// assign_op      := '=' | '+=' | '-=' | '*=' | '/=' | '%='
std::unique_ptr<Statement> Parser::parseExprOrAssign() {
  SourceLocation loc = tok_.location();
  auto expr = parseExpression();
  if (!expr)
    return nullptr;
  if (auto op = assignOp(tok_.kind())) {
    Token opTok = consume();
    bool isDeref = expr->kind() == NodeKind::UnaryExpr &&
                   static_cast<const UnaryExpr &>(*expr).op() == UnaryOp::Deref;
    if (expr->kind() != NodeKind::NameExpr && !isDeref) {
      error(opTok.range(), "left side of '" + std::string(opTok.spelling()) +
                               "' must be a variable or '*pointer'");
      return nullptr;
    }
    auto value = parseExpression();
    if (!value)
      return nullptr;
    if (!expect(TokenKind::TOK_SEMICOLON, "after assignment"))
      return nullptr;
    return make<AssignStmt>(loc, *op, std::move(expr), std::move(value));
  }
  if (!expect(TokenKind::TOK_SEMICOLON, "after expression"))
    return nullptr;
  return make<ExprStmt>(loc, std::move(expr));
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

// expr := 'not' expr | unary { binary_op unary }     (precedence climbing)
std::unique_ptr<Expr> Parser::parseExpression(int minPrecedence) {
  NestingGuard guard(depth_);
  if (tooDeep())
    return nullptr;
  std::unique_ptr<Expr> lhs;
  if (check(TokenKind::TOK_NOT) && minPrecedence <= kPrecNot) {
    SourceLocation loc = consume().location();
    auto operand = parseExpression(kPrecNot);
    if (!operand)
      return nullptr;
    lhs = make<UnaryExpr>(loc, UnaryOp::Not, std::move(operand));
  } else {
    lhs = parseUnary();
    if (!lhs)
      return nullptr;
  }

  while (auto info = currentBinaryOp()) {
    if (info->precedence < minPrecedence)
      break;
    SourceLocation start = lhs->range().begin; // `a + b` spans from `a`.
    for (int i = 0; i < info->tokenCount; ++i)
      consume();
    auto rhs = parseExpression(info->precedence + 1); // +1: left-associative.
    if (!rhs)
      return nullptr;
    lhs = make<BinaryExpr>(start, info->op, std::move(lhs), std::move(rhs));
  }
  return lhs;
}

std::optional<Parser::BinaryOpInfo> Parser::currentBinaryOp() {
  switch (tok_.kind()) {
  case TokenKind::TOK_OR:
    return BinaryOpInfo{BinaryOp::Or, kPrecOr, 1};
  case TokenKind::TOK_AND:
    return BinaryOpInfo{BinaryOp::And, kPrecAnd, 1};
  case TokenKind::TOK_EQUALEQUAL:
    return BinaryOpInfo{BinaryOp::Eq, kPrecCompare, 1};
  case TokenKind::TOK_NOTEQUAL:
    return BinaryOpInfo{BinaryOp::Ne, kPrecCompare, 1};
  case TokenKind::TOK_LESS:
    return BinaryOpInfo{BinaryOp::Lt, kPrecCompare, 1};
  case TokenKind::TOK_LESSEQUAL:
    return BinaryOpInfo{BinaryOp::Le, kPrecCompare, 1};
  case TokenKind::TOK_GREATER:
    return BinaryOpInfo{BinaryOp::Gt, kPrecCompare, 1};
  case TokenKind::TOK_GREATEREQUAL:
    return BinaryOpInfo{BinaryOp::Ge, kPrecCompare, 1};
  case TokenKind::TOK_IN:
    return BinaryOpInfo{BinaryOp::In, kPrecCompare, 1};
  case TokenKind::TOK_IS:
    if (peekNext().is(TokenKind::TOK_NOT))
      return BinaryOpInfo{BinaryOp::IsNot, kPrecCompare, 2};
    return BinaryOpInfo{BinaryOp::Is, kPrecCompare, 1};
  case TokenKind::TOK_NOT:
    if (peekNext().is(TokenKind::TOK_IN))
      return BinaryOpInfo{BinaryOp::NotIn, kPrecCompare, 2};
    return std::nullopt;
  case TokenKind::TOK_PIPE:
    return BinaryOpInfo{BinaryOp::BitOr, kPrecBitOr, 1};
  case TokenKind::TOK_CARET:
    return BinaryOpInfo{BinaryOp::BitXor, kPrecBitXor, 1};
  case TokenKind::TOK_AMP:
    return BinaryOpInfo{BinaryOp::BitAnd, kPrecBitAnd, 1};
  case TokenKind::TOK_SHL:
    return BinaryOpInfo{BinaryOp::Shl, kPrecShift, 1};
  case TokenKind::TOK_SHR:
    return BinaryOpInfo{BinaryOp::Shr, kPrecShift, 1};
  case TokenKind::TOK_PLUS:
    return BinaryOpInfo{BinaryOp::Add, kPrecAdditive, 1};
  case TokenKind::TOK_MINUS:
    return BinaryOpInfo{BinaryOp::Sub, kPrecAdditive, 1};
  case TokenKind::TOK_STARMULT:
    return BinaryOpInfo{BinaryOp::Mul, kPrecMultiplicative, 1};
  case TokenKind::TOK_SLASH:
    return BinaryOpInfo{BinaryOp::Div, kPrecMultiplicative, 1};
  case TokenKind::TOK_SLASHSLASH:
    return BinaryOpInfo{BinaryOp::FloorDiv, kPrecMultiplicative, 1};
  case TokenKind::TOK_PERCENT:
    return BinaryOpInfo{BinaryOp::Mod, kPrecMultiplicative, 1};
  case TokenKind::TOK_AT:
    return BinaryOpInfo{BinaryOp::MatMul, kPrecMultiplicative, 1};
  default:
    return std::nullopt;
  }
}

// pointer := ( '*' | '&' ) pointer | '**' pointer | postfix
// Binds tighter than power, so `*p ** 2` is `(*p) ** 2`. A prefix `**` can't
// be the power operator, so it means two dereferences: `**pp`.
std::unique_ptr<Expr> Parser::parsePointerPrefix() {
  SourceLocation loc = tok_.location();
  UnaryOp op = UnaryOp::Deref;
  bool doubleDereference = false;
  // & and *
  switch(tok_.kind()) {
    case MemoLang::TokenKind::TOK_AMP:
      op = UnaryOp::AddressOf;
      break;
    case MemoLang::TokenKind::TOK_STARMULT:
      break;
    case MemoLang::TokenKind::TOK_STARSTAR:
      doubleDereference = true;
      break;
    default:
      return parsePostfix();
  }
  consume();
  // raise the guard depth for pointers if found
  NestingGuard guard(depth_);
  std::optional<NestingGuard> innerguard;
  if (doubleDereference) {
    // Place it directly on innter guard class
    innerguard.emplace(depth_);
  }
  // case of *************************************************int ex;
  if (tooDeep()) {
    return nullptr;
  }
  auto operand = parsePointerPrefix();
  if (!operand) {
    return nullptr;
  }
  if (doubleDereference) {
    // Inner * means the preceeding token
    SourceLocation inner = loc;
    inner.offset++;
    inner.column++;
    operand = make<UnaryExpr>(inner, UnaryOp::Deref, std::move(operand));
  }
  return make<UnaryExpr>(loc, op, std::move(operand));
}

// unary := ( '-' | '+' | '~' | '++' | '--' ) unary | power
std::unique_ptr<Expr> Parser::parseUnary() {
  SourceLocation loc = tok_.location();
  UnaryOp op;
  switch (tok_.kind()) {
  case TokenKind::TOK_MINUS:
    consume();
    // -9223372036854775808 fits in int64 but 9223372036854775808 doesn't,
    // so this one literal has to be negated while parsing. Postfix operators
    // (`as float`, ...) still apply to it. Before `**` it isn't folded:
    // -x ** y means -(x ** y), and 9223372036854775808 ** y is out of range.
    if (check(TokenKind::TOK_INTEGER) &&
        tok_.spelling() == "9223372036854775808" &&
        !peekNext().is(TokenKind::TOK_STARSTAR)) {
      consume();
      return parsePostfix(make<IntegerLiteral>(
          loc, std::numeric_limits<std::int64_t>::min()));
    }
    // Any larger literal is a u64, and negating it would wrap around.
    if (check(TokenKind::TOK_INTEGER) &&
        !peekNext().is(TokenKind::TOK_STARSTAR) &&
        integerLiteralIsU64(tok_.spelling()))
      error(tok_.range(), "integer literal " + quoteForMessage(tok_.spelling()) +
                              " is too large to negate");
    op = UnaryOp::Neg;
    break;
  case TokenKind::TOK_PLUS: {
    consume();
    NestingGuard guard(depth_);
    if (tooDeep())
      return nullptr;
    return parseUnary(); // Unary plus does nothing.
  }
  case TokenKind::TOK_TILDE:
    consume();
    op = UnaryOp::Inv;
    break;
  case TokenKind::TOK_PLUSPLUSINC:
    consume();
    op = UnaryOp::PreInc;
    break;
  case TokenKind::TOK_MINUSMINUSDEC:
    consume();
    op = UnaryOp::PreDec;
    break;
  default:
    return parsePower();
  }
  NestingGuard guard(depth_);
  if (tooDeep())
    return nullptr;
  auto operand = parseUnary();
  if (!operand)
    return nullptr;
  return make<UnaryExpr>(loc, op, std::move(operand));
}

// power := pointer [ '**' unary ]      Right-associative; -2**2 is -(2**2).
std::unique_ptr<Expr> Parser::parsePower() {
  auto base = parsePointerPrefix();
  if (!base || !check(TokenKind::TOK_STARSTAR))
    return base;
  SourceLocation start = base->range().begin;
  consume(); // '**'
  NestingGuard guard(
      depth_); // `a ** b ** c ...` recurses through the exponent.
  if (tooDeep())
    return nullptr;
  auto exponent = parseUnary();
  if (!exponent)
    return nullptr;
  return make<BinaryExpr>(start, BinaryOp::Pow, std::move(base),
                          std::move(exponent));
}

// postfix := primary { '(' args ')' | 'as' type | '++' | '--' }
// If `primary` is given, it is used instead of parsing one.
std::unique_ptr<Expr> Parser::parsePostfix(std::unique_ptr<Expr> primary) {
  auto expr = primary ? std::move(primary) : parsePrimary();
  // Each postfix operation wraps the expression one level deeper. This is a
  // loop, not recursion, so NestingGuard doesn't see it; count each one toward
  // the nesting limit anyway, because later passes (semantic analysis, the
  // AST printer) walk these trees recursively. Added 2026-11-12.
  struct RestoreDepth {
    int &depth;
    int added = 0;
    ~RestoreDepth() { depth -= added; }
  } postfixDepth{depth_};
  while (expr) {
    // `f(x)`, `x as T` and `x++` span from the start of `f` / `x`.
    SourceLocation start = expr->range().begin;
    if (accept(TokenKind::TOK_LPAREN)) {
      expr = parseCallArgs(std::move(expr), start);
    } else if (accept(TokenKind::TOK_AS)) {
      auto target = parseType(/*allowPointer=*/false);
      if (!target)
        return nullptr;
      expr = make<CastExpr>(start, std::move(expr), std::move(target));
    } else if (accept(TokenKind::TOK_PLUSPLUSINC)) {
      expr = make<UnaryExpr>(start, UnaryOp::PostInc, std::move(expr));
    } else if (accept(TokenKind::TOK_MINUSMINUSDEC)) {
      expr = make<UnaryExpr>(start, UnaryOp::PostDec, std::move(expr));
    } else {
      break;
    }
    ++depth_;
    ++postfixDepth.added;
    if (tooDeep())
      return nullptr;
  }
  return expr;
}

// args := [ arg { ',' arg } ] ')'      arg := [ IDENT '=' ] expr
// Named arguments must come after all positional ones.
std::unique_ptr<Expr> Parser::parseCallArgs(std::unique_ptr<Expr> callee,
                                            SourceLocation loc) {
  std::vector<std::unique_ptr<Expr>> args;
  std::vector<std::string> names;
  bool anyNamed = false;
  if (!check(TokenKind::TOK_RPAREN)) {
    do {
      std::string name;
      if (check(TokenKind::TOK_IDENTIFIER) &&
          peekNext().is(TokenKind::TOK_ASSIGN)) {
        name = std::string(consume().spelling());
        consume(); // '='
        anyNamed = true;
      } else if (anyNamed) {
        error(tok_.range(),
              "positional argument can't follow a named argument");
        return nullptr;
      }
      auto arg = parseExpression();
      if (!arg)
        return nullptr;
      args.push_back(std::move(arg));
      names.push_back(std::move(name));
    } while (accept(TokenKind::TOK_COMMA));
  }
  if (!expect(TokenKind::TOK_RPAREN, "after call arguments"))
    return nullptr;
  if (!anyNamed)
    names.clear();
  return make<CallExpr>(loc, std::move(callee), std::move(args),
                        std::vector<std::unique_ptr<TypeExpr>>{},
                        std::move(names));
}

// primary := INTEGER | FLOAT | STRING | 'true' | 'false' | IDENT
//          | '(' expr ')' | type '(' expr ')' | 'sizeof' '(' type ')'
std::unique_ptr<Expr> Parser::parsePrimary() {
  SourceLocation loc = tok_.location();
  switch (tok_.kind()) {
  case TokenKind::TOK_INTEGER:
    return parseIntegerLiteral(consume());
  case TokenKind::TOK_FLOAT:
    return parseFloatLiteral(consume());
  case TokenKind::TOK_STRING:
    return make<StringLiteral>(loc, std::string(consume().spelling()));
  case TokenKind::TOK_FSTRING:
    return parseInterpolated(consume());
  case TokenKind::TOK_TRUE:
    consume();
    return make<BooleanLiteral>(loc, true);
  case TokenKind::TOK_FALSE:
    consume();
    return make<BooleanLiteral>(loc, false);
  case TokenKind::TOK_IDENTIFIER:
    return make<NameExpr>(loc, std::string(consume().spelling()));
  case TokenKind::TOK_LPAREN: {
    consume();
    auto inner = parseExpression();
    if (!inner ||
        !expect(TokenKind::TOK_RPAREN, "to close the parenthesized expression"))
      return nullptr;
    return inner;
  }
  case TokenKind::TOK_KEYWORDTYPE: {
    // Call-style cast: `float(x)` means `x as float`.
    auto target = parseType(/*allowPointer=*/false);
    if (!target)
      return nullptr;
    if (!expect(TokenKind::TOK_LPAREN, "after type name in a cast"))
      return nullptr;
    auto value = parseExpression();
    if (!value || !expect(TokenKind::TOK_RPAREN, "after the value being cast"))
      return nullptr;
    return make<CastExpr>(loc, std::move(value), std::move(target));
  }
  case TokenKind::TOK_SIZEOF: {
    // `sizeof(T)` takes a type, pointers included: sizeof(int*).
    consume();
    if (!check(TokenKind::TOK_LPAREN)) {
      error(tok_.range(), "expected '(' after 'sizeof'");
      // `sizeof int`: skip the type too, or the statement parser would take
      // it for the start of a declaration and report a second error.
      if (check(TokenKind::TOK_KEYWORDTYPE))
        parseType();
      return nullptr;
    }
    consume();
    auto target = parseType();
    if (!target || !expect(TokenKind::TOK_RPAREN, "after the type in 'sizeof'"))
      return nullptr;
    return make<SizeOfExpr>(loc, std::move(target));
  }
  case TokenKind::TOK_NONE:
  case TokenKind::TOK_NULLPTR: // Another spelling of `none` (2026-11-30).
    consume();
    return make<NoneLiteral>(loc);
  case TokenKind::UNKNOWN_TOKEN_SYNTAX_ERROR:
    consume(); // The lexer already reported it.
    return nullptr;
  default:
    error(tok_.range(), "expected an expression");
    return nullptr;
  }
}

bool Parser::integerLiteralIsU64(std::string_view spelling) {
  auto value = integerLiteralValue(spelling);
  return value && exceedsInt64(*value);
}

std::unique_ptr<Expr> Parser::parseIntegerLiteral(const Token &tok) {
  auto value = integerLiteralValue(tok.spelling());
  if (!value) {
    error(tok.range(), "integer literal " + quoteForMessage(tok.spelling()) +
                           " is too large for u64");
    return nullptr;
  }
  return make<IntegerLiteral>(tok.location(), static_cast<std::int64_t>(*value),
                              /*isByte=*/false, exceedsInt64(*value));
}

// f"a{x}b{y:.2f}" -> parts {"a", x}, {"b", y, ".2f"}. The lexer already
// checked the structure (Lexer::lexFString), so here every '}' outside an
// expression is the first of a `}}` pair and every '{' either starts `{{` or
// has a matching '}'. Each expression is parsed from its own slice of the
// file, so its tokens and errors point at the right column.
std::unique_ptr<Expr> Parser::parseInterpolated(const Token &tok) {
  SourceLocation loc = tok.location();
  std::string_view raw = tok.spelling(); // f"..."
  std::vector<StringPart> parts;
  std::string literal;
  bool failed = false;
  std::size_t end = raw.size() - 1; // The closing quote.
  for (std::size_t i = 2; i < end;) {
    char c = raw[i];
    if (c == '\\') {
      switch (raw[i + 1]) {
      case 'n': literal += '\n'; break;
      case 't': literal += '\t'; break;
      case 'r': literal += '\r'; break;
      case '0': literal += '\0'; break;
      default: literal += raw[i + 1]; break; // '\\' and '"'.
      }
      i += 2;
      continue;
    }
    if (c == '}' || (c == '{' && raw[i + 1] == '{')) {
      literal += c; // `}}` or `{{`.
      i += 2;
      continue;
    }
    if (c != '{') {
      literal += c;
      ++i;
      continue;
    }
    std::size_t close = raw.find('}', i + 1);
    std::string_view inside = raw.substr(i + 1, close - i - 1);
    std::size_t colon = inside.find(':');
    auto offset = [&](std::size_t index) {
      return loc.offset + static_cast<std::uint32_t>(index);
    };
    std::string_view expression = inside.substr(0, colon);
    if (expression.find_first_not_of(" \t") == std::string_view::npos) {
      const SourceManager &sources = diags_.sources();
      error({sources.locationAt(loc.file, offset(i)),
             sources.locationAt(loc.file, offset(close + 1))},
            "empty '{}' in an interpolated string; write '{{' and '}}' for "
            "literal braces");
      failed = true;
      i = close + 1;
      continue;
    }
    StringPart part;
    part.literal = std::move(literal);
    literal.clear();
    if (colon != std::string_view::npos)
      part.spec = std::string(inside.substr(colon + 1));
    Lexer lexer(diags_.sources(), diags_, loc.file, offset(i + 1),
                offset(colon == std::string_view::npos ? close
                                                       : i + 1 + colon));
    Parser parser(lexer, diags_);
    parser.depth_ = depth_; // The expression is nested inside this one.
    part.value = parser.parseEmbeddedExpression();
    if (!part.value)
      failed = true;
    parts.push_back(std::move(part));
    i = close + 1;
  }
  if (!literal.empty() || parts.empty())
    parts.push_back(StringPart{std::move(literal), nullptr, {}});
  if (failed)
    return nullptr; // Already reported.
  return make<InterpolatedString>(loc, std::move(parts));
}

std::unique_ptr<Expr> Parser::parseFloatLiteral(const Token &tok) {
  std::string text(tok.spelling());
  bool isF32 = !text.empty() && text.back() == 'f';
  if (isF32)
    text.pop_back();
  // std::from_chars, unlike strtod, ignores the C locale (which may use ',').
  double value = 0.0;
  auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(),
                                   value, std::chars_format::general);
  if (ec == std::errc::result_out_of_range && !floatLiteralOverflows(text)) {
    value = 0.0; // Too small to represent: rounds to zero, like strtod.
    ec = std::errc();
  }
  if (ec != std::errc() || end != text.data() + text.size()) {
    error(tok.range(), "floating-point literal " +
                           quoteForMessage(tok.spelling()) +
                           " is out of range");
    return nullptr;
  }
  return make<FloatLiteral>(tok.location(), value, isF32);
}

} // namespace MemoLang
