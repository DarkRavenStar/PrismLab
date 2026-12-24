# Source/Reflect/Bench/CMakeLists.txt
# Built when ENGINE_REFLECT_BENCH=ON.
# The 200-struct fixture (Fixture200.h, about 3,200 lines) is generated into the build folder at build time by EngineReflectMakeFixture (MakeFixture.cpp); Measure.py records compile time, size and runtime measurements.
# Build order: EngineReflectMakeFixture -> Fixture200.h -> metagen over it -> EngineReflectBenchTable.
set(name EngineReflectBenchTable)
set(fixtureGenerator EngineReflectMakeFixture)
add_executable(${fixtureGenerator} MakeFixture.cpp)
engine_target_warnings(${fixtureGenerator})
engine_embed_manifest(${fixtureGenerator})
set(fixtureFile "${CMAKE_CURRENT_BINARY_DIR}/Fixture200.h")
# The generator rewrites the file only when its text changes, so an unchanged fixture leaves the metagen command and the benchmark alone.
add_custom_command(OUTPUT "${fixtureFile}"
    COMMAND ${fixtureGenerator} "${fixtureFile}" 200
    DEPENDS ${fixtureGenerator}
    COMMENT "Generating Fixture200.h"
    VERBATIM)
add_executable(${name} ReflectBench.cpp "${fixtureFile}")
target_link_libraries(${name} PRIVATE engine::reflect)
target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
engine_target_warnings(${name})
engine_embed_manifest(${name})
metagen_target(${name} HEADERS "${fixtureFile}" BenchWorld.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(${name} PRIVATE REFLECT_BENCH_MODULE=${name})
