#ifndef MEMOLANG_RUNTIME_ABI_H_
#define MEMOLANG_RUNTIME_ABI_H_
// The C interface compiled MemoLang programs call (Codegen/ emits calls to
// these functions). It wraps the same runtime::Runtime the interpreter uses,
// so compiled programs allocate, compute and free matrices exactly like
// interpreted ones, and the memory statistics are comparable.
//
// Matrices are passed as opaque, reference-counted handles. Every function
// that returns a matrix returns a new reference the caller owns; every
// function that takes a matrix only borrows it. memolang_rt_release(nullptr)
// does nothing.
//
// Errors only visible at run time (shape mismatches, division by zero, ...)
// call memolang_rt_panic(), which prints "runtime error: <message>" and exits
// with status 1, as `MemoLang --run` does.
//
// History: added 2026-11-17 with code generation.
#include <cstdint>
#include <string>

#include "Runtime/runtime.h"

extern "C" {

struct MemoMatrix; // Opaque handle.

// Program start and end. memolang_rt_end() returns the process exit code:
// 0, or 3 (with a message) if matrices were never freed.
void memolang_rt_begin(void);
int memolang_rt_end(void);

// New matrices. `f32` is 1 for matrix<f32>, 0 for matrix<float> (f64).
MemoMatrix *memolang_rt_random(std::int64_t rows, std::int64_t cols,
                               std::int32_t f32);
MemoMatrix *memolang_rt_zeros(std::int64_t rows, std::int64_t cols,
                              std::int32_t f32);
MemoMatrix *memolang_rt_identity(std::int64_t n, std::int32_t f32);
MemoMatrix *memolang_rt_copy(MemoMatrix *m);

// Operations; each returns a new matrix.
MemoMatrix *memolang_rt_matmul(MemoMatrix *a, MemoMatrix *b);
MemoMatrix *memolang_rt_add(MemoMatrix *a, MemoMatrix *b,
                            std::int32_t subtract);
MemoMatrix *memolang_rt_scale(MemoMatrix *m, double factor);
double memolang_rt_sum(MemoMatrix *m);

// Reference counting.
void memolang_rt_retain(MemoMatrix *m);
void memolang_rt_release(MemoMatrix *m);

// Strings are immutable and NUL-terminated. Each string the runtime returns
// is a temporary: it lives until the end of the statement that made it,
// unless a variable takes it with memolang_rt_str_retain(); the variable
// gives it back with memolang_rt_str_release() when overwritten or out of
// scope. Retaining or releasing a string literal (or any string the runtime
// didn't make) does nothing.
//
// Compiled code brackets each statement that may make or drop strings with
// depth = memolang_rt_str_mark() ... memolang_rt_str_sweep(depth, 0), which
// frees the strings no variable holds that were made during it. A loop also
// calls memolang_rt_str_sweep(depth, 1) before each test of its condition.
// A string dropped during a statement but made before it may still be in use
// by an enclosing statement, so an enclosing sweep frees it. (2026-11-30;
// before, every string was kept until memolang_rt_end().)
const char *memolang_rt_str_concat(const char *a, const char *b);
void memolang_rt_str_retain(const char *text);
void memolang_rt_str_release(const char *text);
std::int64_t memolang_rt_str_mark(void);
void memolang_rt_str_sweep(std::int64_t depth, std::int32_t keep);
std::int32_t memolang_rt_str_compare(const char *a, const char *b);
// Text of a value inside an interpolated string (f"x = {x}"), formatted by
// runtime::formatInt/formatFloat/formatBool exactly as the interpreter does.
// Temporaries, like concatenation results. `precision` < 0 means the default form.
const char *memolang_rt_int_to_str(std::int64_t value, std::int32_t isUnsigned);
const char *memolang_rt_float_to_str(double value, std::int32_t precision);
const char *memolang_rt_bool_to_str(std::int32_t value);

// 1 if the matrices are equal (Runtime::matequal), else 0. Releases neither.
std::int32_t memolang_rt_matrix_equal(MemoMatrix *a, MemoMatrix *b);
// Exceptions (2026-11-29). `throw` sets a pending exception; compiled code
// checks memolang_rt_pending() after each call to a MemoLang function and,
// if set, releases what its scopes hold and goes to the nearest `catch`
// (which takes the message) or returns to its caller. After memo.init and
// main(), memolang_rt_check_uncaught() stops the program with
// "uncaught exception: <message>" if one is still pending.
void memolang_rt_throw(const char *message);
std::int32_t memolang_rt_pending(void);
const char *memolang_rt_take_exception(void);
void memolang_rt_check_uncaught(void);
// Panics with "a RxC matrix doesn't fit '<type>'" unless `m` has `rows`
// rows and `cols` columns (-1 = any). Called where a matrix whose shape
// wasn't known at compile time goes into a shaped type. Releases nothing.
void memolang_rt_check_shape(MemoMatrix *m, std::int64_t rows,
                             std::int64_t cols, const char *type);

// Integer power with wrap-around; panics on a negative exponent.
std::int64_t memolang_rt_ipow(std::int64_t base, std::int64_t exponent);
// u64 power with wrap-around; every exponent is valid.
std::uint64_t memolang_rt_upow(std::uint64_t base, std::uint64_t exponent);

[[noreturn]] void memolang_rt_panic(const char *message);
[[noreturn]] void memolang_rt_shift_error(std::int64_t amount);

// Printing the value main() returned: "main() returned <value>".
void memolang_rt_print_int(std::int64_t value);
void memolang_rt_print_uint(std::uint64_t value);
void memolang_rt_print_float(double value);
void memolang_rt_print_bool(std::int32_t value);
void memolang_rt_print_str(const char *value);
void memolang_rt_print_matrix(MemoMatrix *value);
void memolang_rt_print_nothing(void);

// The print() built-in: `text` and a newline to stdout. Compiled code
// formats numbers and bools with the *_to_str functions first.
void memolang_rt_print_line(const char *text);

} // extern "C"

namespace MemoLang::runtime_abi {

// For hosts that run compiled code in-process (tests, a JIT): the text the
// last memolang_rt_print_* call produced (e.g. "20"), and the statistics of
// the current or last run.
[[nodiscard]] const std::string &lastResult();
[[nodiscard]] runtime::MemoryStats stats();
// Print "main() returned ..." to stdout (default) or only record it.
void setEchoResult(bool echo);

} // namespace MemoLang::runtime_abi

#endif // MEMOLANG_RUNTIME_ABI_H_

