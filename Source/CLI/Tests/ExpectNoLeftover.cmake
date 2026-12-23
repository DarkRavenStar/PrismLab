# Source/CLI/Tests/ExpectNoLeftover.cmake
# cmake -DPROGRAM=<prismlab_cli> -DDIRECTORY=<scratch folder> -P ExpectNoLeftover.cmake
# Exports onto a name that a folder has. The run must end with exit code 1, give a reason and leave nothing beside the folder.

file(REMOVE_RECURSE "${DIRECTORY}")
file(MAKE_DIRECTORY "${DIRECTORY}/taken.mtlx")
execute_process(COMMAND "${PROGRAM}" --export-mtlx "${DIRECTORY}/taken.mtlx" RESULT_VARIABLE exitCode ERROR_VARIABLE errors)

if(NOT exitCode EQUAL 1)
    message(FATAL_ERROR "expected exit code 1, got ${exitCode}")
endif()

if(NOT errors MATCHES "taken.mtlx: [A-Z_]+")
    message(FATAL_ERROR "no reason in the message: ${errors}")
endif()

file(GLOB entries RELATIVE "${DIRECTORY}" "${DIRECTORY}/*")

if(NOT entries STREQUAL "taken.mtlx")
    message(FATAL_ERROR "files left beside the target: ${entries}")
endif()
