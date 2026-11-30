// ---------------------------------------------------------------------------
// runtime_cuda.cu: the CUDA / cuBLAS matrix runtime (see runtime.h and
// docs/gpu-runtime.md)
//
// Built instead of runtime.cpp when MemoLang is configured with
// -DMEMOLANG_RUNTIME=cuda; the two are never compiled together.
//
// STUB (step 2 of docs/gpu-runtime.md section 6). It compiles and links
// against cudart and cuBLAS, so the build and the link line can be checked on
// a machine that has the CUDA toolkit but no GPU. Constructing a Runtime only
// asks the libraries for their versions (needs no device); every matrix
// operation throws "not implemented yet". Steps 3-5 replace the throws.
//
// History: added 2026-11-29.
// ---------------------------------------------------------------------------
#include "Runtime/runtime.h"

#include <cublas_v2.h>
#include <cuda_runtime.h>

#include <string>

namespace MemoLang::runtime {
namespace {

[[noreturn]] void notImplemented(const char *what) {
  throw RuntimeError{std::string("CUDA runtime: ") + what +
                     " is not implemented yet (docs/gpu-runtime.md)"};
}

} // namespace

// docs/gpu-runtime.md 3.2. The stream and handle are created once
// allocate/release land (step 3); until then they stay null.
struct Runtime::CudaState {
  cudaStream_t stream = nullptr;
  cublasHandle_t blas = nullptr;
  void *scratch = nullptr; // CUB temporary storage for sum()
  std::size_t scratchBytes = 0;
  int cudartVersion = 0; // e.g. 12040 for CUDA 12.4
  int cublasMajor = 0;
};

Matrix::Matrix(std::int64_t rows, std::int64_t cols, ElementType type)
    : rows_(rows), cols_(cols), type_(type) {}

std::uint64_t Matrix::bytes() const noexcept {
  auto count = static_cast<std::uint64_t>(rows_ * cols_);
  return count * (type_ == ElementType::F32 ? sizeof(float) : sizeof(double));
}

double Matrix::at(std::int64_t, std::int64_t) const { notImplemented("Matrix::at"); }
void Matrix::set(std::int64_t, std::int64_t, double) { notImplemented("Matrix::set"); }

Runtime::Runtime(std::uint32_t seed)
    : rng_(seed), cuda_(std::make_unique<CudaState>()) {
  // Neither call needs a GPU; they make every program link both libraries.
  cudaRuntimeGetVersion(&cuda_->cudartVersion);
  cublasGetProperty(MAJOR_VERSION, &cuda_->cublasMajor);
}

Runtime::~Runtime() = default;

MatrixRef Runtime::allocate(std::int64_t, std::int64_t, ElementType) {
  notImplemented("allocate");
}
void Runtime::release(Matrix *m) noexcept { delete m; }

MatrixRef Runtime::zeros(std::int64_t, std::int64_t, ElementType) { notImplemented("zeros"); }
MatrixRef Runtime::random(std::int64_t, std::int64_t, ElementType) { notImplemented("random"); }
MatrixRef Runtime::identity(std::int64_t, ElementType) { notImplemented("identity"); }
MatrixRef Runtime::copy(const Matrix &) { notImplemented("copy"); }
MatrixRef Runtime::matmul(const Matrix &, const Matrix &) { notImplemented("matmul"); }
MatrixRef Runtime::add(const Matrix &, const Matrix &, bool) { notImplemented("add"); }
MatrixRef Runtime::scale(const Matrix &, double) { notImplemented("scale"); }
double Runtime::sum(const Matrix &) const { notImplemented("sum"); }
bool Runtime::matequal(const Matrix &, const Matrix &) const { notImplemented("matequal"); }


} // namespace MemoLang::runtime
