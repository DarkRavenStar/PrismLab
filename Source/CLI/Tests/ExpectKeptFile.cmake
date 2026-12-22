# Source/CLI/Tests/ExpectKeptFile.cmake
# Runs a command line that is a usage error and fails unless the exit code is 2 and the file it names as output is left as it
# was.
# USAGE: cmake "-DCOMMAND_LINE=prismlab_cli;in.mtlx;--export-mtlx;out.mtlx" -DKEPT_FILE=out.mtlx -P ExpectKeptFile.cmake
file(WRITE "${KEPT_FILE}" "the file that was there")
execute_process(COMMAND ${COMMAND_LINE} RESULT_VARIABLE actualExitCode OUTPUT_VARIABLE standardOutput ERROR_VARIABLE standardError)
message("${standardOutput}${standardError}")
file(READ "${KEPT_FILE}" keptText)
if(NOT "${keptText}" STREQUAL "the file that was there")
    message(FATAL_ERROR "${KEPT_FILE} was overwritten (exit code ${actualExitCode})")
endif()
if(NOT "${actualExitCode}" STREQUAL "2")
    message(FATAL_ERROR "expected exit code 2, got ${actualExitCode}")
endif()
