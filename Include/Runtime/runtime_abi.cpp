// ---------------------------------------------------------------------------
// runtime_abi.cpp: the C interface compiled programs call (runtime_abi.h)
//
// A handle owns a runtime::MatrixRef plus a reference count. The buffer is
// freed (and the statistics updated) when the count reaches zero, which is
// what the interpreter does with std::shared_ptr. Values are formatted like
// the interpreter's toText(), so `main() returned ...` lines match.
// ---------------------------------------------------------------------------
#include "Runtime/runtime_abi.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

using MemoLang::runtime::ElementType;
using MemoLang::runtime::MatrixRef;
using MemoLang::runtime::Runtime;
using MemoLang::runtime::RuntimeError;

struct MemoMatrix {
  MatrixRef matrix;
  std::int64_t refs = 1;
};

namespace {

// A string the runtime made (concatenation, formatting, a caught
// exception's message). `refs` counts the variables holding it: compiled
// code retains a string when it stores it and releases it when the variable
// is overwritten or goes out of scope. Values in flight hold no reference.
// A string nobody holds sits in `State::pool` until the sweep of the
// statement that made or dropped it (memolang_rt_str_mark/_sweep).
struct HeapString {
  std::string text;
  std::int64_t refs = 0;
  std::uint64_t seq = 0; // Creation order, compared with a mark's seq.
  bool pooled = true;    // In State::pool (each string at most once).
};

struct PoolMark {
  std::size_t pos;  // State::pool's size when the statement began.
  std::uint64_t seq; // Strings with seq >= this were made in the statement.
};

struct State {
  std::unique_ptr<Runtime> runtime;
  // Keyed by text.c_str(); string literals and strings from extern C code
  // aren't in it, so retaining or releasing them does nothing.
  std::unordered_map<const char *, std::unique_ptr<HeapString>> strings;
  std::vector<HeapString *> pool; // Held by no variable: candidates to free.
  std::vector<PoolMark> marks;    // One per statement being run.
  std::uint64_t nextSeq = 0;
  std::string lastResult;
  bool echo = true;
  // A `throw` in progress (memolang_rt_throw): compiled code checks this
  // after each call and unwinds to the nearest `catch`.
  bool pending = false;
  std::string exception;
};

State &state() {
  // Never destroyed: compiled code and a host's own static destructors may
  // still call into the runtime while the program exits. Still reachable, so
  // leak checkers don't report it.
  static State &s = *new State;
  return s;
}

Runtime &rt() {
  State &s = state();
  if (!s.runtime) // A host may call in without memolang_rt_begin().
    s.runtime = std::make_unique<Runtime>();
  return *s.runtime;
}

ElementType elementType(std::int32_t f32) {
  return f32 ? ElementType::F32 : ElementType::F64;
}

MemoMatrix *wrap(MatrixRef m) { return new MemoMatrix{std::move(m), 1}; }

const MemoLang::runtime::Matrix &get(MemoMatrix *m) {
  if (!m || !m->matrix)
    memolang_rt_panic("expected a matrix");
  return *m->matrix;
}

// Runs a runtime operation, turning its RuntimeError into a panic.
template <typename F> auto guarded(F &&f) {
  try {
    return f();
  } catch (const RuntimeError &error) {
    memolang_rt_panic(error.message.c_str());
  } 


}

const char *newString(std::string text) {
  State &s = state();
  auto heap = std::make_unique<HeapString>();
  heap->text = std::move(text);
  heap->seq = s.nextSeq++;
  const char *key = heap->text.c_str();
  s.pool.push_back(heap.get());
  s.strings.emplace(key, std::move(heap));
  return key;
}

HeapString *findString(const char *text) {
  if (!text)
    return nullptr;
  State &s = state();
  auto it = s.strings.find(text);
  return it == s.strings.end() ? nullptr : it->second.get();
}

void clearStrings() {
  State &s = state();
  s.pool.clear();
  s.marks.clear();
  s.strings.clear();
}

void result(std::string text) {
  State &s = state();
  s.lastResult = std::move(text);
  if (s.echo) {
    std::printf("main() returned %s\n", s.lastResult.c_str());
    std::fflush(stdout);
  }
}

} // namespace

extern "C" {

void memolang_rt_begin(void) {
  State &s = state();
  s.runtime = std::make_unique<Runtime>();
  clearStrings();
  s.lastResult.clear();
  s.pending = false;
  s.exception.clear();
}

int memolang_rt_end(void) {
  const auto stats = rt().stats();
  clearStrings();
  if (stats.frees != stats.allocations) {
    std::fprintf(stderr, "runtime error: %llu matrices were never freed\n",
                 static_cast<unsigned long long>(stats.allocations -
                                                 stats.frees));
    return 3;
  }
  return 0;
}

MemoMatrix *memolang_rt_random(std::int64_t rows, std::int64_t cols,
                               std::int32_t f32) {
  return guarded([&] { return wrap(rt().random(rows, cols, elementType(f32))); });
}

MemoMatrix *memolang_rt_zeros(std::int64_t rows, std::int64_t cols,
                              std::int32_t f32) {
  return guarded([&] { return wrap(rt().zeros(rows, cols, elementType(f32))); });
}

MemoMatrix *memolang_rt_identity(std::int64_t n, std::int32_t f32) {
  return guarded([&] { return wrap(rt().identity(n, elementType(f32))); });
}

MemoMatrix *memolang_rt_copy(MemoMatrix *m) {
  return guarded([&] { return wrap(rt().copy(get(m))); });
}

MemoMatrix *memolang_rt_matmul(MemoMatrix *a, MemoMatrix *b) {
  return guarded([&] { return wrap(rt().matmul(get(a), get(b))); });
}

MemoMatrix *memolang_rt_add(MemoMatrix *a, MemoMatrix *b,
                            std::int32_t subtract) {
  return guarded([&] { return wrap(rt().add(get(a), get(b), subtract != 0)); });
}

MemoMatrix *memolang_rt_scale(MemoMatrix *m, double factor) {
  return guarded([&] { return wrap(rt().scale(get(m), factor)); });
}

double memolang_rt_sum(MemoMatrix *m) {
  return guarded([&] { return rt().sum(get(m)); });
}

std::int32_t memolang_rt_matrix_equal(MemoMatrix *a, MemoMatrix *b) {
  return guarded([&] { return rt().matequal(get(a), get(b)) ? 1 : 0; });
}

void memolang_rt_throw(const char *message) {
  State &s = state();
  s.pending = true;
  s.exception = message ? message : "";
}

std::int32_t memolang_rt_pending(void) { return state().pending ? 1 : 0; }

const char *memolang_rt_take_exception(void) {
  State &s = state();
  s.pending = false;
  const char *message = newString(std::move(s.exception));
  s.exception.clear();
  return message;
}

void memolang_rt_check_uncaught(void) {
  State &s = state();
  if (!s.pending)
    return;
  // The interpreter's text (Interpreter::run).
  std::string message = "uncaught exception: " + s.exception;
  memolang_rt_panic(message.c_str());
}

void memolang_rt_check_shape(MemoMatrix *m, std::int64_t rows,
                             std::int64_t cols, const char *type) {
  if (!m || !m->matrix)
    return; // A matrix variable without a value yet.
  const auto &matrix = *m->matrix;
  if ((rows >= 0 && matrix.rows() != rows) ||
      (cols >= 0 && matrix.cols() != cols)) {
    // The same text as the interpreter (Interpreter::convertTo).
    std::string message = "a " + std::to_string(matrix.rows()) + "x" +
                          std::to_string(matrix.cols()) +
                          " matrix doesn't fit '" + type + "'";
    memolang_rt_panic(message.c_str());
  }
}

void memolang_rt_retain(MemoMatrix *m) {
  if (m)
    ++m->refs;
}

void memolang_rt_release(MemoMatrix *m) {
  if (m && --m->refs == 0)
    delete m; // Drops the MatrixRef: the runtime frees the buffer.
}

const char *memolang_rt_str_concat(const char *a, const char *b) {
  return newString(std::string(a) + b);
}

void memolang_rt_str_retain(const char *text) {
  if (HeapString *heap = findString(text))
    ++heap->refs;
}

void memolang_rt_str_release(const char *text) {
  HeapString *heap = findString(text);
  if (!heap || heap->refs <= 0 || --heap->refs > 0)
    return;
  // Not freed yet: an expression still being evaluated, here or in a caller,
  // may have read it. The next sweep that can tell decides.
  if (!heap->pooled) {
    heap->pooled = true;
    state().pool.push_back(heap);
  }
}

std::int64_t memolang_rt_str_mark(void) {
  State &s = state();
  s.marks.push_back({s.pool.size(), s.nextSeq});
  return static_cast<std::int64_t>(s.marks.size());
}

// Frees each pooled string nobody holds that was made since mark `depth`
// (only this statement can still be using it). One made earlier may be in
// flight in an enclosing statement, so it stays for that statement's sweep.
// Marks deeper than `depth` (left by a `return`, `break` or exception that
// skipped their sweep) are dropped; `keep` keeps `depth` itself, for a loop
// that sweeps before each test of its condition.
void memolang_rt_str_sweep(std::int64_t depth, std::int32_t keep) {
  State &s = state();
  if (depth <= 0 || static_cast<std::size_t>(depth) > s.marks.size())
    return;
  PoolMark mark = s.marks[static_cast<std::size_t>(depth) - 1];
  std::size_t kept = std::min(mark.pos, s.pool.size());
  for (std::size_t i = kept; i < s.pool.size(); ++i) {
    HeapString *heap = s.pool[i];
    if (heap->refs > 0)
      heap->pooled = false; // A variable holds it now.
    else if (heap->seq >= mark.seq)
      s.strings.erase(heap->text.c_str());
    else
      s.pool[kept++] = heap;
  }
  s.pool.resize(kept);
  s.marks.resize(static_cast<std::size_t>(depth) - (keep ? 0 : 1));
}

std::int32_t memolang_rt_str_compare(const char *a, const char *b) {
  int c = std::strcmp(a, b);
  return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

// 2026-11-28: replaces the first draft (out-parameter struct, malloc'd
// buffers nobody freed, "&lld" format strings), which didn't compile. The
// text comes from the same functions the interpreter uses, and is kept like
// concatenation results.
const char *memolang_rt_int_to_str(std::int64_t value,
                                   std::int32_t isUnsigned) {
  return newString(MemoLang::runtime::formatInt(value, isUnsigned != 0));
}

const char *memolang_rt_float_to_str(double value, std::int32_t precision) {
  return newString(MemoLang::runtime::formatFloat(value, precision));
}

const char *memolang_rt_bool_to_str(std::int32_t value) {
  return value ? "true" : "false";
}

std::int64_t memolang_rt_ipow(std::int64_t base, std::int64_t exponent) {
  if (exponent < 0)
    memolang_rt_panic("negative exponent for an integer power; use a float");
  std::uint64_t result = 1;
  std::uint64_t b = static_cast<std::uint64_t>(base);
  while (exponent > 0) {
    if (exponent & 1)
      result *= b;
    b *= b;
    exponent >>= 1;
  }
  return static_cast<std::int64_t>(result);
}

std::uint64_t memolang_rt_upow(std::uint64_t base, std::uint64_t exponent) {
  std::uint64_t result = 1;
  while (exponent > 0) {
    if (exponent & 1)
      result *= base;
    base *= base;
    exponent >>= 1;
  }
  return result;
}

void memolang_rt_panic(const char *message) {
  std::fflush(stdout);
  std::fprintf(stderr, "runtime error: %s\n", message);
  std::exit(1);
}

void memolang_rt_shift_error(std::int64_t amount) {
  std::string message =
      "shift amount " + std::to_string(amount) + " is out of range";
  memolang_rt_panic(message.c_str());
}

void memolang_rt_print_int(std::int64_t value) { result(std::to_string(value)); }
void memolang_rt_print_uint(std::uint64_t value) {
  result(std::to_string(value));
}

void memolang_rt_print_float(double value) {
  char buffer[64];
  std::snprintf(buffer, sizeof buffer, "%.10g", value);
  result(buffer);
}

void memolang_rt_print_bool(std::int32_t value) {
  result(value ? "true" : "false");
}

void memolang_rt_print_str(const char *value) {
  result(std::string("\"") + value + "\"");
}

void memolang_rt_print_matrix(MemoMatrix *value) {
  if (!value || !value->matrix) {
    result("nothing");
    return;
  }
  result("matrix " + std::to_string(value->matrix->rows()) + "x" +
         std::to_string(value->matrix->cols()));
}

void memolang_rt_print_nothing(void) { result("nothing"); }

void memolang_rt_print_line(const char *text) {
  std::fputs(text ? text : "", stdout);
  std::fputc('\n', stdout);
}

} // extern "C"

namespace MemoLang::runtime_abi {

const std::string &lastResult() { return state().lastResult; }

runtime::MemoryStats stats() { return rt().stats(); }

void setEchoResult(bool echo) { state().echo = echo; }

} // namespace MemoLang::runtime_abi
