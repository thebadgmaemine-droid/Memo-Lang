// ---------------------------------------------------------------------------
// runtime_cuda.cu: the CUDA matrix runtime (see runtime.h, docs/gpu-runtime.md)
//
// Built instead of runtime.cpp when -DMEMOLANG_RUNTIME=cuda. Matrices are
// dense and row-major, as on the CPU, but live in device memory.
//
// Memory (docs/gpu-runtime.md 3.3):
//   - Every buffer comes from one stream-ordered memory pool owned by the
//     Runtime (cudaMallocFromPoolAsync / cudaFreeAsync on its stream).
//   - The pool's release threshold is "never", so freed blocks stay in the
//     pool instead of going back to the driver at each synchronization. A
//     buffer freed when a matrix is consumed is reused by the next allocation
//     on the stream, with no cudaMalloc and no synchronization: the effect the
//     destructive-read analysis is meant to show.
//   - All work is on one stream, so a free followed by an allocation is always
//     safe to reuse in stream order; the pool's cross-stream reuse policies
//     don't come into play.
//   - The statistics count logical bytes (Matrix::bytes()), exactly as
//     runtime.cpp does, so they match the CPU build.
//
// CUDA is set up on the first allocation, not in the constructor, so programs
// without matrices still run on a machine with no GPU.
//
// Status (2026-12-01): allocate, release, the pool, zeros, random, identity,
// matmul and element access are implemented. The other operations still
// throw "not implemented yet".
//
// History: stub 2026-11-29; allocation and pool 2026-12-01.
// ---------------------------------------------------------------------------
#include "Runtime/runtime.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

#include <cublas_v2.h>
#include <cuda_runtime.h>

namespace MemoLang::runtime {
namespace {

// A failed CUDA or cuBLAS call becomes a RuntimeError, which runtime_abi's
// guarded() and the interpreter already report.
#define CUDA_CHECK(expr)                                                       \
  do {                                                                         \
    cudaError_t status_ = (expr);                                              \
    if (status_ != cudaSuccess)                                                \
      throw RuntimeError{std::string("CUDA: " #expr ": ") +                    \
                         cudaGetErrorString(status_)};                         \
  } while (0)

#define CUBLAS_CHECK(expr)                                                     \
  do {                                                                         \
    cublasStatus_t status_ = (expr);                                           \
    if (status_ != CUBLAS_STATUS_SUCCESS)                                      \
      throw RuntimeError{std::string("cuBLAS: " #expr ": ") +                  \
                         cublasGetStatusString(status_)};                      \
  } while (0)

// For noexcept paths (release, teardown), where throwing would terminate
// without a message anyway.
#define CUDA_CHECK_FATAL(expr)                                                 \
  do {                                                                         \
    cudaError_t status_ = (expr);                                              \
    if (status_ != cudaSuccess) {                                              \
      std::fprintf(stderr, "MemoLang runtime: CUDA: %s: %s\n", #expr,          \
                   cudaGetErrorString(status_));                               \
      std::abort();                                                            \
    }                                                                          \
  } while (0)

// For teardown: report and carry on, so one failure doesn't skip the rest.
#define CUDA_CHECK_WARN(expr)                                                  \
  do {                                                                         \
    cudaError_t status_ = (expr);                                              \
    if (status_ != cudaSuccess)                                                \
      std::fprintf(stderr, "MemoLang runtime: CUDA: %s: %s\n", #expr,          \
                   cudaGetErrorString(status_));                               \
  } while (0)

std::size_t elementSize(ElementType type) {
  return type == ElementType::F32 ? sizeof(float) : sizeof(double);
}

std::string describe(std::int64_t rows, std::int64_t cols, ElementType type) {
  return std::to_string(rows) + "x" + std::to_string(cols) +
         (type == ElementType::F32 ? " f32" : " f64");
}

[[noreturn]] void notImplemented(const char *operation) {
  throw RuntimeError{std::string("CUDA runtime: ") + operation +
                     " is not implemented yet"};
}

using Clock = std::chrono::steady_clock;

double millisecondsSince(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start)
      .count();
}

// Same text as runtime.cpp's shape(), so error messages match the CPU build.
std::string shape(const Matrix &m) {
  return std::to_string(m.rows()) + "x" + std::to_string(m.cols());
}

// ---------------------------------------------------------------------------
// Row-major <-> column-major
//
// MemoLang matrices are row-major: element (i, j) of an r x c matrix is at
// i*c + j. cuBLAS is column-major: element (i, j) of an r x c matrix with
// leading dimension ld is at i + j*ld. Two ways to bridge them:
//
// 1. Reinterpret, no copy (columnMajorView). The same r x c row-major bytes,
//    read column-major with ld = c, are the c x r matrix M^T. Operations are
//    rewritten to work on transposes instead: matmul computes
//    C^T = B^T * A^T (see Runtime::matmul). Element-wise operations don't
//    care about layout at all. This is what the runtime uses.
//
// 2. Convert, one copy (rowMajorToColumnMajor / columnMajorToRowMajor): an
//    out-of-place transpose with cublas?geam into a buffer the caller
//    provides. For libraries that only take column-major data with no
//    transpose flag (some cuSOLVER and cuSPARSE routines). It is not a
//    MemoLang matrix, so it is not counted in MemoryStats, which keeps the
//    statistics identical to the CPU build.
// ---------------------------------------------------------------------------

// A device buffer as cuBLAS sees it: column-major rows x cols, column stride
// `ld` elements.
struct ColumnMajor {
  void *data;
  std::int64_t rows;
  std::int64_t cols;
  std::int64_t ld;
};

// The column-major view of a row-major rows x cols buffer: the matrix's
// transpose, cols x rows, ld = cols. No data moves.
ColumnMajor columnMajorView(void *rowMajor, std::int64_t rows,
                            std::int64_t cols) {
  return ColumnMajor{rowMajor, cols, rows, cols};
}

// dst = src^T, out of place, on the handle's stream. src is column-major
// srcRows x srcCols (ld = srcRows); dst gets column-major srcCols x srcRows
// (ld = srcCols). geam with beta = 0 doesn't read B, but it must be a valid
// operand, so src is passed again. cuBLAS forbids src == dst with a
// transpose.
void transposeOnDevice(cublasHandle_t blas, ElementType type, const void *src,
                       std::int64_t srcRows, std::int64_t srcCols, void *dst) {
  assert(src != dst && "geam can't transpose in place");
  const std::int64_t m = srcCols, n = srcRows; // dst is m x n.
  if (type == ElementType::F32) {
    const float one = 1.0f, zero = 0.0f;
    auto *a = static_cast<const float *>(src);
    CUBLAS_CHECK(cublasSgeam_64(blas, CUBLAS_OP_T, CUBLAS_OP_T, m, n, &one, a,
                                srcRows, &zero, a, srcRows,
                                static_cast<float *>(dst), m));
  } else {
    const double one = 1.0, zero = 0.0;
    auto *a = static_cast<const double *>(src);
    CUBLAS_CHECK(cublasDgeam_64(blas, CUBLAS_OP_T, CUBLAS_OP_T, m, n, &one, a,
                                srcRows, &zero, a, srcRows,
                                static_cast<double *>(dst), m));
  }
}

// Row-major rows x cols -> column-major rows x cols (ld = rows). The row-major
// buffer read column-major is cols x rows; transposing that gives the matrix.
[[maybe_unused]] void rowMajorToColumnMajor(cublasHandle_t blas,
                                            ElementType type,
                                            const void *src, std::int64_t rows,
                                            std::int64_t cols, void *dst) {
  transposeOnDevice(blas, type, src, cols, rows, dst);
}

// Column-major rows x cols (ld = rows) -> row-major rows x cols.
[[maybe_unused]] void columnMajorToRowMajor(cublasHandle_t blas,
                                            ElementType type,
                                            const void *src, std::int64_t rows,
                                            std::int64_t cols, void *dst) {
  transposeOnDevice(blas, type, src, rows, cols, dst);
}
// out = x * y, all column-major, no transposes. x is out.rows x k, y is
// k x out.cols.
void gemm(cublasHandle_t blas, ElementType type, const ColumnMajor &x,
          const ColumnMajor &y, const ColumnMajor &out) {
  assert(x.rows == out.rows && y.cols == out.cols && x.cols == y.rows);
  if (type == ElementType::F32) {
    const float one = 1.0f, zero = 0.0f;
    CUBLAS_CHECK(cublasSgemm_64(
        blas, CUBLAS_OP_N, CUBLAS_OP_N, out.rows, out.cols, x.cols, &one,
        static_cast<const float *>(x.data), x.ld,
        static_cast<const float *>(y.data), y.ld, &zero,
        static_cast<float *>(out.data), out.ld));
  } else {
    const double one = 1.0, zero = 0.0;
    CUBLAS_CHECK(cublasDgemm_64(
        blas, CUBLAS_OP_N, CUBLAS_OP_N, out.rows, out.cols, x.cols, &one,
        static_cast<const double *>(x.data), x.ld,
        static_cast<const double *>(y.data), y.ld, &zero,
        static_cast<double *>(out.data), out.ld));
  }
}

// ---------------------------------------------------------------------------
// Kernels
// ---------------------------------------------------------------------------

// Grid-stride loops: any n works with a capped grid, and one thread handles
// several elements when n is larger than the grid.
constexpr unsigned kThreadsPerBlock = 256;
constexpr std::int64_t kMaxBlocks = 4096;

unsigned blocksFor(std::int64_t count) {
  std::int64_t blocks = (count + kThreadsPerBlock - 1) / kThreadsPerBlock;
  return static_cast<unsigned>(blocks < kMaxBlocks ? blocks : kMaxBlocks);
}

// out[i][i] = 1 for an n x n row-major matrix. Element (i, i) is at
// i * n + i = i * (n + 1). The rest must already be zero.
template <typename T>
__global__ void setDiagonal(T *out, std::int64_t n) {
  const std::int64_t stride =
      static_cast<std::int64_t>(blockDim.x) * gridDim.x;
  for (std::int64_t i =
           static_cast<std::int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
       i < n; i += stride)
    out[i * (n + 1)] = T(1);
}

// Launch errors (bad configuration, no kernel image for this GPU) are
// reported at once; errors while running surface at the next synchronizing
// call.
void checkLaunch(const char *kernel) {
  cudaError_t status = cudaGetLastError();
  if (status != cudaSuccess)
    throw RuntimeError{std::string("CUDA: launching ") + kernel + ": " +
                       cudaGetErrorString(status)};
}


} // namespace

// ---------------------------------------------------------------------------
// CudaState: the stream, the cuBLAS handle and the memory pool.
// ---------------------------------------------------------------------------
struct Runtime::CudaState {
  int device = 0;
  cudaStream_t stream = nullptr;
  cublasHandle_t blas = nullptr;
  cudaMemPool_t pool = nullptr;

  CudaState() {
    try {
      init();
    } catch (...) {
      destroy(); // The destructor doesn't run when a constructor throws.
      throw;
    }
  }
  ~CudaState() { destroy(); }
  CudaState(const CudaState &) = delete;
  CudaState &operator=(const CudaState &) = delete;

private:
  void init() {
    CUDA_CHECK(cudaGetDevice(&device)); // Fails with "no CUDA-capable device".

    int poolsSupported = 0;
    CUDA_CHECK(cudaDeviceGetAttribute(&poolsSupported,
                                      cudaDevAttrMemoryPoolsSupported, device));
    if (!poolsSupported)
      throw RuntimeError{"CUDA: device " + std::to_string(device) +
                         " does not support stream-ordered memory pools"};

    // A blocking stream (not cudaStreamNonBlocking): it synchronizes with the
    // legacy default stream, so the synchronous cudaMemcpy in Matrix::at()
    // and set() waits for work queued here.
    CUDA_CHECK(cudaStreamCreate(&stream));

    CUBLAS_CHECK(cublasCreate(&blas));
    CUBLAS_CHECK(cublasSetStream(blas, stream));

    // Our own pool rather than the device's default one, so its settings and
    // its usage counters belong to this Runtime only.
    cudaMemPoolProps props = {};
    props.allocType = cudaMemAllocationTypePinned;
    props.handleTypes = cudaMemHandleTypeNone;
    props.location.type = cudaMemLocationTypeDevice;
    props.location.id = device;
    CUDA_CHECK(cudaMemPoolCreate(&pool, &props));

    // Keep every freed block for reuse; never trim at synchronization.
    std::uint64_t keepEverything = std::numeric_limits<std::uint64_t>::max();
    CUDA_CHECK(cudaMemPoolSetAttribute(
        pool, cudaMemPoolAttrReleaseThreshold, &keepEverything));
  }

  void destroy() noexcept {
    // Let queued frees finish before the pool and the stream go away.
    if (stream)
      CUDA_CHECK_WARN(cudaStreamSynchronize(stream));
    if (blas) {
      cublasDestroy(blas);
      blas = nullptr;
    }
    if (pool) {
      CUDA_CHECK_WARN(cudaMemPoolDestroy(pool));
      pool = nullptr;
    }
    if (stream) {
      CUDA_CHECK_WARN(cudaStreamDestroy(stream));
      stream = nullptr;
    }
  }
};

// ---------------------------------------------------------------------------
// Matrix
// ---------------------------------------------------------------------------
Matrix::Matrix(std::int64_t rows, std::int64_t cols, ElementType type)
    : rows_(rows), cols_(cols), type_(type) {}

std::uint64_t Matrix::bytes() const noexcept {
  return static_cast<std::uint64_t>(rows_ * cols_) * elementSize(type_);
}

// One element to or from the device. Correct but slow; for debugging only.
// The runtime's own operations never use these. cudaMemcpy runs on the legacy
// default stream, which waits for the Runtime's (blocking) stream first.
double Matrix::at(std::int64_t row, std::int64_t col) const {
  std::size_t offset =
      static_cast<std::size_t>(row * cols_ + col) * elementSize(type_);
  const char *source = static_cast<const char *>(device_) + offset;
  if (type_ == ElementType::F32) {
    float value = 0;
    CUDA_CHECK(cudaMemcpy(&value, source, sizeof value, cudaMemcpyDeviceToHost));
    return static_cast<double>(value);
  }
  double value = 0;
  CUDA_CHECK(cudaMemcpy(&value, source, sizeof value, cudaMemcpyDeviceToHost));
  return value;
}

void Matrix::set(std::int64_t row, std::int64_t col, double value) {
  std::size_t offset =
      static_cast<std::size_t>(row * cols_ + col) * elementSize(type_);
  char *target = static_cast<char *>(device_) + offset;
  if (type_ == ElementType::F32) {
    auto narrow = static_cast<float>(value);
    CUDA_CHECK(cudaMemcpy(target, &narrow, sizeof narrow, cudaMemcpyHostToDevice));
  } else {
    CUDA_CHECK(cudaMemcpy(target, &value, sizeof value, cudaMemcpyHostToDevice));
  }
}

// ---------------------------------------------------------------------------
// Runtime: lifetime, allocate, release
// ---------------------------------------------------------------------------
Runtime::Runtime(std::uint32_t seed) : rng_(seed) {}

Runtime::~Runtime() {
  // Every MatrixRef's deleter frees on cuda_->stream, so all matrices must be
  // gone first (docs/gpu-runtime.md 3.7). memolang_rt_end() and the
  // interpreter guarantee this.
  assert(stats_.liveMatrices == 0 && "matrices outlive the Runtime");
}

MatrixRef Runtime::allocate(std::int64_t rows, std::int64_t cols,
                            ElementType type) {
  if (rows <= 0 || cols <= 0)
    throw RuntimeError{"matrix size must be positive, got " +
                       std::to_string(rows) + "x" + std::to_string(cols)};
  // rows * cols * element size must fit; the CPU build would fail in
  // std::vector instead.
  constexpr auto max = std::numeric_limits<std::int64_t>::max();
  if (rows > max / cols ||
      rows * cols > max / static_cast<std::int64_t>(elementSize(type)))
    throw RuntimeError{"matrix too large: " + describe(rows, cols, type)};

  if (!cuda_)
    cuda_ = std::make_unique<CudaState>();

  auto *m = new Matrix(rows, cols, type);
  cudaError_t status = cudaMallocFromPoolAsync(&m->device_, m->bytes(),
                                               cuda_->pool, cuda_->stream);
  if (status != cudaSuccess) {
    std::uint64_t bytes = m->bytes();
    delete m;
    cudaGetLastError(); // Clear the (non-sticky) error for the next call.
    throw RuntimeError{"CUDA: can't allocate " + describe(rows, cols, type) +
                       " (" + std::to_string(bytes) +
                       " bytes): " + cudaGetErrorString(status)};
  }

  // Count it before wrapping: if the shared_ptr's control block can't be
  // allocated, it calls the deleter, and release() then undoes these.
  ++stats_.allocations;
  ++stats_.liveMatrices;
  stats_.liveBytes += m->bytes();
  stats_.bytesAllocated += m->bytes();
  if (stats_.liveBytes > stats_.peakBytes)
    stats_.peakBytes = stats_.liveBytes;
  if (stats_.liveMatrices > stats_.peakMatrices)
    stats_.peakMatrices = stats_.liveMatrices;

  return MatrixRef(m, [this](Matrix *p) { release(p); });
}

void Runtime::release(Matrix *m) noexcept {
  ++stats_.frees;
  --stats_.liveMatrices;
  stats_.liveBytes -= m->bytes();
  // Returns the block to the pool in stream order: work already queued that
  // reads it finishes first, and the next allocation on the stream can take
  // it at once.
  if (m->device_)
    CUDA_CHECK_FATAL(cudaFreeAsync(m->device_, cuda_->stream));
  delete m;
}

// ---------------------------------------------------------------------------
// New matrices
// ---------------------------------------------------------------------------
MatrixRef Runtime::zeros(std::int64_t rows, std::int64_t cols,
                         ElementType type) {
  // Pool memory is uninitialized (and reused blocks hold old values).
  MatrixRef m = allocate(rows, cols, type);
  CUDA_CHECK(cudaMemsetAsync(m->device_, 0, m->bytes(), cuda_->stream));
  return m;
}

// Drawn on the host with the same RandomSource as the CPU build (so the
// values are bit-identical), then copied to the device. Not cuRAND: its
// values would differ from the CPU build's.
MatrixRef Runtime::random(std::int64_t rows, std::int64_t cols,
                          ElementType type) {
  MatrixRef m = allocate(rows, cols, type);
  auto upload = [&](auto *values) {
    CUDA_CHECK(cudaMemcpyAsync(m->device_, values, m->bytes(),
                               cudaMemcpyHostToDevice, cuda_->stream));
    // The host buffer is freed when this returns; wait for the copy first.
    CUDA_CHECK(cudaStreamSynchronize(cuda_->stream));
  };
  const auto count = static_cast<std::size_t>(rows * cols);
  if (type == ElementType::F32) {
    std::vector<float> values(count);
    rng_.fill(values.data(), rows, cols);
    upload(values.data());
  } else {
    std::vector<double> values(count);
    rng_.fill(values.data(), rows, cols);
    upload(values.data());
  }
  return m;
}

// Zeros, then a kernel writes the diagonal. Like the CPU build, no time is
// counted, and nothing waits: later work on the stream runs after it.
MatrixRef Runtime::identity(std::int64_t n, ElementType type) {
  MatrixRef m = allocate(n, n, type);
  CUDA_CHECK(cudaMemsetAsync(m->device_, 0, m->bytes(), cuda_->stream));
  if (type == ElementType::F32)
    setDiagonal<<<blocksFor(n), kThreadsPerBlock, 0, cuda_->stream>>>(
        static_cast<float *>(m->device_), n);
  else
    setDiagonal<<<blocksFor(n), kThreadsPerBlock, 0, cuda_->stream>>>(
        static_cast<double *>(m->device_), n);
  checkLaunch("setDiagonal");
  return m;
}

MatrixRef Runtime::copy(const Matrix &) { notImplemented("copy"); }


// Row-major C (n x m) = A (n x k) * B (k x m). Read column-major, the three
// buffers are A^T (k x n), B^T (m x k) and C^T (m x n), and
// C^T = B^T * A^T. So cuBLAS gets B first, then A, with no transpose flags
// and no copies, and writes C^T, which is C in row-major order.
MatrixRef Runtime::matmul(const Matrix &a, const Matrix &b) {
  if (a.cols() != b.rows())
    throw RuntimeError{"matrix shapes don't match for '@': " + shape(a) +
                       " @ " + shape(b)};
  MatrixRef out = allocate(a.rows(), b.cols(), a.type());
  auto start = Clock::now();
  ColumnMajor at = columnMajorView(a.device_, a.rows(), a.cols()); // A^T
  ColumnMajor bt = columnMajorView(b.device_, b.rows(), b.cols()); // B^T
  ColumnMajor ct = columnMajorView(out->device_, out->rows(), out->cols());
  gemm(cuda_->blas, a.type(), bt, at, ct); // C^T = B^T * A^T
  // gemm returns at launch; wait so matmulMs is the real time and any error
  // from the kernel surfaces here (docs/gpu-runtime.md 3.6).
  CUDA_CHECK(cudaStreamSynchronize(cuda_->stream));
  stats_.matmulMs += millisecondsSince(start);
  return out;
}

MatrixRef Runtime::add(const Matrix &, const Matrix &, bool) {
  notImplemented("add");
}

MatrixRef Runtime::scale(const Matrix &, double) { notImplemented("scale"); }

double Runtime::sum(const Matrix &) const { notImplemented("sum"); }

bool Runtime::matequal(const Matrix &, const Matrix &) const {
  notImplemented("matequal");
}

} // namespace MemoLang::runtime
