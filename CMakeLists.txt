cmake_minimum_required(VERSION 3.20)
# Bump VERSION for each tagged release and add a matching entry to CHANGELOG.md.
project(MemoLang VERSION 0.1.0 LANGUAGES C CXX)

option(MEMOLANG_BUILD_TESTS "Build MemoLang tests" ON)
option(MEMOLANG_BUILD_EXAMPLES "Build MemoLang example programs" ON)
# The front-end (lexer, macros, parser, sema, interpreter) doesn't use LLVM,
# so it builds without it; only code generation (Include/Codegen) needs it.
# Default: ON when the LLVM version codegen is developed against (23.1) is
# installed, OFF otherwise, so machines without it (or with another LLVM,
# like the preinstalled ones on CI runners) still build. Pass
# -DMEMOLANG_USE_LLVM=ON/OFF to choose; ON accepts any LLVM version.
set(MEMOLANG_LLVM_AUTO_VERSION 23.1)
if(NOT DEFINED MEMOLANG_USE_LLVM)
  if(NOT DEFINED LLVM_DIR AND NOT WIN32
     AND EXISTS "/usr/lib/llvm-23/lib/cmake/llvm/LLVMConfig.cmake")
    set(LLVM_DIR "/usr/lib/llvm-23/lib/cmake/llvm" CACHE PATH
        "Path to the LLVM CMake package (folder containing LLVMConfig.cmake)")
  endif()
  find_package(LLVM ${MEMOLANG_LLVM_AUTO_VERSION} CONFIG QUIET)
  set(MEMOLANG_USE_LLVM_DEFAULT ${LLVM_FOUND})
  if(LLVM_FOUND)
    message(STATUS "LLVM ${LLVM_PACKAGE_VERSION} found: code generation is on")
  else()
    message(STATUS "LLVM ${MEMOLANG_LLVM_AUTO_VERSION} not found: building "
                   "without code generation (-DMEMOLANG_USE_LLVM=ON to force)")
  endif()
else()
  set(MEMOLANG_USE_LLVM_DEFAULT OFF) # Already chosen; option() keeps it.
endif()
option(MEMOLANG_USE_LLVM "Link against LLVM and build code generation"
       ${MEMOLANG_USE_LLVM_DEFAULT})

set(CMAKE_CXX_STANDARD 20) # Use Cpp 20 for compiler and tests
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# LLVM
# LLVM_DIR must point at the folder containing LLVMConfig.cmake (NOT the
# include folder). Override on the command line with -DLLVM_DIR=...
# ---------------------------------------------------------------------------
if(MEMOLANG_USE_LLVM)
  if(NOT DEFINED LLVM_DIR AND NOT WIN32
     AND EXISTS "/usr/lib/llvm-23/lib/cmake/llvm/LLVMConfig.cmake")
    set(LLVM_DIR "/usr/lib/llvm-23/lib/cmake/llvm" CACHE PATH
        "Path to the LLVM CMake package (folder containing LLVMConfig.cmake)")
  endif()

  # No hard-coded paths: LLVMConfig.cmake sets LLVM_INCLUDE_DIRS for installed
  # packages and for hand-built trees alike (a build tree's config lists both
  # its source and build include folders). On Windows, point LLVM_DIR at your
  # LLVM, e.g. -DLLVM_DIR=C:/dev/llvm/build/lib/cmake/llvm.
  find_package(LLVM REQUIRED CONFIG)

  message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
  message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")

  # SYSTEM: warnings from inside LLVM's own headers aren't ours to fix.
  include_directories(SYSTEM ${LLVM_INCLUDE_DIRS})
  # LLVM_DEFINITIONS is one space-separated string; split it into a list.
  separate_arguments(LLVM_DEFINITIONS_LIST NATIVE_COMMAND ${LLVM_DEFINITIONS})
  add_definitions(${LLVM_DEFINITIONS_LIST})

  # Code generation (Include/Codegen): IR, the O1-O3 pipelines, bitcode,
  # module linking, and the host target for assembly/object files. orcjit runs
  # compiled programs in-process for the tests (MemoLangTests codegen ...).
  llvm_map_components_to_libnames(llvm_libs support core irreader analysis
                                  passes bitwriter linker target mc native
                                  orcjit)
endif()

set(MEMOLANG_INCLUDE_DIRS
    ${CMAKE_SOURCE_DIR}/Include
)
file(GLOB MEMOLANG_INCLUDE_ENTRIES LIST_DIRECTORIES true
    "${CMAKE_SOURCE_DIR}/Include/*"
)
# Only folders belong on the include path; the glob also returns files.
foreach(entry ${MEMOLANG_INCLUDE_ENTRIES})
  if(IS_DIRECTORY ${entry})
    list(APPEND MEMOLANG_INCLUDE_DIRS ${entry})
  endif()
endforeach()

# The matrix runtime, on its own so compiled programs can link it.
# runtime_abi.cpp is the C interface generated code calls. Linking a program:
#   MemoLang -c prog.memo -o prog.o
#   c++ prog.o $(MemoLang --print-link-flags) -o prog
# or, when the build directory's path has spaces (the shell splits them):
#   c++ prog.o @"$(MemoLang --print-link-file)" -o prog
# --print-link-flags prints the runtime library and, in a CUDA build, the CUDA
# libraries too: a static library doesn't carry its dependencies, so they
# must be on the link line. Written out, a CUDA build's line is
#   c++ prog.o libMemoLangRuntime.a /usr/local/cuda/lib64/libcublas.so \
#       /usr/local/cuda/lib64/libcudart.so -Wl,-rpath,/usr/local/cuda/lib64
# On Windows: MemoLangRuntime.lib cublas.lib cudart.lib, and the CUDA bin
# folder (cublas64_12.dll, cudart64_12.dll) must be on PATH to run.
#
# Which device runs matrix operations. "cpu" (default) builds everywhere;
# "cuda" needs the CUDA toolkit (nvcc, cuBLAS) and, to run, an NVIDIA GPU.
#   cmake -S . -B build-cuda -DMEMOLANG_RUNTIME=cuda
# nvcc accepts only some host compilers; if it rejects the C++ compiler, add
# -DCMAKE_CUDA_HOST_COMPILER=g++ (or a supported clang). Design:
# docs/gpu-runtime.md.
set(MEMOLANG_RUNTIME "cpu" CACHE STRING "Matrix runtime: cpu or cuda")
set_property(CACHE MEMOLANG_RUNTIME PROPERTY STRINGS cpu cuda)

if(MEMOLANG_RUNTIME STREQUAL "cuda")
  # Must be set before enable_language(CUDA). "native" needs a GPU at
  # configure time, so list common architectures instead; override with
  # -DCMAKE_CUDA_ARCHITECTURES=86 for a faster build.
  if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
    set(CMAKE_CUDA_ARCHITECTURES 75 80 86 89 90)
  endif()
  # Link the shared cudart, the same one CUDA::cudart names, rather than
  # CMake's default static one, so a program never gets both.
  set(CMAKE_CUDA_RUNTIME_LIBRARY Shared)
  enable_language(CUDA)
  find_package(CUDAToolkit 12.0 REQUIRED)

  # CUB (sum) and <cuda/iterator> (cuda::make_transform_iterator) come from
  # CCCL, which the toolkit ships in include/cccl. Check for them now, so a
  # partial toolkit fails here with a clear message instead of halfway through
  # the build (2026-12-02). The toolkit CMake found is searched first, then
  # /usr/local/cuda; override with -DMEMOLANG_CCCL_INCLUDE_DIR=<.../include/cccl>.
  find_path(MEMOLANG_CCCL_INCLUDE_DIR
      NAMES cub/device/device_reduce.cuh
      HINTS ${CUDAToolkit_INCLUDE_DIRS}
      PATHS /usr/local/cuda/include
      PATH_SUFFIXES cccl
      NO_DEFAULT_PATH)
  # find_path doesn't search when the variable is already set (-D or the
  # cache), so test for the header itself.
  if(NOT EXISTS "${MEMOLANG_CCCL_INCLUDE_DIR}/cub/device/device_reduce.cuh")
    message(FATAL_ERROR
        "CUB not found (cub/device/device_reduce.cuh) in "
        "MEMOLANG_CCCL_INCLUDE_DIR='${MEMOLANG_CCCL_INCLUDE_DIR}', the CUDA "
        "toolkit at ${CUDAToolkit_INCLUDE_DIRS}, or /usr/local/cuda/include/cccl. "
        "Install the toolkit's CCCL headers, or pass "
        "-DMEMOLANG_CCCL_INCLUDE_DIR=<path to include/cccl>.")
  endif()
  if(NOT EXISTS "${MEMOLANG_CCCL_INCLUDE_DIR}/cuda/iterator")
    message(FATAL_ERROR
        "${MEMOLANG_CCCL_INCLUDE_DIR} has CUB but not <cuda/iterator>; "
        "runtime_cuda.cu needs CCCL 3.0 or newer.")
  endif()
  # CUB_VERSION is major * 100000 + minor * 100 + patch (300500 = 3.5.0).
  file(STRINGS "${MEMOLANG_CCCL_INCLUDE_DIR}/cub/version.cuh" cub_version_line
       REGEX "^#define CUB_VERSION [0-9]+")
  string(REGEX MATCH "[0-9]+" MEMOLANG_CUB_VERSION "${cub_version_line}")
  if(NOT MEMOLANG_CUB_VERSION OR MEMOLANG_CUB_VERSION LESS 300000)
    message(FATAL_ERROR
        "CUB ${MEMOLANG_CUB_VERSION} in ${MEMOLANG_CCCL_INCLUDE_DIR} is too old; "
        "runtime_cuda.cu needs 3.0 or newer (CUDA 13).")
  endif()
  # nvcc compiles against its own toolkit's CCCL. If the check only passed
  # through the /usr/local/cuda fallback, the build may use other headers.
  set(cccl_from_toolkit FALSE)
  foreach(dir ${CUDAToolkit_INCLUDE_DIRS})
    if(MEMOLANG_CCCL_INCLUDE_DIR STREQUAL dir OR
       MEMOLANG_CCCL_INCLUDE_DIR STREQUAL "${dir}/cccl")
      set(cccl_from_toolkit TRUE)
    endif()
  endforeach()
  if(NOT cccl_from_toolkit)
    message(WARNING
        "CUB found at ${MEMOLANG_CCCL_INCLUDE_DIR}, outside the CUDA toolkit "
        "CMake is using (${CUDAToolkit_INCLUDE_DIRS}). nvcc will compile "
        "against its own toolkit's headers; point CUDAToolkit_ROOT at the "
        "toolkit that has CCCL.")
  endif()
  math(EXPR cub_major "${MEMOLANG_CUB_VERSION} / 100000")
  math(EXPR cub_minor "${MEMOLANG_CUB_VERSION} / 100 % 1000")
  message(STATUS "Found CUB ${cub_major}.${cub_minor}: ${MEMOLANG_CCCL_INCLUDE_DIR}")

  set(CMAKE_CUDA_STANDARD 20)
  set(CMAKE_CUDA_STANDARD_REQUIRED ON)

  # No relocatable device code (-rdc): CUB is header-only, so no device-link
  # step is needed, here or in programs that link this library.
  add_library(MemoLangRuntime STATIC
      Include/Runtime/runtime_cuda.cu
      Include/Runtime/runtime_abi.cpp
      Include/Runtime/runtime_format.cpp
  )
  target_link_libraries(MemoLangRuntime PUBLIC CUDA::cudart CUDA::cublas)
  # PUBLIC: it changes the layout of Matrix and Runtime (docs/gpu-runtime.md 3.1).
  target_compile_definitions(MemoLangRuntime PUBLIC MEMOLANG_RUNTIME_CUDA=1)
  set(MEMOLANG_LINK_EXTRA
      "$<TARGET_LINKER_FILE:CUDA::cublas>\n$<TARGET_LINKER_FILE:CUDA::cudart>")
  if(NOT WIN32)
    string(APPEND MEMOLANG_LINK_EXTRA "\n-Wl,-rpath,${CUDAToolkit_LIBRARY_DIR}")
  endif()
elseif(MEMOLANG_RUNTIME STREQUAL "cpu")
  add_library(MemoLangRuntime STATIC
      Include/Runtime/runtime.cpp
      Include/Runtime/runtime_abi.cpp
      Include/Runtime/runtime_format.cpp
  )
  set(MEMOLANG_LINK_EXTRA "")
else()
  message(FATAL_ERROR "MEMOLANG_RUNTIME must be cpu or cuda, got '${MEMOLANG_RUNTIME}'")
endif()
target_include_directories(MemoLangRuntime PUBLIC ${MEMOLANG_INCLUDE_DIRS})
message(STATUS "MemoLang matrix runtime: ${MEMOLANG_RUNTIME}")

# What `MemoLang --print-link-flags` and `--version` print: one link argument
# per line (the driver quotes those with spaces). Per configuration, since
# the library's path differs between Debug and Release.
set(MEMOLANG_LINK_ARGS "$<TARGET_FILE:MemoLangRuntime>")
if(MEMOLANG_LINK_EXTRA)
  string(APPEND MEMOLANG_LINK_ARGS "\n${MEMOLANG_LINK_EXTRA}")
endif()
# The same arguments as a response file (`c++ prog.o @file`), one per line,
# each in double quotes: `$(MemoLang --print-link-flags)` splits paths with
# spaces, while `@"$(MemoLang --print-link-file)"` stays one word (2026-11-30).
# gcc, clang and MSVC all read @files; CMake's paths use forward slashes, so
# no backslash needs escaping.
set(MEMOLANG_LINK_FILE "${CMAKE_BINARY_DIR}/generated/$<CONFIG>/memolang-link.rsp")
string(REPLACE "\n" "\"\n\"" MEMOLANG_LINK_RSP "\"${MEMOLANG_LINK_ARGS}\"")
file(GENERATE OUTPUT "${MEMOLANG_LINK_FILE}" CONTENT "${MEMOLANG_LINK_RSP}\n")
file(GENERATE
  OUTPUT "${CMAKE_BINARY_DIR}/generated/$<CONFIG>/MemoLangLinkConfig.h"
  CONTENT "// Generated by CMakeLists.txt; do not edit.
#define MEMOLANG_RUNTIME_NAME \"${MEMOLANG_RUNTIME}\"
#define MEMOLANG_LINK_ARGS R\"memo(${MEMOLANG_LINK_ARGS})memo\"
#define MEMOLANG_LINK_FILE R\"memo(${MEMOLANG_LINK_FILE})memo\"
")

# The front-end as a library, so the compiler and the test runner share it.
# Paths updated 2026-11-06 after the 2026-11-02 reorganization moved each .cpp
# next to its header. When a file moves, update this list too.
add_library(MemoLangFrontend STATIC
    Include/Analysis/destructive.cpp
    Include/AST/ASTPrinter.cpp
    Include/Diag/diags.cpp
    Include/Driver/driver.cpp
    Include/Driver/ModuleLoader.cpp
    Include/Interp/interpreter.cpp
    Include/Lex/lexer.cpp
    Include/Lex/token.cpp
    Include/Macro/MacroExpander.cpp
    Include/Parser/parser.cpp
    Include/Semantics/Scope.cpp
    Include/Semantics/sema.cpp
    Include/Source/SourceManager.cpp
    Include/Types/Typecontext.cpp
)
# Code generation needs the LLVM headers, so it's built only with LLVM.
if(MEMOLANG_USE_LLVM)
  target_sources(MemoLangFrontend PRIVATE
      Include/Diag/BackendDiagnostics.cpp
      Include/Codegen/CodegenAction.cpp
      Include/Codegen/CodegenFunction.cpp
      Include/Codegen/CodegenModule.cpp
      Include/Codegen/LifetimeUtils.cpp
      Include/Codegen/Linker.cpp
      Include/Codegen/ModuleBuilder.cpp
  )
endif()
target_include_directories(MemoLangFrontend PUBLIC ${MEMOLANG_INCLUDE_DIRS})
target_link_libraries(MemoLangFrontend PUBLIC MemoLangRuntime)
if(MEMOLANG_USE_LLVM)
  # Code generation is part of the front-end library, so everything linking
  # it needs LLVM; MEMOLANG_HAS_LLVM turns on the driver's codegen options.
  target_link_libraries(MemoLangFrontend PUBLIC ${llvm_libs})
  target_compile_definitions(MemoLangFrontend PUBLIC MEMOLANG_HAS_LLVM=1)
endif()
target_compile_definitions(MemoLangFrontend PRIVATE MEMOLANG_VERSION="${PROJECT_VERSION}")
target_include_directories(MemoLangFrontend PRIVATE
    "${CMAKE_BINARY_DIR}/generated/$<CONFIG>") # MemoLangLinkConfig.h

add_executable(MemoLang main.cpp)
target_link_libraries(MemoLang PRIVATE MemoLangFrontend)

# The parser and the AST passes are recursive. Windows gives a program only
# 1 MB of stack, which Debug builds use up before Parser::kMaxNestingDepth is
# reached, so ask for 8 MB, the Linux default (clang uses the same).
function(memolang_use_big_stack target)
  if(MSVC)
    target_link_options(${target} PRIVATE /STACK:8388608)
  elseif(WIN32)
    target_link_options(${target} PRIVATE -Wl,--stack,8388608)
  endif()
endfunction()
memolang_use_big_stack(MemoLang)

set(MEMOLANG_CLANG_WARNINGS
    -Weverything
    -Wno-c++98-compat -Wno-c++98-compat-pedantic
    -Wno-pre-c++14-compat -Wno-pre-c++17-compat -Wno-pre-c++20-compat
    -Wno-padded
    -Wno-weak-vtables
    -Wno-switch-enum -Wno-switch-default
    -Wno-unsafe-buffer-usage -Wno-unsafe-buffer-usage-in-libc-call
    -Wno-nrvo
    -Wno-lifetime-safety-invalidation
    # Options newer than the oldest supported Clang are ignored, not errors.
    -Wno-unknown-warning-option)
# C++ sources only: nvcc rejects these flags, so runtime_cuda.cu in a CUDA
# build gets none (add $<$<COMPILE_LANGUAGE:CUDA>:-Xcompiler=...> for it).
function(memolang_warnings target)
  if(MSVC)
    set(flags /W4 /permissive- /utf-8)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(flags ${MEMOLANG_CLANG_WARNINGS})
  else()
    set(flags -Wall -Wextra)
  endif()
  target_compile_options(${target} PRIVATE
      "$<$<COMPILE_LANGUAGE:CXX>:${flags}>")
endfunction()

foreach(target MemoLangRuntime MemoLangFrontend MemoLang)
  memolang_warnings(${target})
endforeach()

# LLVM's include dirs and definitions come from include_directories() and
# add_definitions() above (adding the unsplit LLVM_DEFINITIONS again produced
# -D_GLIBCXX_USE_CXX11_ABI="1 -D..."). The libraries are linked to
# MemoLangFrontend (PUBLIC) since 2026-11-17, when code generation started
# using LLVM symbols, so MemoLang and MemoLangTests both get them.

if(MEMOLANG_BUILD_TESTS)
  enable_testing()
  # benchmarks/cpp: the benchmark workloads in native C++, for `membench`.
  add_executable(MemoLangTests tests/runner.cpp
    benchmarks/cpp/workloads.cpp
    Include/IR/IRBuilder_GPU.cpp
    Include/Lex/TokenSource.h
    Include/Runtime/runtime_common.h)
  target_include_directories(MemoLangTests PRIVATE ${CMAKE_SOURCE_DIR}/benchmarks/cpp)
  target_link_libraries(MemoLangTests PRIVATE MemoLangFrontend)
  memolang_use_big_stack(MemoLangTests)
  target_compile_definitions(MemoLangTests PRIVATE MEMOLANG_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
  memolang_warnings(MemoLangTests)

  # One test per file: tests/<mode>/<name>.memo runs as "<mode>/<name>".
  foreach(mode ast tokens errors check run)
    file(GLOB test_files CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/${mode}/*.memo)
    foreach(test_file ${test_files})
      get_filename_component(test_name ${test_file} NAME_WE)
      add_test(NAME ${mode}/${test_name} COMMAND MemoLangTests ${mode} ${test_file})
    endforeach()
    if(mode STREQUAL "run")
      set(run_test_files ${test_files})
    endif()
  endforeach()
  # The benchmark programs must run in both modes with the same result and no
  # leaks. (`MemoLangTests membench` prints their memory/time table.)
  file(GLOB benchmark_files CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/benchmarks/*.memo)
  foreach(benchmark_file ${benchmark_files})
    get_filename_component(benchmark_name ${benchmark_file} NAME_WE)
    add_test(NAME benchmarks/${benchmark_name}
             COMMAND MemoLangTests run ${benchmark_file})
  endforeach()
  # The same programs compiled (-c), linked and run natively, so code
  # generation is held to the interpreter's results (tests/native.cmake).
  if(MEMOLANG_USE_LLVM)
    # The compiler that links the test programs. MSVC's cl.exe only links
    # inside a Visual Studio command prompt (it needs its LIB environment,
    # which ctest doesn't have), and defaults to the static C runtime while
    # MemoLangRuntime uses the DLL one (/MD). So on MSVC link with LLVM's own
    # clang++, which finds the Visual Studio libraries itself, asking for
    # the DLL runtime (2026-11-30).
    set(native_cxx ${CMAKE_CXX_COMPILER})
    set(native_link_extra "")
    if(MSVC)
      find_program(MEMOLANG_NATIVE_CLANG clang++
                   HINTS ${LLVM_TOOLS_BINARY_DIR} NO_DEFAULT_PATH)
      if(MEMOLANG_NATIVE_CLANG)
        set(native_cxx ${MEMOLANG_NATIVE_CLANG})
        set(native_link_extra -fms-runtime-lib=dll)
      else()
        message(WARNING "clang++ not found next to LLVM "
                        "(${LLVM_TOOLS_BINARY_DIR}): native/* tests will "
                        "try cl.exe, which only links from a Visual Studio "
                        "command prompt")
      endif()
    endif()
    foreach(test_file ${run_test_files})
      get_filename_component(test_name ${test_file} NAME_WE)
      add_test(NAME native/${test_name}
               COMMAND ${CMAKE_COMMAND}
                       -DMEMOLANG=$<TARGET_FILE:MemoLang>
                       -DCXX=${native_cxx}
                       "-DLINK_EXTRA=${native_link_extra}"
                       -DSOURCE=${test_file}
                       -DWORKDIR=${CMAKE_BINARY_DIR}/native-tests
                       -P ${CMAKE_SOURCE_DIR}/tests/native.cmake)
    endforeach()
  endif()
  add_test(NAME stress COMMAND MemoLangTests stress)
  add_test(NAME fuzz COMMAND MemoLangTests fuzz)
  set_tests_properties(stress fuzz PROPERTIES TIMEOUT 300)

  # The compiler itself: every example must parse cleanly...
  foreach(example basicadd matmul_chain)
    add_test(NAME examples/${example}
                 COMMAND MemoLang ${CMAKE_SOURCE_DIR}/examples/${example}.memo)
  endforeach()
  # ...and the deliberately broken one must be rejected.
  add_test(NAME examples/errors COMMAND MemoLang ${CMAKE_SOURCE_DIR}/examples/errors.memo)
  set_tests_properties(examples/errors PROPERTIES WILL_FAIL TRUE)

  # Tests of the CUDA runtime itself; they need nvcc, so CUDA builds only.
  if(MEMOLANG_RUNTIME STREQUAL "cuda")
    add_subdirectory(Include/Runtime/TESTCUDA)
  endif()
endif()

set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
             PROPERTY VS_STARTUP_PROJECT MemoLang)