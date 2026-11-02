# tools/metagen/bench/build_bench/CMakeLists.txt
# Whole-build measurement: one static library over BUILD_BENCH_COUNT synthetic tagged headers (written by
# metagen_bench --synthetic into BUILD_BENCH_SOURCE), reflected with metagen_target(... BATCH_SIZE ...).
# Used by measure_build.py (same folder) to compare one compiled file per header against batch files; results in
# ../../BENCHMARKS.md, "Compile cost". The engine repository is expected beside tools (BUILD_BENCH_ENGINE_DIR).
cmake_minimum_required(VERSION 3.22)
project(metagen_build_bench LANGUAGES CXX)

set(BUILD_BENCH_ENGINE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../engine" CACHE PATH "engine repository")
set(BUILD_BENCH_SOURCE "" CACHE PATH "folder holding synthetic_*.h (metagen_bench --synthetic <out> <count>: <out>/src)")
set(BUILD_BENCH_BATCH_SIZE "1" CACHE STRING "metagen_target BATCH_SIZE")
set(ENGINE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ENGINE_METAGEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "" FORCE)

add_subdirectory("${BUILD_BENCH_ENGINE_DIR}" engine)

file(GLOB headers "${BUILD_BENCH_SOURCE}/synthetic_*.h")
add_library(build_bench STATIC ${headers})
target_link_libraries(build_bench PRIVATE engine::core)
metagen_target(build_bench HEADERS ${headers} INCLUDE_ROOT "${BUILD_BENCH_SOURCE}" BATCH_SIZE ${BUILD_BENCH_BATCH_SIZE})
