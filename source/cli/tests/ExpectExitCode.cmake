# source/cli/tests/ExpectExitCode.cmake
# Runs a command and fails unless its exit code is EXPECTED_EXIT_CODE. A test that expects a failing exit code cannot use
# CTest's WILL_FAIL: that passes for any non-zero code, a crash included.
# USAGE: cmake -DEXPECTED_EXIT_CODE=1 -DCOMMAND_LINE="prismlab_cli;--import-mtlx;a.mtlx" -P ExpectExitCode.cmake
execute_process(COMMAND ${COMMAND_LINE} RESULT_VARIABLE actualExitCode OUTPUT_VARIABLE standardOutput ERROR_VARIABLE standardError)
message("${standardOutput}${standardError}")
if(NOT "${actualExitCode}" STREQUAL "${EXPECTED_EXIT_CODE}")
    message(FATAL_ERROR "expected exit code ${EXPECTED_EXIT_CODE}, got ${actualExitCode}")
endif()
