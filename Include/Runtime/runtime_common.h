#ifndef RUNTIME_COMMON_H_
#define RUNTIME_COMMON_H_
// ---------------------------------------------------------------------------
// runtime_common.h: code shared by the CPU (runtime.cpp) and CUDA
// (runtime_cuda.cu) runtimes. runtime.h includes it for RandomSource, so
// like runtime.h it must not include any CUDA header: plain C++ files that
// nvcc never sees include it too.
//
// History: added 2026-12-01 (RandomSource, from runtime.cpp's
// Runtime::random and Runtime's mt19937 member).
// ---------------------------------------------------------------------------
#include <cmath>
#include <cstdint>
#include <random>

namespace MemoLang::runtime {

// The values random_matrix() returns. Each Runtime owns one, seeded once, so
// a program's random inputs depend only on the seed and the order of the
// random_matrix() calls.
class RandomSource {
public:
  explicit RandomSource(std::uint32_t seed) : engine_(seed) {}
  // For both GPU and CPU build
  template <typename T> // float or double
  void fill(T *out, std::int64_t rows, std::int64_t cols) {
    std::uniform_real_distribution<double> value(-1.0, 1.0);
    const double bound = std::sqrt(3.0 / static_cast<double>(cols));
    for (std::int64_t i = 0; i < rows; ++i)
      for (std::int64_t j = 0; j < cols; ++j)
        out[i * cols + j] = static_cast<T>(value(engine_) * bound);
  }

private:
  std::mt19937 engine_;
};

} // namespace MemoLang::runtime

#endif // RUNTIME_COMMON_H_
