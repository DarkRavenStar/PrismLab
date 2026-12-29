# Tools/Common/PublishTool.cmake
# Copies a built tool to Tools/Bin after a Release build; another configuration copies nothing.
#   cmake -DPROGRAM=<built program> -DFOLDER=<target folder> -DCONFIG=<configuration> -P PublishTool.cmake
#
# When the copy fails:
#   - It does not fail the build: an editor may be running the program there.
#   - The scripts then see that it was built from other sources and use the one of the build folder.
if(CONFIG STREQUAL "Release")
    get_filename_component(name "${PROGRAM}" NAME)
    file(MAKE_DIRECTORY "${FOLDER}")
    file(COPY_FILE "${PROGRAM}" "${FOLDER}/${name}" RESULT result ONLY_IF_DIFFERENT)
    if(result)
        message(STATUS "${FOLDER}/${name} was not replaced (${result}); close the program that uses it and build again")
    endif()
endif()
