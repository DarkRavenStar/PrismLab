# Source/CLI/Tests/ExpectHLSLFile.cmake
# Runs PrismLabCLI with --hlsl and checks its result.
#
# Fails unless:
#   - The exit code is 0.
#   - The output says "compile: ok".
#   - The written file holds the generated HLSL: the surface struct and the swatch pixel shader entry point.
#     Both come from the material compiler.
#
# Options:
#   - ALSO_EXPECTED is one more text the file must hold.
#   - With DXC (the path of dxc) the file's swatch shader must compile.
#
# USAGE:
#   cmake "-DCOMMAND_LINE=PrismLabCLI;--import-mtlx;a.mtlx;--hlsl;a.hlsl" -DHLSL_FILE=a.hlsl -P ExpectHLSLFile.cmake
file(REMOVE "${HLSL_FILE}") # a file of an older run must not pass
execute_process(COMMAND ${COMMAND_LINE} RESULT_VARIABLE actualExitCode OUTPUT_VARIABLE standardOutput ERROR_VARIABLE standardError)
message("${standardOutput}${standardError}")
if(NOT "${actualExitCode}" STREQUAL "0")
    message(FATAL_ERROR "expected exit code 0, got ${actualExitCode}")
endif()
if(NOT "${standardOutput}" MATCHES "compile: ok")
    message(FATAL_ERROR "the output does not say 'compile: ok'")
endif()
if(NOT EXISTS "${HLSL_FILE}")
    message(FATAL_ERROR "${HLSL_FILE} was not written")
endif()
file(READ "${HLSL_FILE}" hlslText)
foreach(expectedText "struct MaterialSurface" "PrismSwatchPS" ${ALSO_EXPECTED})
    string(FIND "${hlslText}" "${expectedText}" foundAt)
    if(foundAt EQUAL -1)
        message(FATAL_ERROR "${HLSL_FILE} has no '${expectedText}'")
    endif()
endforeach()

if(DXC)
    execute_process(COMMAND "${DXC}" -T ps_6_0 -E PrismSwatchPS -Fo "${HLSL_FILE}.dxil" "${HLSL_FILE}" RESULT_VARIABLE dxcExitCode
                    OUTPUT_VARIABLE dxcOutput ERROR_VARIABLE dxcError)
    message("${dxcOutput}${dxcError}")
    if(NOT dxcExitCode EQUAL 0)
        message(FATAL_ERROR "${HLSL_FILE} does not compile")
    endif()
endif()
