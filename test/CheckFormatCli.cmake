set(input "${TEST_DIRECTORY}/format-check-input.cpp")
file(WRITE "${input}" "int main(){\nreturn 0;\n}\n")

execute_process(
  COMMAND "${HEIMDALL_EXECUTABLE}" format --check --config "${FORMAT_CONFIG}" "${input}"
  RESULT_VARIABLE check_result
  ERROR_VARIABLE check_error
)
if (check_result EQUAL 0 OR NOT check_error MATCHES "is not formatted")
  file(REMOVE "${input}")
  message(FATAL_ERROR "format --check did not reject an unformatted file: ${check_error}")
endif ()

execute_process(
  COMMAND "${HEIMDALL_EXECUTABLE}" format --write --config "${FORMAT_CONFIG}" "${input}"
  RESULT_VARIABLE write_result
  ERROR_VARIABLE write_error
)
if (NOT write_result EQUAL 0)
  file(REMOVE "${input}")
  message(FATAL_ERROR "format --write failed: ${write_error}")
endif ()

execute_process(
  COMMAND "${HEIMDALL_EXECUTABLE}" format --check --config "${FORMAT_CONFIG}" "${input}"
  RESULT_VARIABLE formatted_check_result
  ERROR_VARIABLE formatted_check_error
)
file(REMOVE "${input}")
if (NOT formatted_check_result EQUAL 0)
  message(FATAL_ERROR "format --check rejected formatted output: ${formatted_check_error}")
endif ()
