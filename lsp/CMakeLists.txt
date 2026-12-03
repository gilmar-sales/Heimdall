# heimdall_lsp: internal, non-installed static library holding the LSP server logic so the
# executable and tests share one build. simdjson stays PRIVATE (link-only); consumers that
# include JsonRpc.hpp/Server.hpp (tests) link simdjson themselves.
add_library(heimdall_lsp STATIC
  BackgroundBatch.cpp
  BackgroundBatch.hpp
  IndexProgress.hpp
  Document.cpp
  JsonRpc.cpp
  MacroProtocol.cpp
  SemanticTokens.cpp
  Server.cpp
  SymbolProtocol.cpp
  WorkspaceFiles.cpp
  WorkspaceSymbolIndex.cpp
)
add_library(heimdall::lsp ALIAS heimdall_lsp)

target_include_directories(heimdall_lsp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(heimdall_lsp
  PUBLIC heimdall::index heimdall::refactor heimdall::config heimdall::profiling
  PRIVATE simdjson::simdjson)
target_compile_features(heimdall_lsp PUBLIC cxx_std_26)

target_precompile_headers(heimdall_lsp PRIVATE
  ${PROJECT_SOURCE_DIR}/cmake/pch.hpp
)

# heimdall-lsp: JSON-RPC stdio server executable.
add_executable(heimdall-lsp main.cpp)
target_link_libraries(heimdall-lsp PRIVATE heimdall::lsp simdjson::simdjson)
target_compile_features(heimdall-lsp PRIVATE cxx_std_26)

target_precompile_headers(heimdall-lsp PRIVATE
  ${PROJECT_SOURCE_DIR}/cmake/pch.hpp
)
