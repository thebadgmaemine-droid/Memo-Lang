# TESTCUDA: tests for the CUDA matrix runtime (runtime_cuda.cu).
#
# Added by the top-level CMakeLists.txt only when MEMOLANG_RUNTIME is "cuda"
# and MEMOLANG_BUILD_TESTS is on, so CUDA is already enabled and the
# MemoLangRuntime target is the CUDA one. Run with:
#   ctest --test-dir <build> -R TESTCUDA
#
# History: added 2026-12-01 (empty; tests come with docs/gpu-runtime.md
# section 6, steps 3-5).

add_executable(TESTCUDA TESTCUDA.cu)
# PUBLIC on MemoLangRuntime: brings the include path, MEMOLANG_RUNTIME_CUDA=1,
# cudart and cuBLAS.
target_link_libraries(TESTCUDA PRIVATE MemoLangRuntime)
memolang_warnings(TESTCUDA)

add_test(NAME cuda/TESTCUDA COMMAND TESTCUDA)
