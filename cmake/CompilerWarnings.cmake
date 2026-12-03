include_guard(GLOBAL)

option(HEIMDALL_WARNINGS_AS_ERRORS "Treat compiler warnings as errors on first-party targets" OFF)

add_library(heimdall_warnings INTERFACE)
add_library(heimdall::warnings ALIAS heimdall_warnings)

if (MSVC)
  target_compile_options(heimdall_warnings INTERFACE /W4 /permissive-)
  if (HEIMDALL_WARNINGS_AS_ERRORS)
    target_compile_options(heimdall_warnings INTERFACE /WX)
  endif ()
elseif (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(heimdall_warnings INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wformat=2)
  if (HEIMDALL_WARNINGS_AS_ERRORS)
    target_compile_options(heimdall_warnings INTERFACE -Werror)
  endif ()
endif ()

function (heimdall_enable_warnings target)
  if (NOT TARGET ${target})
    message(FATAL_ERROR "heimdall_enable_warnings: '${target}' is not a target")
  endif ()
  get_target_property(_heimdall_type ${target} TYPE)
  if (_heimdall_type STREQUAL "INTERFACE_LIBRARY")
    target_link_libraries(${target} INTERFACE heimdall::warnings)
  else ()
    target_link_libraries(${target} PRIVATE heimdall::warnings)
  endif ()
endfunction ()
