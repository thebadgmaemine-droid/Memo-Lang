#ifndef PARSER_H_
#define PARSER_H_
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "AST/AST.h"
#include "Lex/TokenSource.h"
#include "Lex/token.h"
#include "Support/Compiler.h"
namespace MemoLang {
class DiagnosticEngine;
/* Reviewing 17/10/2026 */

// Recursive-descent parser; binary operators use precedence climbing.
// The grammar is written out in docs/STATUS.md.
//
// On a syntax error the parser reports it, skips to the next statement
// boundary and keeps going, so one run reports as many errors as possible.
// The returned Module then holds every statement that did parse.
class Parser {
public:
  // Each level of nesting (parentheses, blocks, prefix operators, type
  // arguments, ...) uses a few stack frames. Past this depth the parser
  // reports an error and stops parsing the file, instead of risking a
  // stack overflow (clang treats its bracket-depth limit the same way).
  static constexpr int kMaxNestingDepth = 256;
  // Reads from `tokens`: the Lexer, or a MacroExpander wrapping it.
  Parser(TokenSource &tokens MEMOLANG_LIFETIMEBOUND, DiagnosticEngine &diags MEMOLANG_LIFETIMEBOUND);

  [[nodiscard]] Module parseModule(std::string name);

  // Parses one expression that must use up all the input. Used for the
  // `{expression}` parts of an interpolated string, each read by a Lexer
  // limited to that part. Null on errors (already reported).
  [[nodiscard]] std::unique_ptr<Expr> parseEmbeddedExpression();

private:
  using StmtList = std::vector<std::unique_ptr<Statement>>;

  // Creates a node whose range runs from `begin` to the end of the last
  // consumed token (defined in parser.cpp).
  template <typename T, typename... Args>
  std::unique_ptr<T> make(SourceLocation begin, Args &&...args);

  struct BinaryOpInfo {
    BinaryOp op;
    int precedence;
    int tokenCount; // 2 for `is not` and `not in`.
  };
  // Token stream
  [[nodiscard]] const Token &peekNext() MEMOLANG_LIFETIMEBOUND;
  Token pull(); // The next token from tokens_ (see parser.cpp).
  Token consume();
  [[nodiscard]] bool check(TokenKind kind) const noexcept {
    return tok_.is(kind);
  }
  bool accept(TokenKind kind);
  bool expect(TokenKind kind, std::string_view context);
  void error(SourceRange range, std::string message);
  bool tooDeep();

  // Error recovery
  // Recovers from a run-time/compile error and sends the diagnostic info to the Diagnostics
  // This error recovery only includes ; and braces error
  void synchronize(std::uint32_t statementStart);
  void skipBalancedBraces();
  void skipUnsupported();

  // Statements
  // import := 'import' ( STRING | IDENT ) ';'   (top level only)
  void parseImport(Module &module);
  void parseStatementInto(StmtList &out);
  std::unique_ptr<Statement> parseStatement();
  std::unique_ptr<Statement> parseFunctionDef(SourceLocation loc,
                                              bool isExtern);
  bool parseParams(std::vector<FunctionDef::Param> &params);
  // allowPointer = false in casts, so `x as int * 2` is a multiplication.
  std::unique_ptr<TypeExpr> parseType(bool allowPointer = true);
  bool parseBlock(StmtList &body);
  std::unique_ptr<Statement> parseVarDecl(SourceLocation loc, DeclFlags flags);
  std::unique_ptr<Statement> parseReturn();
  std::unique_ptr<Statement> parseIf();
  std::unique_ptr<Statement> parseWhile();
  std::unique_ptr<Statement> parseCase();
  std::unique_ptr<Statement> parseFor();
  std::unique_ptr<Statement> parseTry();
  std::unique_ptr<Statement> parseExprOrAssign();


  // Expressions
  std::unique_ptr<Expr> parseExpression(int minPrecedence = 1);
  std::optional<BinaryOpInfo> currentBinaryOp();
  std::unique_ptr<Expr> parseUnary();
  std::unique_ptr<Expr> parsePower();
  std::unique_ptr<Expr> parsePostfix(std::unique_ptr<Expr> primary = nullptr);
  std::unique_ptr<Expr> parsePrimary();
  std::unique_ptr<Expr> parseCallArgs(std::unique_ptr<Expr> callee,
                                      SourceLocation loc);
  std::unique_ptr<Expr> parseIntegerLiteral(const Token &tok);
  // True for a literal past int64's range (it's a u64).
  static bool integerLiteralIsU64(std::string_view spelling);
  std::unique_ptr<Expr> parseFloatLiteral(const Token &tok);
  // Splits an f"..." token into literal text and parsed `{expr}` parts.
  std::unique_ptr<Expr> parseInterpolated(const Token &tok);
  std::unique_ptr<Expr> parsePointerPrefix();
  TokenSource &tokens_;
  DiagnosticEngine &diags_;
  Token tok_;                 // Current token.
  std::optional<Token> next_; // One token of lookahead, filled by peekNext().
  SourceLocation prevEnd_{};  // End of the last consumed token.
  std::optional<std::uint32_t> lastErrorOffset_;
  int depth_ = 0; // Current nesting depth; see kMaxNestingDepth.
  bool stopped_ =
      false; // Set after a fatal error; the rest of the file reads as EOF.
};
}

#endif // PARSER_H_
