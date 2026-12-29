# Source/CLI/Tests/ExpectExitCode.cmake
# Runs a command and fails unless its exit code is EXPECTED_EXIT_CODE.
#
# Why not the CTest properties:
#   - A test that expects a failing exit code cannot use CTest's WILL_FAIL: that passes for any non-zero code, a crash included.
#   - This script also replaces PASS_REGULAR_EXPRESSION, which makes CTest ignore the exit code.
#   - With that, a tool that prints the line and then crashes would pass.
#   - Here both the exit code and, when EXPECTED_OUTPUT is given, a regular expression on the text must match.
#
# USAGE: cmake -DEXPECTED_EXIT_CODE=1 [-DEXPECTED_OUTPUT="compile: ok"] -DCOMMAND_LINE="PrismLabCLI;--import-mtlx;a.mtlx" -P ExpectExitCode.cmake
if(NOT DEFINED EXPECTED_EXIT_CODE)
    set(EXPECTED_EXIT_CODE 0)
endif()
execute_process(COMMAND ${COMMAND_LINE} RESULT_VARIABLE actualExitCode OUTPUT_VARIABLE standardOutput ERROR_VARIABLE standardError)
message("${standardOutput}${standardError}")
if(NOT "${actualExitCode}" STREQUAL "${EXPECTED_EXIT_CODE}")
    message(FATAL_ERROR "expected exit code ${EXPECTED_EXIT_CODE}, got ${actualExitCode}")
endif()
if(DEFINED EXPECTED_OUTPUT AND NOT "${standardOutput}${standardError}" MATCHES "${EXPECTED_OUTPUT}")
    message(FATAL_ERROR "the output does not match '${EXPECTED_OUTPUT}'")
endif()
