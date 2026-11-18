# source/scene/CMakeLists.txt
# prismlab_scene (prismlab::scene): the editor scene as data tables (hierarchy, transform propagation job, selection, history, glTF
# and renderer links, JSON through reflection). Host-free, so it builds and tests with every preset.
add_library(prismlab_scene STATIC Scene.cpp SceneHistory.cpp ModelScene.cpp SceneJson.cpp)
add_library(prismlab::scene ALIAS prismlab_scene)
target_include_directories(prismlab_scene PUBLIC ..)
target_link_libraries(prismlab_scene PUBLIC prismlab::render_core engine::core engine::jobs engine::reflect engine::platform)
if(PRISMLAB_WITH_ENTITIES)
    # The entity store backend: EntityScene (lights, cameras, probes, selection tags, extraction) and the mirror SceneBackend::ENTITIES runs on.
    target_sources(prismlab_scene PRIVATE entities/EntityScene.cpp entities/EntitySystems.cpp entities/EntityMirror.cpp)
    target_link_libraries(prismlab_scene PUBLIC engine::entities)
    target_compile_definitions(prismlab_scene PUBLIC PRISMLAB_WITH_ENTITIES)
    if(PRISMLAB_SCENE_BACKEND STREQUAL "entities")
        target_compile_definitions(prismlab_scene PUBLIC PRISMLAB_SCENE_BACKEND_ENTITIES)
    endif()
endif()
if(TARGET metagen)
    # SceneTables, NodeRecord and LocalTransform are reflected (inspector, JSON); an Android cross build has no host metagen and goes without.
    metagen_target(prismlab_scene HEADERS Transform.h Scene.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
    target_compile_definitions(prismlab_scene PUBLIC PRISMLAB_HAS_REFLECT)
endif()
engine_target_warnings(prismlab_scene)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(prismlab_scene_tests SOURCES tests/SceneTests.cpp LIBS prismlab::scene)
    if(PRISMLAB_WITH_ENTITIES)
        # The same scene tests with every scene on the entity store backend (SCENE_TESTS_BACKEND picks it in the test file only).
        engine_add_tests(prismlab_scene_tests_entities SOURCES tests/SceneTests.cpp LIBS prismlab::scene)
        target_compile_definitions(prismlab_scene_tests_entities PRIVATE SCENE_TESTS_BACKEND_ENTITIES)
        # The entity store backend on its own: hierarchy, cascade, tags, lights / cameras / probes, extraction, schedule validation.
        engine_add_tests(prismlab_entities_scene_tests SOURCES tests/EntitySceneTests.cpp LIBS prismlab::scene)
    endif()

    # Not a CTest test: propagation at 10k / 100k / 1M nodes (see BENCHMARKS.md).
    add_executable(scene_bench bench/SceneBench.cpp)
    target_link_libraries(scene_bench PRIVATE prismlab::scene)
    engine_target_warnings(scene_bench)
    engine_embed_manifest(scene_bench)
    if(PRISMLAB_WITH_ENTITIES)
        target_compile_definitions(scene_bench PRIVATE SCENE_BENCH_HAS_ENTITIES)
        # Native entity store scene: propagation, structural changes (create, reparent, destroy, tags), extraction (see BENCHMARKS.md).
        add_executable(entities_scene_bench bench/EntitySceneBench.cpp)
        target_link_libraries(entities_scene_bench PRIVATE prismlab::scene)
        engine_target_warnings(entities_scene_bench)
        engine_embed_manifest(entities_scene_bench)
    endif()
endif()
