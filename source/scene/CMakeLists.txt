# source/scene/CMakeLists.txt
# prismlab_scene (prismlab::scene): the editor scene as data tables (hierarchy, transform propagation job, selection, history, glTF
# and renderer links, JSON through reflection). Host-free, so it builds and tests with every preset.
add_library(prismlab_scene STATIC Scene.cpp SceneHistory.cpp ModelScene.cpp SceneJson.cpp)
add_library(prismlab::scene ALIAS prismlab_scene)
target_include_directories(prismlab_scene PUBLIC ..)
target_link_libraries(prismlab_scene PUBLIC prismlab::render_core engine::core engine::jobs engine::reflect)
if(TARGET metagen)
    # SceneTables, NodeRecord and LocalTransform are reflected (inspector, JSON); an Android cross build has no host metagen and goes without.
    metagen_target(prismlab_scene HEADERS Transform.h Scene.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
    target_compile_definitions(prismlab_scene PUBLIC PRISMLAB_HAS_REFLECT)
endif()
engine_target_warnings(prismlab_scene)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(prismlab_scene_tests SOURCES tests/SceneTests.cpp LIBS prismlab::scene)

    # Not a CTest test: propagation at 10k / 100k / 1M nodes (see BENCHMARKS.md).
    add_executable(scene_bench bench/SceneBench.cpp)
    target_link_libraries(scene_bench PRIVATE prismlab::scene)
    engine_target_warnings(scene_bench)
    engine_embed_manifest(scene_bench)
endif()
