# Source/Reflect/Cmake/MetagenTool.cmake
# Provides the `metagen` executable target that metagen_target() (Metagen.cmake) runs.
# Otherwise it stops the configure with a message that says how to get one.
#
# Three cases:
#   - METAGEN_EXECUTABLE is set: that file (a metagen built for the build host) is imported as the target.
#   - A cross build to another OS (Android, OpenHarmony/HarmonyOS) without METAGEN_EXECUTABLE: FATAL_ERROR.
#     A metagen built for the target could not run on this machine.
#   - Otherwise Tools/Metagen is added with add_subdirectory and built with the same compiler as everything else.
#     The exception is a build without tests that finds a copy in Tools/Bin built from the same sources (see below).
#
# Who calls it: Source/Reflect/CMakeLists.txt includes it. Source/Reflect/Tests/Cmake checks the three error messages.

# metagen source: Tools/Metagen in the repository root.
set(ENGINE_METAGEN_DIR "" CACHE PATH "Tools/Metagen source folder; empty = Tools/Metagen of this repository")
set(metagenDir "${ENGINE_METAGEN_DIR}")
if(NOT metagenDir)
    set(candidate "${CMAKE_CURRENT_LIST_DIR}/../../../Tools/Metagen")
    if(EXISTS "${candidate}/CMakeLists.txt")
        get_filename_component(metagenDir "${candidate}" ABSOLUTE)
    endif()
endif()
# Every build generates code, so a configure without metagen is an error.
# A cross build to another OS (Android, OpenHarmony/HarmonyOS) cannot run a metagen built for its target, so it gets one built for
# the build host, the way LLVM cross builds take a host llvm-tblgen through LLVM_TABLEGEN or LLVM_NATIVE_TOOL_DIR
# (https://llvm.org/docs/CMake.html). Tools/Toolchains.py builds it and passes it in; Docs/Modules/Reflect.md explains.
set(METAGEN_EXECUTABLE "" CACHE FILEPATH "metagen built for the build host; required when cross-compiling to another OS (Tools/Toolchains.py host-metagen)")
set(METAGEN_HOST_STEP "python -I Tools/Toolchains.py host-metagen (Tools/Check.py and Tools/Android.py run it for you)")
# A build without tests can use a copy in Tools/Bin (git-ignored, outside Build/, so a clean keeps it).
#
# The copy:
#   - It is used only when `Metagen --source-hash` says it was built from the sources of this checkout.
#     The hash comes from Tools/Common/SourceHash.cmake. The dates of the files do not matter.
#   - It comes from the tools archive of a release, `python -I Tools/Toolchains.py host-metagen` or the "build tools" tasks.
#   - Without a matching copy, the last case below builds metagen with the rest.
#
# A build with tests always builds it, because MetagenTests compile the same library.
# They check the metagen that this compiler makes.
include("${CMAKE_CURRENT_LIST_DIR}/../../../Tools/Common/SourceHash.cmake")
get_filename_component(metagenOwnDir "${CMAKE_CURRENT_LIST_DIR}/../../../Tools/Metagen" ABSOLUTE)
set(metagenStableProgram "")
if(NOT METAGEN_EXECUTABLE AND NOT ENGINE_BUILD_TESTS AND "${metagenDir}" STREQUAL "${metagenOwnDir}")
    set(metagenSuffix "")
    if(CMAKE_HOST_WIN32)
        set(metagenSuffix ".exe")
    endif()
    set(metagenStableCandidate "${CMAKE_CURRENT_LIST_DIR}/../../../Tools/Bin/Metagen${metagenSuffix}")
    if(EXISTS "${metagenStableCandidate}")
        tool_is_current("${metagenStableCandidate}" Metagen metagenIsCurrent)
        if(metagenIsCurrent)
            set(metagenStableProgram "${metagenStableCandidate}")
            message(STATUS "Source/Reflect: metagen from ${metagenStableCandidate} (built from the sources of this checkout)")
        else()
            message(STATUS "Source/Reflect: ${metagenStableCandidate} was not built from the sources of this checkout; building metagen")
        endif()
    endif()
endif()
if(NOT TARGET Metagen AND (METAGEN_EXECUTABLE OR metagenStableProgram))
    set(metagenImported "${METAGEN_EXECUTABLE}")
    if(NOT metagenImported)
        set(metagenImported "${metagenStableProgram}")
    endif()
    if(NOT EXISTS "${metagenImported}")
        message(FATAL_ERROR "Source/Reflect: METAGEN_EXECUTABLE=${METAGEN_EXECUTABLE} does not exist. Build it with ${METAGEN_HOST_STEP}.")
    endif()
    if(METAGEN_EXECUTABLE AND "${metagenDir}" STREQUAL "${metagenOwnDir}")
        tool_is_current("${METAGEN_EXECUTABLE}" Metagen metagenIsCurrent)
        if(NOT metagenIsCurrent)
            message(WARNING "Source/Reflect: METAGEN_EXECUTABLE=${METAGEN_EXECUTABLE} was not built from the sources of this checkout, so "
                            "the generated code can be out of date. Build it again with ${METAGEN_HOST_STEP}.")
        endif()
    endif()
    # The build runs its own copy of the program. An unpacked program keeps the date of its archive, so its date does not show
    # that it was replaced. The copy gets a new date when its bytes change, and the code is then generated again. A program that
    # is replaced between two configures is not used until the next configure has checked it here.
    get_filename_component(metagenName "${metagenImported}" NAME)
    set(metagenCopy "${CMAKE_BINARY_DIR}/Tools/Metagen/Imported/${metagenName}")
    file(SHA256 "${metagenImported}" metagenBytes)
    set(metagenCopiedBytes "")
    if(EXISTS "${metagenCopy}")
        file(SHA256 "${metagenCopy}" metagenCopiedBytes)
    endif()
    if(NOT metagenBytes STREQUAL metagenCopiedBytes)
        file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/Tools/Metagen/Imported")
        file(COPY_FILE "${metagenImported}" "${metagenCopy}")
        file(TOUCH "${metagenCopy}")
    endif()
    # A changed source or program triggers a new configure. If the program in Tools/Bin no longer matches the sources, that
    # configure ignores it and the last case below builds metagen.
    tool_source_files(Metagen metagenSources)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${metagenImported}" ${metagenSources})
    add_executable(Metagen IMPORTED GLOBAL)
    set_property(TARGET Metagen PROPERTY IMPORTED_LOCATION "${metagenCopy}")
elseif(NOT TARGET Metagen AND CMAKE_CROSSCOMPILING AND NOT CMAKE_SYSTEM_NAME STREQUAL CMAKE_HOST_SYSTEM_NAME)
    message(FATAL_ERROR "Source/Reflect: cross-compiling to ${CMAKE_SYSTEM_NAME} needs metagen built for this host, and "
                        "METAGEN_EXECUTABLE is empty. Build it with ${METAGEN_HOST_STEP}, then configure again with "
                        "-DMETAGEN_EXECUTABLE=<path of the metagen executable it prints>.")
elseif(NOT TARGET Metagen)
    if(NOT metagenDir OR NOT EXISTS "${metagenDir}/CMakeLists.txt")
        message(FATAL_ERROR "Source/Reflect: Tools/Metagen not found in the repository (set ENGINE_METAGEN_DIR to its folder, "
                            "or METAGEN_EXECUTABLE to a built metagen); every build generates its reflection code.")
    endif()
    set(METAGEN_BUILD_TESTS ${ENGINE_BUILD_TESTS} CACHE BOOL "Build MetagenTests and MetagenBench")
    set(METAGEN_WARNINGS_AS_ERRORS ${ENGINE_WARNINGS_AS_ERRORS} CACHE BOOL "" FORCE)
    add_subdirectory("${metagenDir}" "${CMAKE_BINARY_DIR}/Tools/Metagen")
endif()
