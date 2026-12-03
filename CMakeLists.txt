cmake_minimum_required(VERSION 3.29)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if (${CMAKE_CURRENT_SOURCE_DIR} STREQUAL ${CMAKE_SOURCE_DIR})
  option(HEIMDALL_BUILD_TESTS "Build Heimdall tests" ON)
  option(HEIMDALL_BUILD_BENCHMARKS "Build Heimdall benchmarks" ON)

  find_program(HEIMDALL_CCACHE_PROGRAM ccache)
  if (HEIMDALL_CCACHE_PROGRAM)
    message(STATUS "Using ccache: ${HEIMDALL_CCACHE_PROGRAM}")
    set(CMAKE_C_COMPILER_LAUNCHER "${HEIMDALL_CCACHE_PROGRAM}")
    set(CMAKE_CXX_COMPILER_LAUNCHER "${HEIMDALL_CCACHE_PROGRAM}")
  else ()
    message(STATUS "ccache not found; compiling without cache")
  endif ()
else ()
  option(HEIMDALL_BUILD_TESTS "Build Heimdall tests" OFF)
  option(HEIMDALL_BUILD_BENCHMARKS "Build Heimdall benchmarks" OFF)
endif ()

project(Heimdall VERSION 0.1.0 LANGUAGES C CXX)

if (MINGW)
  string(APPEND CMAKE_EXE_LINKER_FLAGS " -static -static-libgcc -static-libstdc++")
endif ()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)
include(Sanitizers)

include(FetchContent)

set(SIMDJSON_STATIC_REFLECTION_MODE ON CACHE STRING "Enable simdjson C++26 reflection support" FORCE)
set(SIMDJSON_DEVELOPER_MODE OFF CACHE BOOL "Disable simdjson developer targets" FORCE)
set(SIMDJSON_BUILD_STATIC_LIB OFF CACHE BOOL "Build simdjson as a target dependency" FORCE)
set(SIMDJSON_BUILD_TESTS OFF CACHE BOOL "Disable simdjson tests" FORCE)
set(SIMDJSON_BUILD_BENCHMARKS OFF CACHE BOOL "Disable simdjson benchmarks" FORCE)
set(SIMDJSON_BUILD_EXAMPLES OFF CACHE BOOL "Disable simdjson examples" FORCE)

FetchContent_Declare(
  simdjson
  GIT_REPOSITORY "https://github.com/simdjson/simdjson.git"
  GIT_TAG        "610f14d2140d5e702e2dee27545e6f4bd28fd7e2"
)
FetchContent_MakeAvailable(simdjson)

# simdjson is a third-party dependency. Preserve its public include directories while
# marking them as SYSTEM for Heimdall consumers so its own headers do not emit project
# warning diagnostics under Heimdall's strict warning flags.
if (TARGET simdjson)
  get_target_property(_heimdall_simdjson_includes simdjson INTERFACE_INCLUDE_DIRECTORIES)
  if (_heimdall_simdjson_includes)
    set_property(TARGET simdjson APPEND PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES
      "${_heimdall_simdjson_includes}")
  endif ()
endif ()

# Dependency policy: heimdall_core is standard-library-only (see core/CMakeLists.txt
# and test/src/CorePolicySpec.cpp). simdjson, gtest and Google Benchmark are used
# only outside core: semantic module, LSP, tests and benches.
option(HEIMDALL_PROFILING "Instrument the load pipeline and record Perfetto traces (HEIMDALL_TRACE=<file>)" OFF)
if (HEIMDALL_PROFILING)
  add_subdirectory(vendor/perfetto)
endif ()

add_subdirectory(core)
add_subdirectory(profiling)
add_subdirectory(config)
add_subdirectory(semantic)
add_subdirectory(index)
add_subdirectory(analysis)
add_subdirectory(refactor)
add_subdirectory(src)
add_subdirectory(lsp)

if (HEIMDALL_BUILD_TESTS)
  enable_testing()
  include(CTest)
  add_subdirectory(test)
endif ()

if (HEIMDALL_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif ()

foreach (_heimdall_target IN ITEMS
    heimdall_core heimdall_semantic heimdall_config heimdall_profiling heimdall_index
    heimdall_analysis heimdall_refactor heimdall_cli heimdall_lsp heimdall heimdall-lsp
    Tests_run Cpp26ReflectionProbe CliSemanticFixture CoreBench SemanticBench WorkspaceBench
    LspLatencyBench SymbolBench DocumentMemoryBench RefactorBench ParserTruncationFuzz IndexBench
    MacroBench)
  if (TARGET ${_heimdall_target})
    heimdall_enable_warnings(${_heimdall_target})
  endif ()
endforeach ()
