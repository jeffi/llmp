# llmp — zero-dependency LLM proxy for heterogeneous llama.cpp backends.
# Build-system contract: docs/spec/llmp/modules/00-infra.md §2.
# Link edges MUST match the dependency graph in docs/spec/llmp/llmp-spec.md §10
# — "violations fail review".

cmake_minimum_required(VERSION 3.25)
project(llmp VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug)
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(warnings)

# Sanitizer selection comes from presets only; runtime behavior is CLI-only.
find_package(Threads REQUIRED)

configure_file("${CMAKE_CURRENT_SOURCE_DIR}/src/version.hpp.in"
               "${CMAKE_CURRENT_BINARY_DIR}/generated/llmp/version.hpp")

# ---------------------------------------------------------------- modules ---
add_library(llmp_util STATIC)
target_include_directories(llmp_util PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/util/include"
  "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(llmp_util PUBLIC Threads::Threads)

add_library(llmp_json STATIC)
target_include_directories(llmp_json PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/json/include")
# pure module (shared seam 00-infra §1.1) — depends on nothing

add_library(llmp_status STATIC)
target_include_directories(llmp_status PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/status/include")
target_link_libraries(llmp_status PUBLIC llmp_util llmp_json)

add_library(llmp_http STATIC)
target_include_directories(llmp_http PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/http/include")
target_link_libraries(llmp_http PUBLIC llmp_util Threads::Threads)

add_library(llmp_core STATIC)
target_include_directories(llmp_core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/core/include")
target_link_libraries(llmp_core PUBLIC llmp_util llmp_json llmp_status)

add_library(llmp_llamacpp STATIC)
target_include_directories(llmp_llamacpp PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/llamacpp/include")
target_link_libraries(llmp_llamacpp PUBLIC
  llmp_util llmp_http llmp_core llmp_status)

add_library(llmp_proxy STATIC)
target_include_directories(llmp_proxy PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/include")
target_link_libraries(llmp_proxy PUBLIC
  llmp_util llmp_json llmp_http llmp_core llmp_status llmp_llamacpp llmp_perf)

add_library(llmp_perf STATIC)
target_include_directories(llmp_perf PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src/perf/include")
target_link_libraries(llmp_perf PUBLIC llmp_util llmp_json)

foreach(mod util json status http core llamacpp proxy perf)
  file(GLOB ${mod}_srcs CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/src/${mod}/src/*.cpp")
  target_sources(llmp_${mod} PRIVATE ${${mod}_srcs})
endforeach()

foreach(tgt llmp_util llmp_json llmp_status llmp_http llmp_core
            llmp_llamacpp llmp_proxy llmp_perf)
  llmp_warnings(${tgt})
endforeach()

# ------------------------------------------------------------- binaries ----
add_executable(llmp src/app/main.cpp)
target_link_libraries(llmp PRIVATE
  llmp_proxy llmp_llamacpp llmp_core llmp_http llmp_status llmp_json llmp_util)
llmp_warnings(llmp)

add_executable(mockllama tools/mockllama/main.cpp)
target_link_libraries(mockllama PRIVATE llmp_http llmp_json llmp_util)
llmp_warnings(mockllama)

# ---------------------------------------------------------------- tests ----
enable_testing()

add_library(testkit INTERFACE)
target_include_directories(testkit INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/testkit")
target_link_libraries(testkit INTERFACE Threads::Threads)

# Hardened sanitizer gates (hardening pass): Apple clang's UBSan runtime
# defaults to halt_on_error=0 — a runtime error PRINTS a banner and the test
# still exits 0 (ctest hides passing-test output, so latent UB is invisible).
# Make any UBSan report FAIL, with a stack trace, in every build (the var is
# inert where no sanitizer runtime is linked; harmless under TSan).
set(llmp_san_env "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")

# NOTE(issues #1/#2): LLMP_TEST_SLACK must NOT be listed in the ENVIRONMENT
# property below. $ENV{...} evaluates at CONFIGURE time and the property then
# pins the child's value for every ctest run — a host that sets slack only
# where it invokes ctest (scripts/ci.sh does exactly that) silently gets the
# configure-time value (empty → slack 1), invalidating every latency() budget.
# ctest already passes its OWN environment down to test processes, so a plain
# runtime export propagates; the property stays reserved for the sanitizer
# options that are genuinely build-tree facts.

foreach(mod util json status http core llamacpp proxy perf)
  file(GLOB mod_tests CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/tests/${mod}/test_*.cpp")
  foreach(tsrc ${mod_tests})
    get_filename_component(tname ${tsrc} NAME_WE)
    add_executable(${tname} ${tsrc})
    target_link_libraries(${tname} PRIVATE testkit llmp_${mod})
    llmp_warnings(${tname})
    add_test(NAME ${tname} COMMAND ${tname})
    set(labels "${mod}")
    if(tname MATCHES "concurren|thread|race|stress|signal")
      set(labels "${labels};concurrency")
    endif()
    set_tests_properties(${tname} PROPERTIES
      ENVIRONMENT "${llmp_san_env}"
      LABELS "${labels}")
  endforeach()
endforeach()

# Integration scenario suite (app-integration §3): llmp + mockllama subprocesses.
file(GLOB integ_tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/test_*.cpp")
foreach(tsrc ${integ_tests})
  get_filename_component(tname ${tsrc} NAME_WE)
  add_executable(${tname} ${tsrc})
  add_dependencies(${tname} llmp mockllama)
  target_link_libraries(${tname} PRIVATE testkit llmp_proxy)   # verify transitivity; add libs if link fails
  # -rdynamic so the hangwatch backtrace (testkit) resolves to symbol names
  # instead of raw offsets — one symbolized frame ends a wedge hunt.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_link_options(${tname} PRIVATE -rdynamic)
  endif()
  llmp_warnings(${tname})
  add_test(NAME ${tname} COMMAND ${tname})
  set_tests_properties(${tname} PROPERTIES
    ENVIRONMENT "${llmp_san_env}"
    LABELS "integration")
endforeach()

# test_acquire_wrapper uses real threads (L8 ticket waits + foreign releases)
# but its filename misses the concurrency regex above — TSan must still run it.
if(TEST test_acquire_wrapper)
  set_tests_properties(test_acquire_wrapper PROPERTIES LABELS "core;concurrency")
endif()

# test_smoke_bench is informational (app-integration §3): it LOGS loopback
# overhead/passthrough figures for v2 headroom tracking and asserts only a
# gross slack-scaled bound. It keeps the integration label (runs with the
# suite) and carries the extra `bench` label; RUN_SERIAL keeps its timing
# table honest under ctest --parallel so even the gross bound stays quiet.
if(TEST test_smoke_bench)
  set_tests_properties(test_smoke_bench PROPERTIES
    LABELS "integration;bench" RUN_SERIAL TRUE)
endif()

# test_relay_stream measures relayed inter-event gaps against a direct-
# connection baseline taken in the same process; under unbounded
# ctest --parallel with ASan a scheduler stall once pushed a single gap past
# direct_max + slack. RUN_SERIAL (honoured by ctest --parallel) keeps the
# §3 <25 ms bound honest instead of weakening it.
if(TEST test_relay_stream)
  set_tests_properties(test_relay_stream PROPERTIES RUN_SERIAL TRUE)
endif()

# The tune/perf choreography suites each spawn a multi-mock fleet plus one or
# more llmp processes and then assert on state ACCRUED over seconds (hot bins,
# tier decisions, spill placement). Their latency() budgets scale with the
# host's static slack, which cannot express the momentary oversubscription of
# a SIBLING suite's fleet booting on the same 2-core runner at the same
# instant. Observed on run 46175369362: test_tune_cache's 60 s hot-bin gate
# expired while test_tune_load's fleet booted 2 s into its own, and every
# test_tune_load blind-crawl kill to date had test_tune_cache live alongside
# it (adjacent IDs, overlapping boots). RUN_SERIAL keeps these suites from
# measuring each other's boot storms — same doctrine as test_smoke_bench and
# test_relay_stream above: isolate the measurement, do not widen the bound.
foreach(tunesuite test_tune_cache test_tune_load test_tune_placement test_perf_observations)
  if(TEST ${tunesuite})
    set_tests_properties(${tunesuite} PROPERTIES RUN_SERIAL TRUE)
  endif()
endforeach()

# Purity: every public header must compile standalone (00-infra §4).
add_test(NAME header_purity
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/header-purity.sh
          ${CMAKE_CXX_COMPILER}
          ${CMAKE_CURRENT_BINARY_DIR}/generated
          ${CMAKE_CURRENT_SOURCE_DIR}/src/util/include
          ${CMAKE_CURRENT_SOURCE_DIR}/src/json/include
          ${CMAKE_CURRENT_SOURCE_DIR}/src/status/include
          ${CMAKE_CURRENT_SOURCE_DIR}/src/http/include
          ${CMAKE_CURRENT_SOURCE_DIR}/src/core/include
          ${CMAKE_CURRENT_SOURCE_DIR}/src/llamacpp/include
          ${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/include)
