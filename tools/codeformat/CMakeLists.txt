cmake_minimum_required(VERSION 3.25)
project(codeformat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# The shared helpers (file reading and writing, the worker pool): tools/common, header-only.
if(NOT TARGET tools_common)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../common tools_common)
endif()

# Windows executables run as the invoking user (asInvoker manifest; a name such as "update" would otherwise trigger UAC).
# The helper lives in the engine; a copy of this folder built on its own simply has no manifest.
if(NOT COMMAND engine_embed_manifest AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../engine/cmake/EngineUtil.cmake")
    include("${CMAKE_CURRENT_SOURCE_DIR}/../../engine/cmake/EngineUtil.cmake")
    engine_enable_resources()
endif()

add_library(codeformat_core STATIC src/CodeFormat.cpp src/Passes.cpp src/LayoutPasses.cpp src/Document.cpp)
target_include_directories(codeformat_core PUBLIC src)
target_link_libraries(codeformat_core PUBLIC tools_common)

add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
add_executable(codeformat src/Main.cpp)
target_link_libraries(codeformat PRIVATE codeformat_core)

add_executable(codeformat_tests tests/TestMain.cpp)
target_link_libraries(codeformat_tests PRIVATE codeformat_core)

add_executable(codeformat_bench bench/Bench.cpp)
target_link_libraries(codeformat_bench PRIVATE codeformat_core)

if(COMMAND engine_embed_manifest)
    engine_embed_manifest(codeformat)
    engine_embed_manifest(codeformat_tests)
    engine_embed_manifest(codeformat_bench)
endif()

if(MSVC)
    # clang-cl accepts these too; /utf-8 keeps source and literals UTF-8.
    foreach(target codeformat_core codeformat codeformat_tests codeformat_bench)
        target_compile_options(${target} PRIVATE /W4 /utf-8)
    endforeach()
else()
    foreach(target codeformat_core codeformat codeformat_tests codeformat_bench)
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endforeach()
endif()

enable_testing()
add_test(NAME golden COMMAND codeformat_tests ${CMAKE_CURRENT_SOURCE_DIR}/tests/golden)
