# Source/Editor/Tests/ExpectAutosaveAfterDeviceLoss.cmake
# A lost Vulkan device that cannot be made again ends the editor without a question.
#
# What must be safe:
#   - The recovery itself may take the process down.
#   - Unsaved work must be in an autosave file by then.
#
# The run:
#   - It is headless, and its autosave folder is FOLDER (PRISMLAB_TEST_AUTOSAVE_FOLDER).
#   - The editor adds a node before the loss so that there is unsaved work.
#   - The scene is a material document: the demo scenes have no file type, so they are never saved.
#
# USAGE: cmake -DEDITOR=<PrismLabEditor> -DFOLDER=<empty or new folder> -DRECOVERY=<1 or crash>
#        -DEXPECTED_EXIT=<exit code> -P ExpectAutosaveAfterDeviceLoss.cmake
file(REMOVE_RECURSE "${FOLDER}")
file(MAKE_DIRECTORY "${FOLDER}")
set(ENV{PRISMLAB_FAIL_DEVICE_RECOVERY} "${RECOVERY}")
set(ENV{PRISMLAB_TEST_AUTOSAVE_FOLDER} "${FOLDER}/")
execute_process(COMMAND "${EDITOR}" --smoke --renderer vulkan-native --scene material_empty --inject-device-loss 2
                RESULT_VARIABLE exitCode OUTPUT_VARIABLE standardOutput ERROR_VARIABLE standardError)
message("${standardOutput}${standardError}")
if("${exitCode}" STREQUAL "77")
    message("skipped: no native Vulkan here")
    return()
endif()
if(NOT "${exitCode}" STREQUAL "${EXPECTED_EXIT}")
    message(FATAL_ERROR "expected exit code ${EXPECTED_EXIT}, got ${exitCode}")
endif()
file(GLOB autosaves "${FOLDER}/*.prismdoc")
if(NOT autosaves)
    message(FATAL_ERROR "the run ended without an autosave of its unsaved work")
endif()
message("autosave written: ${autosaves}")
