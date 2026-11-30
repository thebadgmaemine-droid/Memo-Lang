#ifndef LIFETIMEUTILS_H_
#define LIFETIMEUTILS_H_
//--------------------------------------------------------------------------
// Lifetimes of stack values: llvm.lifetime.start/end markers, and the
// cleanups that run when a lexical scope ends.
//
// A scope records its variables in declaration order. When it ends (falling
// off the end, `return`, `break`) its cleanups run in reverse: matrix
// variables release the reference they still hold (a consumed variable holds
// null, and releasing null does nothing), string variables release theirs,
// then each stack slot's lifetime
// ends. A `return` or `break` runs the cleanups of every scope it leaves,
// innermost first, without closing them, since code after the jump in the
// same scope still uses them.
//
// 2026-11-17: implemented. LLVM 22 dropped the size operand of the lifetime
// intrinsics, so the helpers no longer take one.
//--------------------------------------------------------------------------
#include <vector>
#include "Support/Compiler.h"

namespace llvm {
class AllocaInst;
class IRBuilderBase;
} // namespace llvm

namespace MemoLang {
class CodegenModule;

// Marks the start / end of `alloca`'s lifetime at the builder's position.
void emitLifetimeStart(llvm::IRBuilderBase &builder, llvm::AllocaInst *alloca);
void emitLifetimeEnd(llvm::IRBuilderBase &builder, llvm::AllocaInst *alloca);

class LifetimeScope {
public:
  explicit LifetimeScope(CodegenModule &cgm MEMOLANG_LIFETIMEBOUND) : cgm_(cgm) {}

  // What a variable's slot holds a reference to, released when the scope
  // ends: a matrix (memolang_rt_release) or a string (memolang_rt_str_release).
  enum class Owns { Nothing, Matrix, String };

  // Registers a variable's slot.
  void track(llvm::AllocaInst *slot, Owns owns);
  // Emits the cleanups at the builder's position (which must not be
  // terminated). The scope stays open: emitting twice (a `return` inside the
  // scope, then its normal end) is fine; each path runs them once.
  void emitCleanups(llvm::IRBuilderBase &builder) const;

  [[nodiscard]] bool empty() const noexcept { return tracked_.empty(); }

private:
  struct Tracked {
    llvm::AllocaInst *slot;
    Owns owns;
  };
  CodegenModule &cgm_;
  std::vector<Tracked> tracked_{};
};

} // namespace MemoLang
#endif // LIFETIMEUTILS_H_
