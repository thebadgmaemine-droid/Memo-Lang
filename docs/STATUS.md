# MemoLang: remaining work

Last updated: 2026-11-29. Done: source/diag, lexer, parser, AST, types, sema,
destructive-read analysis, driver, interpreter, CPU runtime, benchmarks,
codegen core (`--emit-llvm/-bc/-S/-c`, `-O0..3`, `nounwind`, data layout),
integer types `i8`/`i16`/`i32`/`i64` and `u8`/`u16`/`u32`/`u64`, macros (see 4b),
interpolated strings `f"x = {x:.2f}"`, `import`, integer range checks.
## Don't need for now
## 1. Codegen: unsupported constructs
Files: `Include/Codegen/CodegenFunction.cpp`, `CodegenModule.cpp`
- [ ] Vector / generic / function-typed values (`CodegenModule.cpp:81,97,107,183`)
- [ ] Calls through non-named callees
## 2. Codegen: quality / features
- [ ] `noalias`/`nonnull` returns on runtime alloc fns; `memory(...)` on pure helpers — `CodegenModule.cpp`, `Include/Runtime/runtime_abi.h`
- [ ] Debug info (DIBuilder) + positioned backend diagnostics — `CodegenModule.cpp`, `CodegenFunction.cpp`, `Diag/BackendDiagnostics.cpp`
- [ ] Host CPU/features (`-march=native`) instead of `"generic"` — `CodegenAction.cpp:120`, `CodegenOptions.h`, `Driver/driver.cpp`
- [ ] JIT path (LLJIT; orcjit already linked) using `runtime_abi` `lastResult()`/`setEchoResult()` — `CodegenAction.{h,cpp}`, `Driver/driver.cpp`
- [ ] Use `Linker` for per-file modules (implemented, never called) — `Codegen/Linker.{h,cpp}`, `ModuleBuilder.cpp`. Not needed for `import`, which merges files at the AST level (`Driver/ModuleLoader.cpp`); only for separate compilation

## 3. Codegen tests / CI
- [ ] `MemoLangTests codegen`: compile `tests/run/*.memo` + benchmarks, result must match interpreter — `tests/runner.cpp`, `CMakeLists.txt`. Done by hand (Windows, LLVM 23.1.6, `-c` + link with `MemoLangRuntime.lib`), last on 2026-11-29: all 24 programs (`tests/run` + benchmarks) give exactly the interpreter's result, runtime errors exit 1, no leaks. `MEMOLANG_USE_LLVM` now defaults to ON when LLVM 23.1 is installed

## 4. Language / front-end gaps
- [x] Missing-return check on non-void functions (2026-11-29): every path must end in `return` or a `while true` with no `break` out of it — `Semantics/sema.cpp`; test `check/missing_return`
- [x] Matrix shapes (`matrix<float, R, C>`) (2026-11-29): parsed and checked at compile time wherever both shapes are known (`@`, `+`/`-`, `==`, declarations, arguments, returns); a matrix whose shape is only known at run time (e.g. from `random_matrix`) is checked when it goes into a shaped type: "a 3x3 matrix doesn't fit 'matrix<float, 2, 2>'" (`Interpreter::convertTo`, `memolang_rt_check_shape`). Types print as written (`matrix<float, 2, 3>`). Also fixed: an MSVC Release miscompile of `mergeDimension` gave unshaped `a - b` a garbage shape — tests `check/matrix_shapes`, `run/matrix_shapes`, `run/matrix_shape_mismatch`
- [x] Parser + AST: `for name in expr { }` (`ForStmt`) and `case x { 1, 2 { } else { } }` (`CaseStmt`); C-style `for (...)` gets its own error — `Parser/parser.cpp`, `AST/AST.h`; tests `ast/for_case`, `errors/for_case`
- [x] `for` / `case` everywhere (2026-11-29). `for i in range(n)` / `range(a, b)` / `range(a, b, step)` (built-in `range`, Python's meaning; integer arguments, not u64; step 0 is an error); the range is evaluated once, `i` is a fresh variable each iteration, and the loop stops before the counter would overflow. `case`: integer, bool or str subject; arm values are constants of that type, no duplicates; first match runs, no fallthrough; `break` in an arm leaves the enclosing loop. Destructive analysis treats `for` like `while` and `case` like `if`; the missing-return check counts a `case` with `else` whose arms all return — `Semantics/sema.cpp`, `Analysis/destructive.cpp`, `Interp/interpreter.cpp`, `Codegen/CodegenFunction.cpp`; tests `check/for_case`, `check/for_case_consume`, `run/for_case`
- [x] Import cycles are errors (2026-11-29): "import cycle: a.memo -> b.memo -> a.memo", at the import that closes it (files are "loading" or "loaded"; a diamond, b and c both importing d, is fine and merges d once) — `Driver/ModuleLoader.cpp`; test `errors/import_cycles` (helpers in `tests/errors/import_cycles/`, each with its own `expect-error`, which the runner now reads per file)
- [x] Decided 2026-11-29, kept as they are for now: macros stay file-local (cross-file macros need the imports found before expansion and a rule for which macros a file exports), and there are no namespaces / `import x as y` (they need a real module representation in sema, codegen and the interpreter). `--dump-tokens` / `--dump-expanded` show the main file only — `Driver/ModuleLoader.h`
- [x] `none` (2026-11-29): the null pointer literal, type `none`, converts to any pointer and compares with any pointer; following it is a run-time error ("dereferencing a null pointer (none, or a pointer never given a value)") — tests `check/for_case`, `run/for_case`, `run/pointer_null`
- [x] `try { } catch e { }` / `catch { }` and `throw message;` (2026-11-29). `message` is a str; `e` is a str only in its catch block; an exception goes up through calls to the nearest `try`, and uncaught it stops the program ("uncaught exception: …"). Built-in run-time errors (shape mismatch, division by zero, …) are not catchable. Interpreter: a C++ exception, every scope it leaves is released (call frames too). Compiled code: `memolang_rt_throw` sets a pending flag that is checked after every call to a MemoLang function; unwinding runs the scopes' cleanups and also releases matrices half-done expressions hold (`a @ f()`, earlier arguments, `m += f()`). Destructive analysis starts the catch block from every point the try block could throw (each `throw` and call); the missing-return check counts `throw` as ending a path — `AST/AST.h`, `Parser/parser.cpp`, `Semantics/sema.cpp`, `Analysis/destructive.cpp`, `Interp/interpreter.cpp`, `Codegen/CodegenFunction.cpp`, `Runtime/runtime_abi.cpp`; tests `ast/exceptions`, `errors/exceptions`, `check/exceptions`, `check/exceptions_consume`, `run/exceptions`, `run/exceptions_temporaries`, `run/exception_uncaught`
- [x] `is` / `is not` (pointer identity: `p is none`; other types must use `==`) and `in` / `not in` (`x in range(a, b, step)`, an integer against a range) (2026-11-29) — `Semantics/sema.cpp`, interpreter, codegen; tests `check/for_case`, `run/for_case`
- [x] Indirect escapes (2026-11-29): `q = &x; return q;`, `g = q` with g a global, through chains of pointer variables, branches and later loop iterations (`checkEscapes`, run when a function's body is done). A top-level reassignment clears earlier ones (`q = &x; q = &g; return q;` is fine) — `Semantics/sema.cpp`; test `check/pointer_escapes`
- [x] Escapes through calls and `*pp` (2026-11-29). Each function gets a summary of which pointer parameters it keeps (stores into a global or static, through a pointer that leads outside, or passes to a kept parameter) or returns; callers are checked against it: `stash(&x)`, `q = id(&x); return q;`, `*out = &x` with `out` a parameter. Summaries are worked out after the whole module (in rounds, so calls to later functions and recursion work). `*pp = &x` with `pp` pointing only at this function's own pointer variables is followed like `q = &x`. `run/pointer_dangling` became a compile error and was removed — `Semantics/sema.cpp` (`checkEscapes`, `runEscapeChecks`); test `check/pointer_escapes_calls`
- [x] Static locals (2026-11-29): `static int n = 0;` inside a function is one variable for every call, initialized the first time its declaration runs (interpreter: one shared cell; compiled code: a module global plus an "initialized" flag). Its address may leave the function; it can't hold a local's address; a static matrix is never consumed and is freed when the program ends — tests `run/static_locals`, `check/static_locals`


## 5. GPU runtime (plan: `docs/gpu-runtime.md` §6)
- [x] `~Runtime()` + `#if` blocks, CPU unchanged (2026-11-29) — `Runtime/runtime.h`; `format*` moved to `Runtime/runtime_format.cpp` (both builds)
- [x] `MEMOLANG_RUNTIME=cuda` CMake switch + throwing `runtime_cuda.cu` stub (2026-11-29) — `CMakeLists.txt`, `Include/Runtime/runtime_cuda.cu`. Static library, CUDA libs on the link line. Built for real on 2026-11-29 (Linux, CUDA 13.1, nvcc host compiler GCC 15.2, no GPU): a `-c` program linked with `--print-link-flags` loads libcublas/libcudart and stops with "CUDA runtime: random is not implemented yet". `ctest` in that build: 58/73 pass; the 15 failures are exactly the tests that use matrices, all with that error
- [ ] alloc/release, zeros, copy, random, identity (needs a GPU)
- [ ] matmul (cuBLAS gemm), add/scale (geam), sum (CUB) (needs a GPU)
- [ ] Per-op timing with sync; `membench` CPU vs CUDA memory must match — `tests/runner.cpp`
- [x] `--version` prints the runtime (2026-11-29) — `Driver/driver.cpp`
- [ ] Separate CUDA results file — `docs/results/`
- [ ] Later: fused element-wise NVPTX kernels — `Include/IR/IRBuilder_GPU.{h,cpp}` (empty), `CodegenAction::prepareTarget()`
- [ ] `STL/libmat.{h,cc}` (empty) —  'Includes the algorithm discussed in dc'

## 6. Benchmarks / docs / report
- [ ] Bigger, model-like workloads + cuBLAS-only reference — `benchmarks/`, `benchmarks/cpp/`
- [ ] Update the report's "Main Source Files" table to the real file names — `submission-online-final/*.tex`
- [ ] Finish `docs/codegen-internals [ WRITE LATER ].txt`; update `CHANGELOG.md` for codegen (11-17 → 11-20)
- [x] Link instructions incl. CUDA libs (2026-11-29): `MemoLang -c prog.memo -o prog.o && c++ prog.o $(MemoLang --print-link-flags) -o prog`, the same for CPU and CUDA builds; written out per OS in the `CMakeLists.txt` comment above `MemoLangRuntime`
