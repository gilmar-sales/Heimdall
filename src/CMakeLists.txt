# heimdall_cli: internal, non-installed static library with the CLI modules (no GLOB).
add_library(heimdall_cli STATIC
  CliOptions.cpp
  FileDiscovery.cpp
  Init.cpp
  ModulePass.cpp
  Pipeline.cpp
  Reporting.cpp
)
add_library(heimdall::cli ALIAS heimdall_cli)

target_include_directories(heimdall_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(heimdall_cli PUBLIC heimdall::analysis heimdall::config heimdall::profiling)
target_compile_features(heimdall_cli PUBLIC cxx_std_26)

target_precompile_headers(heimdall_cli PRIVATE
  ${PROJECT_SOURCE_DIR}/cmake/pch.hpp
)

add_executable(heimdall cli.cpp)
target_link_libraries(heimdall PRIVATE heimdall::cli)
target_compile_features(heimdall PRIVATE cxx_std_26)

target_precompile_headers(heimdall PRIVATE
  ${PROJECT_SOURCE_DIR}/cmake/pch.hpp
)
