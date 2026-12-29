# Tools/Metagen/Bench/BuildBench/CMakeLists.txt
# Whole-build measurement: one static library over BUILD_BENCH_COUNT synthetic tagged headers.
#
# Inputs:
#   - The headers are written by MetagenBench --synthetic into BUILD_BENCH_SOURCE.
#   - They are reflected with metagen_target(... BATCH_SIZE ...).
#
# Use:
#   - MeasureBuild.py (same folder) uses it to compare one compiled file per header against batch files.
#   - Results are in Docs/Metagen/BENCHMARKS.md, "Compile cost".
#   - The engine modules it links are the ones of this repository (Source/, Cmake/).
cmake_minimum_required(VERSION 3.22)
project(metagen_build_bench LANGUAGES CXX)

set(BUILD_BENCH_REPOSITORY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." CACHE PATH "repository root (holds Source/ and Cmake/)")
set(BUILD_BENCH_SOURCE "" CACHE PATH "folder holding synthetic_*.h (MetagenBench --synthetic <out> <count>: <out>/src)")
set(BUILD_BENCH_BATCH_SIZE "1" CACHE STRING "metagen_target BATCH_SIZE")
set(ENGINE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ENGINE_METAGEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "" FORCE)

# The engine modules metagen output needs (reflect, its core, platform and profile), without the rest of the application.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(ENGINE_WARNINGS_AS_ERRORS OFF CACHE BOOL "")
set(ENGINE_PROFILER "tracy" CACHE STRING "")
set(ENGINE_TRACY_DIR "${BUILD_BENCH_REPOSITORY_DIR}/ThirdParty/tracy" CACHE PATH "")
set(ENGINE_THIRDPARTY_DIR "${BUILD_BENCH_REPOSITORY_DIR}/ThirdParty" CACHE PATH "")
include("${BUILD_BENCH_REPOSITORY_DIR}/Cmake/EngineUtil.cmake")
include("${BUILD_BENCH_REPOSITORY_DIR}/Cmake/TracyClient.cmake")
foreach(module Core Platform Profile Reflect)
    add_subdirectory("${BUILD_BENCH_REPOSITORY_DIR}/Source/${module}" engine/${module})
endforeach()

file(GLOB headers "${BUILD_BENCH_SOURCE}/synthetic_*.h")
add_library(build_bench STATIC ${headers})
target_link_libraries(build_bench PRIVATE engine::core)
metagen_target(build_bench HEADERS ${headers} INCLUDE_ROOT "${BUILD_BENCH_SOURCE}" BATCH_SIZE ${BUILD_BENCH_BATCH_SIZE})
