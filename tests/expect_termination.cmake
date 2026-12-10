if(NOT EXISTS "${PROGRAM}")
  message(FATAL_ERROR "Missing test executable: ${PROGRAM}")
endif()
execute_process(COMMAND "${PROGRAM}" "${MODE}" RESULT_VARIABLE result
                OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 10)
# Windows abort exits with 3; POSIX reports the terminating signal as text.
if(NOT result STREQUAL "3" AND NOT result MATCHES "[Aa]bort")
  message(FATAL_ERROR "Expected abort, got ${result}: ${output} ${error}")
endif()
