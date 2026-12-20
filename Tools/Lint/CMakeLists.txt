# Tools/Lint/CMakeLists.txt
# prismlab_lint: the C++ engine of Tools/lint_rules.toml (Tools/Lint.py dispatches to it when built), and lint_tests.
# Standalone like Tools/CodeFormat/Formatter: no engine dependency. Build (from this folder):
#   cmake --preset msvc && cmake --build --preset msvc        (Release; build/msvc/Release/prismlab_lint.exe, copied to
#                                                             <repo>/Tools/bin, which a deleted build folder leaves alone)
#   ctest --preset msvc                                       (lint_tests)
cmake_minimum_required(VERSION 3.25)
project(prismlab_lint LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The shared tool helpers (CppScan.h, FileIO.h, ParallelFor.h, SIMDScan.h): header-only.
if(NOT TARGET tools_common)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../Common tools_common)
endif()

# PRISMLINT_AVX2 builds 32-byte lanes (the binary then needs an AVX2 CPU); the default SSE2 / NEON lanes run everywhere.
option(PRISMLINT_AVX2 "Build the byte scans with AVX2 lanes" OFF)
option(PRISMLINT_BUILD_TESTS "Build lint_tests (needs doctest)" ON)

# Windows executables run as the invoking user (asInvoker manifest), with the engine's helper when the repository has it.
set(PRISMLINT_REPOSITORY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
if(NOT COMMAND engine_embed_manifest AND EXISTS "${PRISMLINT_REPOSITORY_ROOT}/Cmake/EngineUtil.cmake")
    include("${PRISMLINT_REPOSITORY_ROOT}/Cmake/EngineUtil.cmake")
    engine_enable_resources()
endif()

# codeformat_core (Tools/CodeFormat/Formatter): nested_anonymous_namespaces runs its move-anonymous-namespace pass in check mode.
# EXCLUDE_FROM_ALL builds only the library, not codeformat's own programs and tests.
set(PRISMLINT_CODEFORMAT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../CodeFormat/Formatter")
if(NOT TARGET codeformat_core)
    set(CODEFORMAT_BUILD_TESTS OFF)
    add_subdirectory(${PRISMLINT_CODEFORMAT_DIR} codeformat EXCLUDE_FROM_ALL)
endif()

add_library(prismlab_lint_core STATIC
    Src/TOMLLite.cpp Src/LintConfig.cpp Src/CppText.cpp Src/CppHeads.cpp Src/CppRules.cpp Src/AnonymousNamespaces.cpp
    Src/LintCache.cpp Src/LintEngine.cpp)
target_include_directories(prismlab_lint_core PUBLIC Src "${PRISMLINT_CODEFORMAT_DIR}/Src")
target_link_libraries(prismlab_lint_core PUBLIC tools_common codeformat_core)
target_compile_definitions(prismlab_lint_core PUBLIC _CRT_SECURE_NO_WARNINGS)

add_executable(prismlab_lint Src/Main.cpp)
target_link_libraries(prismlab_lint PRIVATE prismlab_lint_core)
set(prismlint_targets prismlab_lint_core prismlab_lint)

# doctest: the repository's ThirdParty/doctest submodule, else the shared copy in .tooling beside the checkouts (a worktree
# without initialised submodules), else -DPRISMLINT_DOCTEST_DIR.
set(prismlint_default_doctest "${PRISMLINT_REPOSITORY_ROOT}/ThirdParty/doctest")
if(NOT EXISTS "${prismlint_default_doctest}/doctest/doctest.h" AND EXISTS "${PRISMLINT_REPOSITORY_ROOT}/../.tooling/doctest/doctest/doctest.h")
    set(prismlint_default_doctest "${PRISMLINT_REPOSITORY_ROOT}/../.tooling/doctest")
endif()
set(PRISMLINT_DOCTEST_DIR "${prismlint_default_doctest}" CACHE PATH "doctest repository folder (holds doctest/doctest.h)")
if(PRISMLINT_BUILD_TESTS)
    if(NOT EXISTS "${PRISMLINT_DOCTEST_DIR}/doctest/doctest.h")
        message(FATAL_ERROR "lint_tests: doctest not found in PRISMLINT_DOCTEST_DIR='${PRISMLINT_DOCTEST_DIR}'. "
            "Pass -DPRISMLINT_DOCTEST_DIR=<folder holding doctest/doctest.h>, or -DPRISMLINT_BUILD_TESTS=OFF.")
    endif()
    add_executable(lint_tests Tests/LintTests.cpp)
    target_link_libraries(lint_tests PRIVATE prismlab_lint_core)
    target_include_directories(lint_tests SYSTEM PRIVATE "${PRISMLINT_DOCTEST_DIR}")
    get_filename_component(prismlint_root_absolute "${PRISMLINT_REPOSITORY_ROOT}" ABSOLUTE)
    target_compile_definitions(lint_tests PRIVATE PRISMLINT_REPOSITORY_ROOT="${prismlint_root_absolute}")
    list(APPEND prismlint_targets lint_tests)
    enable_testing()
    add_test(NAME lint_tests COMMAND lint_tests)
endif()

foreach(target IN LISTS prismlint_targets)
    if(MSVC)
        # /permissive- for standard conformance, /utf-8 for UTF-8 sources and literals; clang-cl accepts these too.
        target_compile_options(${target} PRIVATE /W4 /WX /utf-8 /permissive-)
        if(PRISMLINT_AVX2)
            target_compile_options(${target} PRIVATE /arch:AVX2)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Werror)
        if(PRISMLINT_AVX2)
            target_compile_options(${target} PRIVATE -mavx2)
        endif()
    endif()
endforeach()

foreach(target prismlab_lint lint_tests)
    if(TARGET ${target} AND COMMAND engine_embed_manifest)
        engine_embed_manifest(${target})
    endif()
endforeach()

# A Release build copies prismlab_lint into <repo>/Tools/bin (git-ignored, outside every build folder): Tools/Lint.py looks
# there first, and deleting build/ keeps the tool. An empty PRISMLINT_TOOLS_BIN_DIR turns the copy off.
set(PRISMLINT_TOOLS_BIN_DIR "${PRISMLINT_REPOSITORY_ROOT}/Tools/bin" CACHE PATH "Folder a Release build copies prismlab_lint to")
if(PRISMLINT_TOOLS_BIN_DIR)
    add_custom_command(TARGET prismlab_lint POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PRISMLINT_TOOLS_BIN_DIR}"
        COMMAND ${CMAKE_COMMAND} -E $<IF:$<CONFIG:Release>,copy,true> "$<TARGET_FILE:prismlab_lint>" "${PRISMLINT_TOOLS_BIN_DIR}"
        VERBATIM)
endif()
