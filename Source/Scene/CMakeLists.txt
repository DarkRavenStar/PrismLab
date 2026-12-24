# Source/Scene/CMakeLists.txt
# prismlab_scene (prismlab::scene): the editor scene as data tables (hierarchy, transform propagation job, selection, history, glTF
# and renderer links, JSON through reflection). Host-free, so it builds and tests with every preset.
add_library(prismlab_scene STATIC Scene.cpp SceneHistory.cpp ModelScene.cpp SceneJSON.cpp)
add_library(prismlab::scene ALIAS prismlab_scene)
target_include_directories(prismlab_scene PUBLIC ..)
target_link_libraries(prismlab_scene PUBLIC prismlab::render_core engine::undo engine::core engine::jobs engine::reflect engine::platform)
metagen_target(prismlab_scene HEADERS Transform.h Scene.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
engine_target_warnings(prismlab_scene)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(PrismLabSceneTests TEST prismlab_scene_tests SOURCES Tests/SceneTests.cpp LIBS prismlab::scene prismlab::render_import)
    set_tests_properties(prismlab_scene_tests PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Benchmark executable, not registered with CTest: propagation at 10k / 100k / 1M nodes (see Docs/Benchmarks/Scene.md).
option(ENGINE_SCENE_BENCH "Build PrismLabScenePropagationBench" OFF)
if(ENGINE_SCENE_BENCH)
    engine_add_benchmark(PrismLabScenePropagationBench SOURCES Bench/SceneBench.cpp LIBS prismlab::scene)
    # PermuteColumn (the row compaction of a flush) sequential against chunks on the job system; exits 1 when the chunked columns
    # differ. The timing run is not a CTest test; its --selftest (option parsing, column comparison, speed-up guard) is.
    engine_add_benchmark(PrismLabScenePermuteBench SOURCES Bench/PermuteBench.cpp LIBS prismlab::scene)
    if(PRISMLAB_BUILD_TESTS)
        add_test(NAME prismlab_scene_permute_bench_selftest COMMAND PrismLabScenePermuteBench --selftest)
    endif()
endif()
