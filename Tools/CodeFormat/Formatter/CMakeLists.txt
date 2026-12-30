cmake_minimum_required(VERSION 3.25)
project(codeformat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The shared helpers (file reading and writing, the worker pool): Tools/Common, header-only.
if(NOT TARGET tools_common)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../../Common tools_common)
endif()

# The host root is searched two and then three folder levels above this one (CodeFormat in a repository's tools
# folder, or one level deeper as a submodule), or CodeFormat is built on its own.
# Engine helpers and thirdparty folders are looked up in that order, nearest first.
set(CODEFORMAT_HOST_ROOTS "${CMAKE_CURRENT_SOURCE_DIR}/../.." "${CMAKE_CURRENT_SOURCE_DIR}/../../..")

# Windows executables run as the invoking user (asInvoker manifest; a name such as "update" would otherwise trigger UAC).
# The helper comes from the host repository; CodeFormat built on its own simply has no manifest.
if(NOT COMMAND engine_embed_manifest)
    foreach(root IN LISTS CODEFORMAT_HOST_ROOTS)
        if(EXISTS "${root}/Cmake/EngineUtil.cmake")
            include("${root}/Cmake/EngineUtil.cmake")
            engine_enable_resources()
            break()
        endif()
    endforeach()
endif()

add_library(codeformat_core STATIC Src/CodeFormat.cpp Src/ConfigFile.cpp Src/Passes.cpp Src/LayoutPasses.cpp Src/WrappedListPass.cpp Src/BlankLinePasses.cpp Src/AuthorBreaks.cpp Src/FinalLayout.cpp Src/Document.cpp)
target_include_directories(codeformat_core PUBLIC Src)
target_link_libraries(codeformat_core PUBLIC tools_common)

# doctest for the tests: the host repository's ThirdParty/doctest (PrismLab), else TOOLS_DOCTEST_DIR.
# A build without doctest fails at configure time instead of silently skipping the tests; CODEFORMAT_BUILD_TESTS=OFF opts out.
option(CODEFORMAT_BUILD_TESTS "Build CodeFormatTests (needs doctest)" ON)
set(codeformat_default_doctest "")
foreach(root IN LISTS CODEFORMAT_HOST_ROOTS)
    if(codeformat_default_doctest STREQUAL "" AND EXISTS "${root}/ThirdParty/doctest/doctest/doctest.h")
        get_filename_component(codeformat_default_doctest "${root}/ThirdParty/doctest" ABSOLUTE)
    endif()
endforeach()
set(TOOLS_DOCTEST_DIR "${codeformat_default_doctest}" CACHE PATH "doctest repository folder (holds doctest/doctest.h)")
# A cache from another layout may hold a path that no longer exists: replace it with
# the found one instead of failing, but keep a cached path that does exist (an explicit -DTOOLS_DOCTEST_DIR).
if(NOT EXISTS "${TOOLS_DOCTEST_DIR}/doctest/doctest.h" AND NOT codeformat_default_doctest STREQUAL "")
    set(TOOLS_DOCTEST_DIR "${codeformat_default_doctest}" CACHE PATH "doctest repository folder (holds doctest/doctest.h)" FORCE)
endif()

add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
add_executable(CodeFormat Src/Main.cpp)
target_link_libraries(CodeFormat PRIVATE codeformat_core)
include("${CMAKE_CURRENT_SOURCE_DIR}/../../Common/SourceHash.cmake")
tool_embed_source_hash(CodeFormat CodeFormat codeformat_core)

add_executable(CodeFormatBench Bench/Bench.cpp)
target_link_libraries(CodeFormatBench PRIVATE codeformat_core)

if(COMMAND engine_embed_manifest)
    engine_embed_manifest(CodeFormat)
    engine_embed_manifest(CodeFormatBench)
endif()

# Inside a host repository (<repo>/Tools/CodeFormat/Formatter) a Release build copies codeformat into <repo>/Tools/Bin
# (git-ignored, outside every build folder): deleting Build/ keeps the tool. An empty CODEFORMAT_TOOLS_BIN_DIR turns it off.
set(codeformat_default_tools_bin "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../LintRules.toml")
    get_filename_component(codeformat_default_tools_bin "${CMAKE_CURRENT_SOURCE_DIR}/../../Bin" ABSOLUTE)
endif()
set(CODEFORMAT_TOOLS_BIN_DIR "${codeformat_default_tools_bin}" CACHE PATH "Folder a Release build copies codeformat to")
if(CODEFORMAT_TOOLS_BIN_DIR)
    add_custom_command(TARGET CodeFormat POST_BUILD
        COMMAND ${CMAKE_COMMAND} "-DPROGRAM=$<TARGET_FILE:CodeFormat>" "-DFOLDER=${CODEFORMAT_TOOLS_BIN_DIR}" "-DCONFIG=$<CONFIG>"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/../../Common/PublishTool.cmake"
        VERBATIM)
endif()

if(MSVC)
    # clang-cl accepts these too; /utf-8 keeps source and literals UTF-8.
    foreach(target codeformat_core CodeFormat CodeFormatBench)
        target_compile_options(${target} PRIVATE /W4 /utf-8)
    endforeach()
else()
    foreach(target codeformat_core CodeFormat CodeFormatBench)
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endforeach()
endif()

enable_testing()
# The golden tests (doctest; the folder is compiled in, CODEFORMAT_CORPUS in the environment adds files for the incremental-lex check).
if(CODEFORMAT_BUILD_TESTS AND NOT EXISTS "${TOOLS_DOCTEST_DIR}/doctest/doctest.h")
    message(FATAL_ERROR "CodeFormatTests: doctest not found (TOOLS_DOCTEST_DIR='${TOOLS_DOCTEST_DIR}', searched ThirdParty/doctest two and three "
        "levels above ${CMAKE_CURRENT_SOURCE_DIR}). Pass -DTOOLS_DOCTEST_DIR=<folder holding doctest/doctest.h>, or -DCODEFORMAT_BUILD_TESTS=OFF.")
endif()
if(CODEFORMAT_BUILD_TESTS)
    add_executable(CodeFormatTests Tests/TestMain.cpp)
    target_link_libraries(CodeFormatTests PRIVATE codeformat_core)
    target_include_directories(CodeFormatTests SYSTEM PRIVATE "${TOOLS_DOCTEST_DIR}")
    target_compile_definitions(CodeFormatTests PRIVATE CODEFORMAT_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/Tests/Golden")
    if(MSVC)
        target_compile_options(CodeFormatTests PRIVATE /W4 /utf-8)
    else()
        target_compile_options(CodeFormatTests PRIVATE -Wall -Wextra)
    endif()
    if(COMMAND engine_embed_manifest)
        engine_embed_manifest(CodeFormatTests)
    endif()
    add_test(NAME golden COMMAND CodeFormatTests)
    # The benchmark must end on a corpus of empty files too; when it does not, the timeout fails the test.
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/empty_corpus.cpp" "")
    add_test(NAME bench_empty_corpus COMMAND CodeFormatBench "${CMAKE_CURRENT_BINARY_DIR}/empty_corpus.cpp" --reps=1)
    set_tests_properties(bench_empty_corpus PROPERTIES TIMEOUT 60)
else()
    message(STATUS "CodeFormatTests: off (CODEFORMAT_BUILD_TESTS=OFF)")
endif()
