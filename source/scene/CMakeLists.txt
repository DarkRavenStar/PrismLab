# source/scene/CMakeLists.txt
# prismlab_scene (prismlab::scene): the editor scene on engine/entities (hierarchy, propagation, selection, extraction into
# the renderer's DOD instance table). Host-free like prismlab_render_core, so it builds and tests with every compiler.
add_library(prismlab_scene STATIC scene.cpp systems.cpp)
add_library(prismlab::scene ALIAS prismlab_scene)
target_include_directories(prismlab_scene PUBLIC ..)
target_link_libraries(prismlab_scene PUBLIC prismlab::render_core engine::core engine::entities engine::jobs engine::profile)
engine_target_warnings(prismlab_scene)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(prismlab_scene_tests SOURCES tests/scene_tests.cpp LIBS prismlab::scene)
endif()

# scene_bench: transform propagation and extraction timings (not a CTest entry; numbers go to README.md).
if(NOT ANDROID)
    add_executable(scene_bench bench/scene_bench.cpp)
    target_link_libraries(scene_bench PRIVATE prismlab::scene)
    engine_target_warnings(scene_bench)
    engine_embed_manifest(scene_bench)
endif()
