# Tools/Metagen/CMakeLists.txt
# metagen: reflection and table codegen (Docs/Metagen/README.md). Standalone project, also usable with add_subdirectory()
# (Source/Reflect does that to build the tool in the same tree with the same compiler).
cmake_minimum_required(VERSION 3.22)
project(metagen LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# doctest for the tests (one copy, ThirdParty/doctest of the prismlab repository; set TOOLS_DOCTEST_DIR for a copy of this folder built alone).
set(TOOLS_DOCTEST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../ThirdParty/doctest" CACHE PATH "doctest repository folder (holds doctest/doctest.h)")
option(METAGEN_BUILD_TESTS "Build metagen_tests and metagen_bench" ${PROJECT_IS_TOP_LEVEL})
option(METAGEN_WARNINGS_AS_ERRORS "Treat warnings in metagen targets as errors" ON)

function(metagen_target_warnings target)
    if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" OR (NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT AND MSVC))
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 $<$<BOOL:${METAGEN_WARNINGS_AS_ERRORS}>:/WX>)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic $<$<BOOL:${METAGEN_WARNINGS_AS_ERRORS}>:-Werror>)
    endif()
    if(WIN32)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    endif()
endfunction()

# The shared helpers (file reading and writing, the worker pool): Tools/Common, header-only.
if(NOT TARGET tools_common)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../Common tools_common)
endif()

add_library(metagen_core STATIC Src/Lexer.cpp Src/ParseHeader.cpp Src/ParseTable.cpp Src/TypedRecords.cpp Src/Emit.cpp Src/Driver.cpp)
target_include_directories(metagen_core PUBLIC Src)
target_link_libraries(metagen_core PUBLIC tools_common)
target_compile_features(metagen_core PUBLIC cxx_std_20)
metagen_target_warnings(metagen_core)
if(NOT WIN32)
    # std::thread needs -pthread on Linux; on Windows the C++ runtime has threads built in, and zig's windows-gnu
    # link would look for a 'pthreads' library that does not exist (same as Source/Jobs, which links nothing).
    find_package(Threads REQUIRED)
    target_link_libraries(metagen_core PUBLIC Threads::Threads)
endif()

# Profiler zones (Src/ProfileZone.h) for measurements only: compiles Source/Profile/Profile.cpp into metagen_core (it
# needs nothing from the engine but headers of core and platform) plus the Tracy client vendored in ThirdParty/tracy,
# with the same settings as the engine (Cmake/TracyClient.cmake). OFF for the shipped tool, so metagen keeps no
# engine dependency.
option(METAGEN_PROFILE "Profiler zones through Source/Profile (benchmarks only)" OFF)
set(METAGEN_ENGINE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../Source" CACHE PATH "engine include root, Source/ (for METAGEN_PROFILE)")
set(METAGEN_TRACY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../ThirdParty/tracy" CACHE PATH "Tracy folder (for METAGEN_PROFILE)")
if(METAGEN_PROFILE)
    if(NOT EXISTS "${METAGEN_ENGINE_DIR}/Profile/Profile.cpp")
        message(FATAL_ERROR "METAGEN_PROFILE: Source/Profile not found under METAGEN_ENGINE_DIR=${METAGEN_ENGINE_DIR}")
    endif()
    include("${CMAKE_CURRENT_SOURCE_DIR}/../../Cmake/TracyClient.cmake")
    engine_add_tracy_client(metagen_tracy_client "${METAGEN_TRACY_DIR}")
    target_sources(metagen_core PRIVATE "${METAGEN_ENGINE_DIR}/Profile/Profile.cpp")
    target_include_directories(metagen_core PUBLIC "${METAGEN_ENGINE_DIR}")
    target_compile_definitions(metagen_core PUBLIC METAGEN_PROFILE=1 PROFILE_TRACY=1)
    target_link_libraries(metagen_core PUBLIC metagen_tracy_client)
    message(STATUS "metagen: profiler zones ON (Tracy and zone statistics)")
endif()

add_executable(metagen Src/Main.cpp)
target_link_libraries(metagen PRIVATE metagen_core)
include("${CMAKE_CURRENT_SOURCE_DIR}/../Common/SourceHash.cmake")
tool_embed_source_hash(metagen metagen metagen_core)
metagen_target_warnings(metagen)
if(COMMAND engine_embed_manifest)
    engine_embed_manifest(metagen) # asInvoker manifest when built inside the engine tree
endif()

if(METAGEN_BUILD_TESTS)
    if(EXISTS "${TOOLS_DOCTEST_DIR}/doctest/doctest.h")
        add_executable(metagen_tests Tests/TestMain.cpp)
        target_link_libraries(metagen_tests PRIVATE metagen_core)
        target_include_directories(metagen_tests SYSTEM PRIVATE "${TOOLS_DOCTEST_DIR}")
        target_compile_definitions(metagen_tests PRIVATE METAGEN_TESTS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/Tests")
        metagen_target_warnings(metagen_tests)
        if(COMMAND engine_embed_manifest)
            engine_embed_manifest(metagen_tests)
        endif()
        enable_testing()
        add_test(NAME metagen_tests COMMAND metagen_tests)
    else()
        message(STATUS "metagen_tests: doctest not found in ${TOOLS_DOCTEST_DIR} (set TOOLS_DOCTEST_DIR); tests not built")
    endif()
    add_executable(metagen_bench Bench/Bench.cpp)
    target_link_libraries(metagen_bench PRIVATE metagen_core)
    metagen_target_warnings(metagen_bench)
    if(COMMAND engine_embed_manifest)
        engine_embed_manifest(metagen_bench)
    endif()
endif()
