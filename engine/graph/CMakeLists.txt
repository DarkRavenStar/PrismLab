# engine/graph/CMakeLists.txt
# Targets engine::graph (DOD tables, the one to use), engine::graph_entity_variant (variant on engine::entities, for comparison), tests, graph_bench.
add_library(engine_graph STATIC src/types.cpp src/graph.cpp)
add_library(engine::graph ALIAS engine_graph)
target_include_directories(engine_graph PUBLIC include)
target_compile_features(engine_graph PUBLIC cxx_std_20)
target_link_libraries(engine_graph PUBLIC engine::core engine::profile)
engine_target_warnings(engine_graph)

add_library(engine_graph_entity_variant STATIC entity_variant/src/graph_entity_variant.cpp)
add_library(engine::graph_entity_variant ALIAS engine_graph_entity_variant)
target_include_directories(engine_graph_entity_variant PUBLIC entity_variant/include)
# engine::entities brings engine::jobs (the flush runs on an inline JobSystem). ENGINE_ENTITIES_SYSTEMS only decides whether the
# schedule layers are built into the library; this target references none of them, so the linker drops them.
target_link_libraries(engine_graph_entity_variant PUBLIC engine::graph engine::entities)
engine_target_warnings(engine_graph_entity_variant)

if(ENGINE_BUILD_TESTS)
    # api_tests.inl is compiled twice: once per flavour (dod_api_tests.cpp, entity_variant_api_tests.cpp).
    engine_add_tests(engine_graph_tests DOCTEST LIBS engine::graph engine::graph_entity_variant SOURCES
        tests/dod_api_tests.cpp tests/entity_variant_api_tests.cpp tests/support_tests.cpp)
endif()

# Benchmark executable, not registered with CTest. Run the Release build: build/<preset>/graph/Release/graph_bench.
option(ENGINE_GRAPH_BENCH "Build graph_bench (DOD vs entity store variant)" ${PROJECT_IS_TOP_LEVEL})
if(ENGINE_GRAPH_BENCH)
    add_executable(graph_bench bench/graph_bench.cpp)
    target_link_libraries(graph_bench PRIVATE engine::graph engine::graph_entity_variant)
    engine_target_warnings(graph_bench)
    engine_embed_manifest(graph_bench)

    # What a jobs::JobSystem ParallelFor gives the DOD read-only passes (validate, topo); bench code only, no library change.
    add_executable(graph_dod_parallel_bench bench/graph_dod_parallel_bench.cpp)
    target_link_libraries(graph_dod_parallel_bench PRIVATE engine::graph engine::jobs)
    engine_target_warnings(graph_dod_parallel_bench)
    engine_embed_manifest(graph_dod_parallel_bench)
endif()
