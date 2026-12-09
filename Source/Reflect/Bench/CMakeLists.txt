# Source/Reflect/Bench/CMakeLists.txt (ENGINE_REFLECT_BENCH=ON)
# The 200-struct fixture is generated with the table runtime; measure.py records compile time, size and runtime measurements.
set(name engine_reflect_bench_table)
add_executable(${name} ReflectBench.cpp)
target_link_libraries(${name} PRIVATE engine::reflect)
engine_target_warnings(${name})
engine_embed_manifest(${name})
metagen_target(${name} HEADERS Fixture200.h BenchWorld.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(${name} PRIVATE REFLECT_BENCH_MODULE=${name})
