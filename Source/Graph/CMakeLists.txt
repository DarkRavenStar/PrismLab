# Source/Graph/CMakeLists.txt
# Targets engine::graph (the graph tables), tests, engine_graph_bench.
add_library(engine_graph STATIC GraphTypes.cpp Graph.cpp)
add_library(engine::graph ALIAS engine_graph)
target_include_directories(engine_graph PUBLIC ..)
target_compile_features(engine_graph PUBLIC cxx_std_20)
target_link_libraries(engine_graph PUBLIC engine::core engine::profile engine::jobs engine::undo)
engine_target_warnings(engine_graph)

if(ENGINE_BUILD_TESTS)
    engine_add_tests(engine_graph_tests LIBS engine::graph SOURCES Tests/api_tests.cpp Tests/SupportTests.cpp Tests/LevelTests.cpp
        Tests/PruneTests.cpp Tests/GraphPropertyTests.cpp)
endif()

# Benchmark executable, not registered with CTest: build/<preset>/Graph/Release/engine_graph_bench (Engine tree).
option(ENGINE_GRAPH_BENCH "Build engine_graph_bench" OFF)
if(ENGINE_GRAPH_BENCH)
    engine_add_benchmark(engine_graph_bench SOURCES Bench/GraphBench.cpp LIBS engine::graph)

    # What a jobs::JobSystem ParallelFor gives the DOD read-only passes (validate, topo); bench code only, no library change.
    engine_add_benchmark(engine_graph_dod_parallel_bench SOURCES Bench/GraphParallelBench.cpp LIBS engine::graph engine::jobs)

    # Level-by-level work (GraphJobs.h) on wide, chain and layered graphs: serial against ParallelFor per level, bench code only.
    engine_add_benchmark(engine_graph_level_bench SOURCES Bench/GraphLevelBench.cpp LIBS engine::graph engine::jobs)
endif()
