# Source/Reflect/Cmake/MetagenTool.cmake
# Provides the `metagen` executable target that metagen_target() (Metagen.cmake) runs, or stops the configure with a message
# that says how to get one. Three cases:
# - METAGEN_EXECUTABLE is set: that file (a metagen built for the build host) is imported as the target.
# - A cross build to another OS (Android, OpenHarmony) without METAGEN_EXECUTABLE: FATAL_ERROR, because a metagen built for
#   the target could not run on this machine.
# - Otherwise Tools/Metagen is added with add_subdirectory and built with the same compiler as everything else. Except when
#   a builds without tests finds a current copy in Tools/bin (see below).
# Included by Source/Reflect/CMakeLists.txt; Source/Reflect/Tests/Cmake checks the three error messages.

# metagen source: Tools/Metagen in the repository root.
set(ENGINE_METAGEN_DIR "" CACHE PATH "Tools/Metagen source folder; empty = Tools/Metagen of this repository")
set(metagenDir "${ENGINE_METAGEN_DIR}")
if(NOT metagenDir)
    set(candidate "${CMAKE_CURRENT_LIST_DIR}/../../../Tools/Metagen")
    if(EXISTS "${candidate}/CMakeLists.txt")
        get_filename_component(metagenDir "${candidate}" ABSOLUTE)
    endif()
endif()
# Code generation is part of every build: a build without metagen is a configure error, not a build with less in it.
# A cross build to another OS (Android, OpenHarmony) cannot run a metagen built for its target, so it gets one built for
# the build host, the way LLVM cross builds take a host llvm-tblgen through LLVM_TABLEGEN or LLVM_NATIVE_TOOL_DIR
# (https://llvm.org/docs/CMake.html). Tools/Toolchains.py builds it and passes it in; Docs/Modules/Reflect.md explains.
set(METAGEN_EXECUTABLE "" CACHE FILEPATH "metagen built for the build host; required when cross-compiling to another OS (Tools/Toolchains.py host-metagen)")
set(METAGEN_HOST_STEP "python -I Tools/Toolchains.py host-metagen (Tools/Check.py and Tools/Android.py run it for you)")
# A copy in Tools/bin (git-ignored, outside build/: a clean keeps it) serves the builds that do not build metagen's own tests,
# when it is newer than every source it is built from; it is made by `python -I Tools/Toolchains.py host-metagen` or the
# "build tools" tasks. Stale or missing: the case below builds metagen with the rest, as before.
set(metagenStableProgram "")
if(NOT METAGEN_EXECUTABLE AND NOT ENGINE_BUILD_TESTS AND metagenDir)
    set(metagenSuffix "")
    if(CMAKE_HOST_WIN32)
        set(metagenSuffix ".exe")
    endif()
    set(metagenStableCandidate "${CMAKE_CURRENT_LIST_DIR}/../../../Tools/bin/metagen${metagenSuffix}")
    if(EXISTS "${metagenStableCandidate}")
        file(GLOB_RECURSE metagenSources "${metagenDir}/Src/*" "${CMAKE_CURRENT_LIST_DIR}/../../../Tools/Common/*")
        list(APPEND metagenSources "${metagenDir}/CMakeLists.txt")
        set(metagenIsCurrent ON)
        foreach(source IN LISTS metagenSources)
            if("${source}" IS_NEWER_THAN "${metagenStableCandidate}")  # also true when the times are equal: stale is the safe side
                set(metagenIsCurrent OFF)
                break()
            endif()
        endforeach()
        if(metagenIsCurrent)
            set(metagenStableProgram "${metagenStableCandidate}")
            message(STATUS "Source/Reflect: metagen from ${metagenStableCandidate} (newer than its sources)")
            # a changed source reconfigures, and the copy is then stale and the build below compiles metagen. A file added
            # or removed under Tools/Metagen/Src is not seen until the next configure (run build-tools after such a change).
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${metagenSources})
        endif()
    endif()
endif()
if(NOT TARGET metagen AND (METAGEN_EXECUTABLE OR metagenStableProgram))
    set(metagenImported "${METAGEN_EXECUTABLE}")
    if(NOT metagenImported)
        set(metagenImported "${metagenStableProgram}")
    endif()
    if(NOT EXISTS "${metagenImported}")
        message(FATAL_ERROR "Source/Reflect: METAGEN_EXECUTABLE=${METAGEN_EXECUTABLE} does not exist. Build it with ${METAGEN_HOST_STEP}.")
    endif()
    add_executable(metagen IMPORTED GLOBAL)
    set_property(TARGET metagen PROPERTY IMPORTED_LOCATION "${metagenImported}")
elseif(NOT TARGET metagen AND CMAKE_CROSSCOMPILING AND NOT CMAKE_SYSTEM_NAME STREQUAL CMAKE_HOST_SYSTEM_NAME)
    message(FATAL_ERROR "Source/Reflect: cross-compiling to ${CMAKE_SYSTEM_NAME} needs metagen built for this host, and "
                        "METAGEN_EXECUTABLE is empty. Build it with ${METAGEN_HOST_STEP}, then configure again with "
                        "-DMETAGEN_EXECUTABLE=<path of the metagen executable it prints>.")
elseif(NOT TARGET metagen)
    if(NOT metagenDir OR NOT EXISTS "${metagenDir}/CMakeLists.txt")
        message(FATAL_ERROR "Source/Reflect: Tools/Metagen not found in the repository (set ENGINE_METAGEN_DIR to its folder, "
                            "or METAGEN_EXECUTABLE to a built metagen); every build generates its reflection code.")
    endif()
    set(METAGEN_BUILD_TESTS ${ENGINE_BUILD_TESTS} CACHE BOOL "Build metagen_tests and metagen_bench")
    set(METAGEN_WARNINGS_AS_ERRORS ${ENGINE_WARNINGS_AS_ERRORS} CACHE BOOL "" FORCE)
    add_subdirectory("${metagenDir}" "${CMAKE_BINARY_DIR}/tools/metagen")
endif()
