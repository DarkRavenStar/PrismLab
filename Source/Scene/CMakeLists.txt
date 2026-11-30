# Source/Scene/CMakeLists.txt
# prismlab_scene (prismlab::scene): the editor scene as data tables (hierarchy, transform propagation job, selection, history, glTF
# and renderer links, JSON through reflection). Host-free, so it builds and tests with every preset.
add_library(prismlab_scene STATIC Scene.cpp SceneHistory.cpp ModelScene.cpp SceneJson.cpp)
add_library(prismlab::scene ALIAS prismlab_scene)
target_include_directories(prismlab_scene PUBLIC ..)
target_link_libraries(prismlab_scene PUBLIC prismlab::render_core engine::undo engine::core engine::jobs engine::reflect engine::platform)
if(PRISMLAB_WITH_ENTITIES)
    # The entity store backend: EntityScene (lights, cameras, probes, selection tags, extraction) and the mirror SceneBackend::ENTITIES runs on.
    target_sources(prismlab_scene PRIVATE Entity/EntityScene.cpp Entity/EntitySystems.cpp Entity/EntityMirror.cpp)
    target_link_libraries(prismlab_scene PUBLIC engine::entities)
    target_compile_definitions(prismlab_scene PUBLIC PRISMLAB_WITH_ENTITIES)
    if(PRISMLAB_SCENE_BACKEND STREQUAL "entities")
        target_compile_definitions(prismlab_scene PUBLIC PRISMLAB_SCENE_BACKEND_ENTITIES)
    endif()
endif()
# SceneTables, NodeRecord and LocalTransformComponent are reflected (inspector, JSON). With the entity store backend, the components of
# Entity/EntityComponents.h (and LocalTransformComponent) also get generated component rows (COMPONENTS; Engine/Entities/ComponentRow.h), and the
# tagged systems of Entity/EntitySystems.cpp get generated registration (SYSTEMS; Engine/Entities/SystemRaw.h).
# The singletons of Entity/EntityScene.h and Entity/EntitySystems.h are inputs too: ENTITIES_SINGLETON() without designators only sets the category, so their
# pointer and std::vector members are not read, and the category constants come from the generated <header>.category.inl.
if(PRISMLAB_WITH_ENTITIES)
    metagen_target(
        prismlab_scene HEADERS Transform.h Scene.h Entity/EntityComponents.h Entity/EntityScene.h Entity/EntitySystems.h SYSTEMS Entity/EntitySystems.cpp
        COMPONENTS
        INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.."
    )
else()
    metagen_target(prismlab_scene HEADERS Transform.h Scene.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
endif()
engine_target_warnings(prismlab_scene)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(prismlab_scene_tests SOURCES Tests/SceneTests.cpp LIBS prismlab::scene prismlab::render_import)
    if(PRISMLAB_WITH_ENTITIES)
        # The same scene tests with every scene on the entity store backend (SCENE_TESTS_BACKEND picks it in the test file only).
        engine_add_tests(prismlab_scene_on_entities_tests SOURCES Tests/SceneTests.cpp LIBS prismlab::scene prismlab::render_import)
        target_compile_definitions(prismlab_scene_on_entities_tests PRIVATE SCENE_TESTS_BACKEND_ENTITIES)
        # The entity store backend on its own: hierarchy, cascade, tags, lights / cameras / probes, extraction, schedule validation.
        engine_add_tests(prismlab_scene_entities_tests SOURCES Tests/EntitySceneTests.cpp LIBS prismlab::scene)
        # Its own executable because it replaces the global operator new: a repeated extraction frame allocates nothing.
        engine_add_tests(prismlab_scene_entities_allocation_tests SOURCES Tests/EntityExtractionAllocationTests.cpp LIBS prismlab::scene)
    endif()

    # Not a CTest test: propagation at 10k / 100k / 1M nodes (see BENCHMARKS.md).
    engine_add_benchmark(prismlab_scene_propagation_bench SOURCES Bench/SceneBench.cpp LIBS prismlab::scene)
    if(PRISMLAB_WITH_ENTITIES)
        target_compile_definitions(prismlab_scene_propagation_bench PRIVATE SCENE_BENCH_HAS_ENTITIES)
        # Native entity store scene: propagation, structural changes (create, reparent, destroy, tags), extraction (see BENCHMARKS.md).
        engine_add_benchmark(prismlab_scene_entities_bench SOURCES Bench/EntitySceneBench.cpp LIBS prismlab::scene)
    endif()
endif()
