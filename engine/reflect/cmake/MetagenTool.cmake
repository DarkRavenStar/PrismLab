# engine/reflect/cmake/MetagenTool.cmake
# Provides the `metagen` executable target that metagen_target() (Metagen.cmake) runs, or stops the configure with a message
# that says how to get one. Three cases:
# - METAGEN_EXECUTABLE is set: that file (a metagen built for the build host) is imported as the target.
# - A cross build to another OS (Android, OpenHarmony) without METAGEN_EXECUTABLE: FATAL_ERROR, because a metagen built for
#   the target could not run on this machine.
# - Otherwise tools/metagen is added with add_subdirectory and built with the same compiler as everything else.
# Included by engine/reflect/CMakeLists.txt; engine/reflect/tests/cmake checks the three error messages.

# metagen source: tools/metagen in the repository root (engine/ and tools/ are siblings).
set(ENGINE_METAGEN_DIR "" CACHE PATH "tools/metagen source folder; empty = tools/metagen of this repository")
set(metagenDir "${ENGINE_METAGEN_DIR}")
if(NOT metagenDir)
    foreach(candidate "${engine_SOURCE_DIR}/../tools/metagen" "${CMAKE_SOURCE_DIR}/tools/metagen")
        if(EXISTS "${candidate}/CMakeLists.txt")
            get_filename_component(metagenDir "${candidate}" ABSOLUTE)
            break()
        endif()
    endforeach()
endif()
# Code generation is part of every build: a build without metagen is a configure error, not a build with less in it.
# A cross build to another OS (Android, OpenHarmony) cannot run a metagen built for its target, so it gets one built for
# the build host, the way LLVM cross builds take a host llvm-tblgen through LLVM_TABLEGEN or LLVM_NATIVE_TOOL_DIR
# (https://llvm.org/docs/CMake.html). tools/toolchains.py builds it and passes it in; engine/reflect/README.md explains.
set(METAGEN_EXECUTABLE "" CACHE FILEPATH "metagen built for the build host; required when cross-compiling to another OS (tools/toolchains.py host-metagen)")
set(METAGEN_HOST_STEP "python -I tools/toolchains.py host-metagen (tools/check.py and tools/android.py run it for you)")
if(NOT TARGET metagen AND METAGEN_EXECUTABLE)
    if(NOT EXISTS "${METAGEN_EXECUTABLE}")
        message(FATAL_ERROR "engine/reflect: METAGEN_EXECUTABLE=${METAGEN_EXECUTABLE} does not exist. Build it with ${METAGEN_HOST_STEP}.")
    endif()
    add_executable(metagen IMPORTED GLOBAL)
    set_property(TARGET metagen PROPERTY IMPORTED_LOCATION "${METAGEN_EXECUTABLE}")
elseif(NOT TARGET metagen AND CMAKE_CROSSCOMPILING AND NOT CMAKE_SYSTEM_NAME STREQUAL CMAKE_HOST_SYSTEM_NAME)
    message(FATAL_ERROR "engine/reflect: cross-compiling to ${CMAKE_SYSTEM_NAME} needs metagen built for this host, and "
                        "METAGEN_EXECUTABLE is empty. Build it with ${METAGEN_HOST_STEP}, then configure again with "
                        "-DMETAGEN_EXECUTABLE=<path of the metagen executable it prints>.")
elseif(NOT TARGET metagen)
    if(NOT metagenDir OR NOT EXISTS "${metagenDir}/CMakeLists.txt")
        message(FATAL_ERROR "engine/reflect: tools/metagen not found next to engine/ (set ENGINE_METAGEN_DIR to its folder, "
                            "or METAGEN_EXECUTABLE to a built metagen); every build generates its reflection code.")
    endif()
    set(METAGEN_BUILD_TESTS ${ENGINE_BUILD_TESTS} CACHE BOOL "" FORCE)
    set(METAGEN_WARNINGS_AS_ERRORS ${ENGINE_WARNINGS_AS_ERRORS} CACHE BOOL "" FORCE)
    add_subdirectory("${metagenDir}" "${CMAKE_BINARY_DIR}/tools/metagen")
endif()
