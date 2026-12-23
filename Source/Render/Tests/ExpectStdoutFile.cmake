# Source/Render/Tests/ExpectStdoutFile.cmake
# Runs `TOOL --frames ten --stdout-file OUTPUT_FILE` (a usage error) and checks that the file says why and ends with the code.
# usage: cmake -DTOOL=<prismlab_render> -DOUTPUT_FILE=<file> -P ExpectStdoutFile.cmake
file(REMOVE "${OUTPUT_FILE}")
execute_process(COMMAND "${TOOL}" --caps --frames ten --stdout-file "${OUTPUT_FILE}" RESULT_VARIABLE exitCode)
if(NOT exitCode EQUAL 2)
    message(FATAL_ERROR "exit code ${exitCode}, expected 2")
endif()
file(READ "${OUTPUT_FILE}" text)
foreach(expected "--frames ten: expected a whole number" "EXIT=2")
    string(FIND "${text}" "${expected}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "the file does not match: no '${expected}' in:\n${text}")
    endif()
endforeach()
