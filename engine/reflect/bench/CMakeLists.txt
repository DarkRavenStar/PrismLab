# engine/reflect/bench/CMakeLists.txt (ENGINE_REFLECT_BENCH=ON)
# The same 200-struct fixture generated in both runtime variants: engine_reflect_bench_table / _template.
# measure.py builds these per compiler and records compile time, object and executable size and the runtime lines.
foreach(variant table template)
    set(name engine_reflect_bench_${variant})
    add_executable(${name} reflect_bench.cpp)
    target_link_libraries(${name} PRIVATE engine::reflect)
    engine_target_warnings(${name})
    engine_embed_manifest(${name})
    metagen_target(${name} HEADERS fixture_200.h bench_world.h VARIANT ${variant} INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_definitions(${name} PRIVATE REFLECT_BENCH_MODULE=${name} REFLECT_BENCH_VARIANT="${variant}")
endforeach()
