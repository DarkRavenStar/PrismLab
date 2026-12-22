# Source/CLI/Tests/ExpectUnicodePaths.cmake
# File names outside ASCII: exports the sample material to such a name, imports it again and writes its HLSL. Both files must
# appear under exactly the names given, so the program read its arguments as the Unicode text they are.
# USAGE: cmake -DPROGRAM=prismlab_cli -DDIRECTORY=<build folder> -P ExpectUnicodePaths.cmake
set(materialFile "${DIRECTORY}/cli_é_π_日.mtlx")
set(shaderFile "${DIRECTORY}/cli_é_π_日.hlsl")
file(REMOVE "${materialFile}" "${shaderFile}") # files of an older run must not pass

execute_process(COMMAND ${PROGRAM} --export-mtlx "${materialFile}" RESULT_VARIABLE exportExitCode OUTPUT_VARIABLE exportOutput
                ERROR_VARIABLE exportError)
message("${exportOutput}${exportError}")
if(NOT "${exportExitCode}" STREQUAL "0" OR NOT EXISTS "${materialFile}")
    message(FATAL_ERROR "the export did not write ${materialFile} (exit code ${exportExitCode})")
endif()

execute_process(COMMAND ${PROGRAM} --import-mtlx "${materialFile}" --hlsl "${shaderFile}" RESULT_VARIABLE importExitCode
                OUTPUT_VARIABLE importOutput ERROR_VARIABLE importError)
message("${importOutput}${importError}")
if(NOT "${importExitCode}" STREQUAL "0" OR NOT EXISTS "${shaderFile}")
    message(FATAL_ERROR "the import did not write ${shaderFile} (exit code ${importExitCode})")
endif()
