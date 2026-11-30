# Changelog

All notable changes to MemoLang. Versions follow `project(VERSION ...)` in
`CMakeLists.txt`; each release gets a git tag (`v0.1.0`, ...).

## [Unreleased]

### Fixed (2026-11-30)
- Compiled code no longer keeps every string it makes until the program
  ends (a loop building 2M f-strings peaked at 331 MB; now 4 MB). Strings the
  runtime makes are reference-counted by the variables holding them
  (`memolang_rt_str_retain` / `_release`, ignored for literals), and each
  statement that may make or drop strings is bracketed by
  `memolang_rt_str_mark` / `_sweep`, which frees what no variable took;
  loops also sweep before each test of their condition. A string dropped
  while an enclosing expression may still be using it (`g + f()` where `f`
  reassigns `g`) waits for that expression's statement. Pure string churn is
  about 40% slower at -O2 (0.39 s -> 0.55 s for 2M iterations); code without
  strings is unchanged.
- `nullptr` was a keyword the parser rejected ("expected an expression"); it
  is now another spelling of `none`.

### Added (2026-11-30)
- `MemoLang --print-link-file`: the path of a response file with the link
  arguments, each quoted. `c++ prog.o $(MemoLang --print-link-flags)` breaks
  when the build path has spaces (the shell splits the output);
  `c++ prog.o @"$(MemoLang --print-link-file)" -o prog` doesn't.
- `native/<name>` tests: every `tests/run/*.memo` program is also compiled
  with `-c`, linked through the response file and run, and must give the
  interpreter's `expect-result` / `expect-runtime-error`
  (`tests/native.cmake`; LLVM builds only).
- Tests: `run/nullptr`, `run/string_lifetimes`.

### Added (2026-11-29, later)
- `try { } catch e { }` / `catch { }` and `throw message;` (a str). In the
  interpreter a C++ exception that releases every scope it leaves; in
  compiled code a pending-exception flag checked after each call to a
  MemoLang function (`memolang_rt_throw`, `_pending`, `_take_exception`,
  `_check_uncaught`), with cleanups for scopes and for matrices that
  half-done expressions hold. Uncaught: "uncaught exception: <message>".
  Built-in run-time errors are not catchable.
- Static locals: `static` inside a function is one variable for every call,
  initialized on first use; its address may leave the function, a static
  matrix is never consumed and is freed at the end.
- Escape checks across calls: function summaries of kept / returned pointer
  parameters (worked out after the whole module), and `*pp = &x` where `pp`
  may lead outside the function.
- Tests: `ast/exceptions`, `errors/exceptions`, `check/exceptions`,
  `check/exceptions_consume`, `check/pointer_escapes_calls`,
  `check/static_locals`, `run/exceptions`, `run/exceptions_temporaries`,
  `run/exception_uncaught`, `run/static_locals`; `run/pointer_dangling`
  removed (now a compile error).

### Changed (2026-11-29, imports)
- Import cycles are errors: "import cycle: a.memo -> b.memo -> a.memo",
  reported at the import that closes the cycle (they used to be skipped
  silently, and module-level code could then run before what it needed).
  A file imported twice without a cycle is still merged once. Loaded file
  names use `/` throughout.
- Decided, unchanged for now: macros stay file-local; no namespaces or
  `import x as y`.
- The test runner reads `expect-error` comments in imported helper files
  too. Test: `errors/import_cycles`; `run/imports` no longer imports itself
  back.

### Fixed (2026-11-29, later)
- Build broken by 2907f3c ("Nullptr"): `NoneLiteral` restored as an
  expression node kind with a forward declaration and `clone()`.
- The interpreter now releases a call's frame when an exception leaves it.

### Added (2026-11-29)
- `for i in range(...)` and `case x { 1, 2 { } else { } }` through every
  stage (sema, destructive analysis, interpreter, codegen). Built-in
  `range(n)`, `range(a, b)`, `range(a, b, step)`, usable only in `for` and
  with `in`; the range is evaluated once, the loop variable is fresh each
  iteration, and the loop stops before its counter would overflow. `case`
  takes an integer, bool or str subject and constant, non-duplicate values.
- `none`, the null pointer (type `none`: converts to and compares with any
  pointer). The null-dereference message is now "dereferencing a null pointer
  (none, or a pointer never given a value)".
- `is` / `is not` (pointer identity, `p is none`) and `in` / `not in`
  (`x in range(a, b, step)`).
- Matrix shapes are enforced at run time too: a matrix whose shape was only
  known when running must fit the shaped type it is stored into ("a 3x3
  matrix doesn't fit 'matrix<float, 2, 2>'"), in the interpreter and in
  compiled code (`memolang_rt_check_shape`).
- Indirect escapes are compile errors: `q = &x; return q;` and storing such
  a pointer into a global, through pointer chains, branches and loops.
- Tests: `check/for_case`, `check/for_case_consume`, `check/matrix_shapes`,
  `check/pointer_escapes`, `run/for_case`, `run/matrix_shapes`,
  `run/matrix_shape_mismatch`; `check/for_case_unsupported` removed;
  `run/pointer_dangling` now escapes through a parameter (sema catches the
  old form).

### Fixed (2026-11-29)
- `copy(a) - copy(b)` on unshaped matrices got a random shape in MSVC
  Release builds: `return a ? a : b;` on `std::optional` was miscompiled
  when inlined (`mergeDimension`, now written with `if`).
- Matrix types print as written: `matrix<float>`, `matrix<float, 2, 3>`
  (472fd7b left `matrix<float,`).

### Added (2026-11-28)
- `==` / `!=` on matrices: equal means the same element type, shape and
  values (elements compare as floats, so NaN is unequal; different shapes are
  unequal, not an error). Neither matrix is consumed. Ordering (`<`, ...) and
  comparing a matrix with a number stay errors. Sema used to accept `m == m`
  although neither the interpreter nor compiled code could run it. New
  `Runtime::matequal` and `memolang_rt_matrix_equal`. Tests:
  `tests/check/matrix_equal`, `tests/run/matrix_equal`.
- A function that returns a value must return one on every path: falling
  off the end used to return 0 in compiled code and nothing in the
  interpreter. A path ends with `return` or a `while true` with no `break`;
  other conditions count as possibly false. Test: `tests/check/missing_return`.

### Added (2026-11-28)
- Interpolated strings: `f"x = {x}, mean = {m:.2f}, {{braces}}"`. A new
  `TOK_FSTRING` token; the parser parses each `{expr}` from its own slice of
  the file, so errors point at the right column. Values may be integers,
  floats, bools or strings; floats take `.N` / `.Nf` (N decimals, up to 20).
  The interpreter and code generation format through the same functions
  (`runtime::formatInt/formatFloat/formatBool`, and
  `memolang_rt_{int,float,bool}_to_str` for compiled code), so both give the
  same text. Floats print like "main() returned" (`%.10g`).
- `import "lib.memo";` and `import lib;` (top level). The driver loads each
  imported file once, relative to the importing file, and merges its
  top-level code in front of the importing module (`Driver/ModuleLoader`),
  so every later stage sees one module. Import cycles are harmless.
  Diagnostics print the file each location belongs to; the lexer lexes any
  file of the SourceManager.
- Integer constants passed as call arguments must fit the parameter type
  (`f(300)` for a `u8` parameter), like declarations, assignments and returns.
- Tests: `tokens/fstring`, `ast/fstring_import`, `errors/fstring`,
  `check/fstring_errors`, `run/fstring`, `run/imports` (helpers in
  `tests/run/imports/`), more cases in `check/constant_range`.

### Fixed (2026-11-28)
- The int/float-to-string runtime functions from be73f1f didn't compile
  (declaration and definition disagreed, two different `cStringPart` types,
  `"&lld"` format strings, buffers never freed). Replaced, and the
  `emitToString` condition that rejected every value is rewritten.
- `errors/syntax`: an `import` inside a function now says "only allowed at
  the top level of a file".

### Fixed (2026-11-27)
- An integer constant stored in a variable must fit its type, as a returned
  constant already had to: `i8 x = 1000;` and `x = 1000;` are errors instead
  of silently storing -24. `300 as i8` still asks for the wrap, and `+=` and
  other arithmetic still wrap. Test: `tests/check/constant_range`.
- Code generation for interpolated strings compiles again (the LLVM CI job
  failed): machine-specific `<llvm-21/...>` / `<llvm-23/...>` includes
  replaced, declarations and definitions match, and `emitToString` is
  implemented for `str` values (other types report "not supported yet").
- `tests/check/sema_errors` matches the shorter "can't be used as a value"
  message.

### Added (2026-11-25)
- Macros: `macro name(params) { body }` and `macro name { body }`, used as
  `name!(args)` / `name!`. A new token stage, `MacroExpander`
  (`Include/Macro`), sits between the lexer and the parser, which now reads
  from a `TokenSource`. Arguments expand before substitution; self-use,
  nesting past 256 levels and expansions over 1M tokens are errors, with an
  "in the expansion of" note for each enclosing macro.
- `--dump-expanded` prints the tokens after macro expansion.
- `!` lexes as `TOK_BANG`; a `!` outside a macro use is still an error.
- Tests: `tests/run/macros`, `tests/errors/macros`.

### Added (2026-11-23)
- Pointers run: the interpreter and code generation support `&x`, `*p`,
  `*p = v`, `*p op= v`, `(*p)++` / `--(*p)` and pointer `==` / `!=`.
  Following a pointer that was never given a value is a run-time error in
  both; following one to a variable that no longer exists is a run-time
  error in the interpreter.
- `sizeof(T)` (new keyword and `SizeOfExpr` node): the size in bytes as an
  `int`, the same in sema, the interpreter and compiled code.
- Tests: `tests/run/pointers`, `pointer_null`, `pointer_dangling`; more cases
  in the pointer `ast`, `tokens`, `errors` and `check` tests.

### Changed (2026-11-23)
- Destructive reads never consume a variable whose address is taken, or
  `*p`: a pointer may still read the matrix. Benchmark numbers are unchanged.
- Interpreter variables live in scope-owned cells (`Interpreter::Cell`).
- Removed the placeholder `UnaryOp::SizeOf` and the unused `NodeKind::Pointer`.

### Added (2026-11-21)
- Pointers, parsing and type checking only: `T*` types (`int*`, `float**`,
  `matrix<float>*`), `&x` and `*p` / `**pp` in expressions, and assignment
  through `*p`. Pointer prefixes bind tighter than `**`, so `*p ** 2` is
  `(*p) ** 2`. Casts take no `*` suffix, so `x as int * 2` is unchanged.
- Semantic checks: `&` needs a non-const variable or `*p`; `*` needs a
  pointer; pointers allow only `==` / `!=`; `void*` is an error; returning
  `&local` or storing it in a global is an error.
- Tests: `tests/{ast,tokens,errors}/pointers`, `tests/check/pointers_ok`,
  `tests/check/pointer_errors`.

### Changed (2026-11-21)
- The assignment error for an invalid left side now says "must be a variable
  or '*pointer'".
- The interpreter stops with an error, not a crash, on assignment through a
  pointer. It doesn't run pointer programs yet; neither does codegen.

### Added (2026-11-12, later)
- Programs can run: an interpreter (`Include/Interp/`) and a CPU matrix
  runtime (`Include/Runtime/`) that counts allocations, frees and peak memory.
  `MemoLang --run`, `--run --no-destructive` and `--compare` run `main()` with
  destructive reads, without them (C++/Rust-style freeing at scope end), or
  both side by side.
- `benchmarks/`: four workloads, and `MemoLangTests membench`, which prints
  their peak memory, allocations and time in both modes.
- `MemoLangTests bench`: compile time per stage.
- `membench --save` records the results in `docs/results/` (a dated Markdown
  report, and a line per measurement in `membench.csv`) with the CPU,
  compiler and build type.
- `benchmarks/cpp/`: the four workloads in native C++ (plain, and with every
  matrix freed by hand), measured by `membench` next to MemoLang.
- `tests/run/`: interpreter tests; each program runs in both modes and must
  give the same result and free every matrix. The benchmarks are checked the
  same way. 27 tests in total.

### Added (2026-11-12)
- Semantic analysis (`Include/Semantics/sema.cpp`): name resolution, type
  checking, `auto` return types inferred from `return`, named arguments, and
  the built-in `copy(x)`. Runs after parsing in the compiler.
- Types (`Include/Types/Typecontext.cpp`): Error, Auto, Void, Bool, Int, Float,
  Str, Matrix (element type and optional shape) and Function, interned by
  TypeContext.
- Destructive-read analysis (`Include/Analysis/destructive.cpp`): matrices are
  consumed by `@`, calls, moves and `return`; use after consume is an error,
  including after an `if` branch or an earlier loop iteration. Gives the
  consume flags for each `@`.
- Every AST node has a full source range, so errors underline the expression.
- Driver options `--dump-symbols` and `--parse-only`.
- Tests in `tests/check/` through the whole front-end; stress cases through
  the analyses; fuzzing through every stage.

### Changed (2026-11-12)
- Merged master's 2026-11-09 commits (Clang 23 presets, `.clangd`).
- One scope design (`Semantics/Scope.h`); the second `sema::Scope` class was
  removed.
- Types no longer depend on LLVM (one allocator: `std::unique_ptr`). The
  declared-but-unimplemented records, aliases, modules and generic
  instantiation API was removed; it's in git history (5281e16).
- Postfix chains (`x as int as int ...`) count toward the nesting limit.
- No hard-coded `C:/dev/llvm` in `CMakeLists.txt` or `CMakePresets.json`; put
  `LLVM_DIR` in your own `CMakeUserPresets.json` (now ignored by git).
- Analysis code moved to `Include/Analysis/` (the empty `Include/Analyzer/`
  files were removed). Report drafts moved to `docs/reports/drafts/` and
  legacy notes to `docs/legacy/`.
- `examples/matmul_chain.memo` uses `copy(m)` in its loop: the new analysis
  found it used `m` after consuming it.

### Fixed (2026-11-12)
- Long `a + b + c + ...` chains overflowed the stack in the analyses; they
  are now walked with a loop.
- Loop analysis was exponential in the nesting depth; results are cached.

### Added
- Test suite (`tests/`): expected-output tests for the parser and lexer,
  `# expect-error` tests for diagnostics, stress and fuzz tests. See docs/STATUS.md.
- Nesting limit (`Parser::kMaxNestingDepth` = 256). Deeper input gets one error
  and parsing stops, instead of the program crashing with a stack overflow.
- The front-end builds as the `MemoLangFrontend` library, shared by the
  compiler and the test runner.

### Changed
- Executables get an 8 MB stack on Windows (the default is 1 MB, which Debug
  builds used up before reaching the nesting limit).
- The module is named after the input file's stem instead of its full path.

### Fixed
- Unused-variable warnings in Release builds from assert-only loops in `AST.h`.
- Mismatches left over from the old LLVM/Kaleidoscope driver:
  - `CMakePresets.json` used the "Visual Studio 17 2022" generator, so opening
    the project in Visual Studio 2026 failed (MSB8020, v143 toolset not found).
    It now uses Ninja, which works with Visual Studio 2022 and 2026.
  - `Include/IR/-IRBuilder.h` (LLVM codegen interface) didn't compile:
    `namespace memo-lang`, constructor name not matching the class, no return
    type on `emit`, missing `;`, undeclared types. Now valid C++ in `MemoLang`.
  - Removed `Include/CMakeLists.txt`, an unused old build file that defined a
    second `MemoLang` target from the old `main.cpp` and required LLVM.
  - The include path now gets only folders under `Include/`, not files.

## [0.1.0] - 2026-10-14

First version of the rewritten front-end (namespace `MemoLang`).

### Added
- Source locations and `SourceManager` (offset → line/column, line text).
- Diagnostics: `Diagnostic` and `DiagnosticEngine`. Prints clang-style messages
  with the source line and a caret, an error limit, and a summary count.
- Lexer: every token in `tokenkind.h`, `#` comments, decimal/hex/binary/float
  literals with the `f` suffix, string escapes, and error recovery.
- Parser: functions, `extern` declarations, variables, assignment, `return`,
  `if`/`else if`/`else`, `while`, `break`, calls with named arguments, casts,
  and every binary operator, including `@` for matrix multiplication.
  The parser recovers from errors, so one run reports all of them.
- AST nodes: `NameExpr`, `AssignStmt`, `ReturnStmt`, `IfStmt`, `WhileStmt`,
  `BreakStmt`, `Module`; `BinaryOp::MatMul`, `UnaryOp::Not`, `AssignOp::Mod`.
- AST printer and command-line driver (`--dump-tokens`, `--dump-ast`, `--version`).
- Example programs in `examples/` and CTest tests that run them.

### Fixed
- `FunctionDef::name_` was declared `static`, so every function shared one name.
- Compile errors: missing `;` in `token.h`, `#endif` text in `tokenkind.h`,
  namespace typo in `AST.cpp`, MSVC-only `_NODISCARD` in `query.h`.

### Changed
- LLVM is now optional (`MEMOLANG_USE_LLVM`, default `OFF`) until code generation exists.
- `main.cpp` runs the new driver instead of the old Kaleidoscope REPL. The old
  front-end is still in git history at commit `dae18ee`.
