# Tools/Common/SourceHash.cmake
# The source hash of a tool (metagen, codeformat, PrismLabLint): it says from which sources a program was built.
#
# Why:
#   - A program from another machine or a release archive is used when it fits this checkout.
#     That holds whatever the dates of the files are.
#
# Functions:
#   tool_source_files(<tool> <out>)            the files of ToolSources.txt for the tool; empty outside the repository
#   tool_source_hash(<tool> <out>)             their hash; "unknown" without files
#   tool_embed_source_hash(<target> <tool> <library>...)
#                                              the target can include SourceHash.h, which defines TOOL_SOURCE_HASH; the
#                                              libraries are those with the rest of the tool's sources
#   tool_is_current(<program> <tool> <out>)    ON when `<program> --source-hash` runs here and prints the hash of this checkout
#
# The hash:
#   - It is the SHA-256 of one line "<path in lower case> <SHA-256 of the text>" per file, sorted by path.
#   - CRLF counts as LF, so every checkout gives the same value.
#   - Tools/ToolSources.py computes the same in Python (Tools/TestToolSources.py compares).
#
# As a script it writes the header:  cmake -DTOOL=<tool> -DOUTPUT=<SourceHash.h> -P SourceHash.cmake
get_filename_component(TOOL_SOURCE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(TOOL_SOURCE_LIST "${CMAKE_CURRENT_LIST_DIR}/ToolSources.txt")
set(TOOL_SOURCE_SCRIPT "${CMAKE_CURRENT_LIST_FILE}")
set(TOOL_SOURCE_HASH_TIMEOUT_SECONDS 10) # a program that waits for input is not one of ours
set(TOOL_SOURCE_GLOB_OPTIONS "")
if(NOT CMAKE_SCRIPT_MODE_FILE)
    set(TOOL_SOURCE_GLOB_OPTIONS CONFIGURE_DEPENDS) # a file added or removed later configures again; a script cannot ask for it
endif()

function(tool_source_files tool out)
    set(files "")
    file(STRINGS "${TOOL_SOURCE_LIST}" rows REGEX "^${tool} ")
    foreach(row IN LISTS rows)
        string(REGEX REPLACE "^${tool} +" "" path "${row}")
        set(absolute "${TOOL_SOURCE_ROOT}/${path}")
        if(IS_DIRECTORY "${absolute}")
            file(GLOB_RECURSE found LIST_DIRECTORIES false ${TOOL_SOURCE_GLOB_OPTIONS}
                "${absolute}/*.h" "${absolute}/*.cpp" "${absolute}/*.inl" "${absolute}/*.cmake" "${absolute}/*.txt")
            list(APPEND files ${found})
        elseif(EXISTS "${absolute}")
            list(APPEND files "${absolute}")
        else()
            # the tool's folder was copied out of the repository: it has no hash there
            set(${out} "" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out} "${files}" PARENT_SCOPE)
endfunction()

function(tool_source_hash tool out)
    tool_source_files(${tool} files)
    set(lines "")
    foreach(path IN LISTS files)
        file(READ "${path}" text)
        string(REPLACE "\r\n" "\n" text "${text}")
        string(SHA256 textHash "${text}")
        file(RELATIVE_PATH relative "${TOOL_SOURCE_ROOT}" "${path}")
        string(TOLOWER "${relative}" relative)
        list(APPEND lines "${relative} ${textHash}")
    endforeach()
    if(NOT lines)
        set(${out} "unknown" PARENT_SCOPE)
        return()
    endif()
    list(SORT lines)
    list(JOIN lines "\n" text)
    string(SHA256 hash "${text}\n")
    set(${out} "${hash}" PARENT_SCOPE)
endfunction()

# The header is made while building, not while configuring: an edited source gives a new hash also without a new configure.
# A build tool goes by dates, and an unpacked source can be older than the object files of the version before it. So a configure
# that finds another hash compiles the libraries and everything that links them again, through the changed definition. The
# scripts always configure before they build.
function(tool_embed_source_hash target tool)
    tool_source_files(${tool} files)
    set(folder "${CMAKE_CURRENT_BINARY_DIR}/SourceHash/${tool}")
    tool_source_hash(${tool} hash)
    file(CONFIGURE OUTPUT "${folder}/Configured.txt" CONTENT "${hash}\n" @ONLY)
    foreach(library IN LISTS ARGN)
        target_compile_definitions(${library} PUBLIC "TOOL_SOURCES_AT_CONFIGURE_${tool}=\"${hash}\"")
    endforeach()
    add_custom_command(
        OUTPUT "${folder}/SourceHash.h"
        COMMAND "${CMAKE_COMMAND}" "-DTOOL=${tool}" "-DOUTPUT=${folder}/SourceHash.h" -P "${TOOL_SOURCE_SCRIPT}"
        DEPENDS ${files} "${folder}/Configured.txt" "${TOOL_SOURCE_SCRIPT}" "${TOOL_SOURCE_LIST}"
        COMMENT "source hash of ${tool}"
        VERBATIM)
    target_sources(${target} PRIVATE "${folder}/SourceHash.h")
    target_include_directories(${target} PRIVATE "${folder}")
endfunction()

function(tool_is_current program tool out)
    set(${out} OFF PARENT_SCOPE)
    execute_process(
        COMMAND "${program}" --source-hash
        TIMEOUT ${TOOL_SOURCE_HASH_TIMEOUT_SECONDS}
        RESULT_VARIABLE code
        OUTPUT_VARIABLE printed
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT "${code}" STREQUAL "0")
        return() # an older program without the option, or one built for another system
    endif()
    tool_source_hash(${tool} hash)
    if(NOT hash STREQUAL "unknown" AND "${printed}" STREQUAL "${hash}")
        set(${out} ON PARENT_SCOPE)
    endif()
endfunction()

if(CMAKE_SCRIPT_MODE_FILE AND CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    if(NOT TOOL OR NOT OUTPUT)
        message(FATAL_ERROR "usage: cmake -DTOOL=<tool> -DOUTPUT=<SourceHash.h> -P SourceHash.cmake")
    endif()
    tool_source_hash(${TOOL} hash)
    file(WRITE "${OUTPUT}"
        "// Generated by Tools/Common/SourceHash.cmake. Do not edit.\n"
        "#pragma once\n\n"
        "// The sources ${TOOL} was built from (`${TOOL} --source-hash`).\n"
        "inline constexpr const char* TOOL_SOURCE_HASH = \"${hash}\";\n")
endif()
