# engine/graph/CMakeLists.txt
# Targets engine::graph (the graph tables), tests, graph_bench.
add_library(engine_graph STATIC src/GraphTypes.cpp src/Graph.cpp)
add_library(engine::graph ALIAS engine_graph)
target_include_directories(engine_graph PUBLIC include)
target_compile_features(engine_graph PUBLIC cxx_std_20)
target_link_libraries(engine_graph PUBLIC engine::core engine::profile engine::jobs)
engine_target_warnings(engine_graph)

if(ENGINE_BUILD_TESTS)
    engine_add_tests(engine_graph_tests DOCTEST LIBS engine::graph SOURCES tests/api_tests.cpp tests/SupportTests.cpp tests/LevelTests.cpp)
endif()

# Benchmark executable, not registered with CTest. Run the Release build: build/<preset>/graph/Release/graph_bench.
option(ENGINE_GRAPH_BENCH "Build graph_bench" ${PROJECT_IS_TOP_LEVEL})
if(ENGINE_GRAPH_BENCH)
    add_executable(graph_bench bench/GraphBench.cpp)
    target_link_libraries(graph_bench PRIVATE engine::graph)
    engine_target_warnings(graph_bench)
    engine_embed_manifest(graph_bench)

    # What a jobs::JobSystem ParallelFor gives the DOD read-only passes (validate, topo); bench code only, no library change.
    add_executable(graph_dod_parallel_bench bench/GraphParallelBench.cpp)
    target_link_libraries(graph_dod_parallel_bench PRIVATE engine::graph engine::jobs)
    engine_target_warnings(graph_dod_parallel_bench)
    engine_embed_manifest(graph_dod_parallel_bench)
endif()
