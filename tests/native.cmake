# Runs one tests/run/*.memo program as compiled code (2026-11-30):
#   MemoLang -c <SOURCE> -o <name>.o
#   <CXX> <name>.o @<MemoLang --print-link-file> -o <name>
#   ./<name>
# and checks it against the same directives the interpreter run uses
# (tests/runner.cpp): `# expect-result: <value>` must be what it prints as
# "main() returned <value>", `# expect-runtime-error: <text>` must stop it
# with "runtime error: <text>", and otherwise it must exit with 0. The
# runtime's own exit code 3 ("matrices were never freed") fails the test.
#
# cmake -DMEMOLANG=<compiler> -DCXX=<c++ compiler> -DSOURCE=<file.memo>
#       -DWORKDIR=<dir> -P native.cmake
foreach(var MEMOLANG CXX SOURCE WORKDIR)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "native.cmake: -D${var}=... is required")
  endif()
endforeach()

get_filename_component(name "${SOURCE}" NAME_WE)
file(MAKE_DIRECTORY "${WORKDIR}")
set(object "${WORKDIR}/${name}.o")
set(program "${WORKDIR}/${name}${CMAKE_EXECUTABLE_SUFFIX}")

file(STRINGS "${SOURCE}" result_line REGEX "^# expect-result: ")
file(STRINGS "${SOURCE}" error_line REGEX "^# expect-runtime-error: ")
string(REGEX REPLACE "^# expect-result: *" "" expected_result "${result_line}")
string(REGEX REPLACE "^# expect-runtime-error: *" "" expected_error "${error_line}")
string(STRIP "${expected_result}" expected_result)
string(STRIP "${expected_error}" expected_error)

execute_process(COMMAND "${MEMOLANG}" -c "${SOURCE}" -o "${object}"
                RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "FAIL: compiling ${SOURCE}:\n${out}${err}")
endif()

execute_process(COMMAND "${MEMOLANG}" --print-link-file
                RESULT_VARIABLE status OUTPUT_VARIABLE link_file
                OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT status EQUAL 0 OR NOT EXISTS "${link_file}")
  message(FATAL_ERROR "FAIL: no link response file ('${link_file}')")
endif()

# LINK_EXTRA (optional): flags for the linking compiler, e.g.
# -fms-runtime-lib=dll for clang++ on Windows (CMakeLists.txt).
execute_process(COMMAND "${CXX}" ${LINK_EXTRA} "${object}" "@${link_file}"
                        -o "${program}"
                RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT status EQUAL 0)
  message(FATAL_ERROR "FAIL: linking ${object}:\n${out}${err}")
endif()

execute_process(COMMAND "${program}" WORKING_DIRECTORY "${WORKDIR}"
                RESULT_VARIABLE status OUTPUT_VARIABLE out ERROR_VARIABLE err)
set(report "exit status: ${status}\nstdout:\n${out}\nstderr:\n${err}")

if(NOT expected_error STREQUAL "")
  string(FIND "${err}" "runtime error: ${expected_error}" at)
  if(status EQUAL 0 OR at EQUAL -1)
    message(FATAL_ERROR "FAIL: expected 'runtime error: ${expected_error}'\n"
                        "${report}")
  endif()
  return()
endif()

if(NOT status EQUAL 0)
  message(FATAL_ERROR "FAIL: the program didn't exit with 0\n${report}")
endif()
if(NOT expected_result STREQUAL "")
  string(FIND "${out}" "main() returned ${expected_result}\n" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "FAIL: expected 'main() returned ${expected_result}'\n"
                        "${report}")
  endif()
endif()

# `# expect-print: <text>` lines, in order: what print() must have written
# before "main() returned". (The text can't contain ';': CMake lists.)
file(STRINGS "${SOURCE}" print_lines REGEX "^# expect-print: ")
if(print_lines)
  set(expected_prints "")
  foreach(line IN LISTS print_lines)
    string(REGEX REPLACE "^# expect-print: " "" line "${line}")
    string(APPEND expected_prints "${line}\n")
  endforeach()
  string(FIND "${out}" "main() returned" end)
  string(SUBSTRING "${out}" 0 ${end} printed)
  if(NOT printed STREQUAL expected_prints)
    message(FATAL_ERROR "FAIL: print() output differs\nexpected:\n"
                        "${expected_prints}\n${report}")
  endif()
endif()
