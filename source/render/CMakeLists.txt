# source/render/CMakeLists.txt
# prismlab_render_core (prismlab::render_core): host-free renderer data (meshes, tables, cull, sort, draw stream, stress scene,
# the entity store version of the instance path). No SDL, so it builds and tests with every compiler. The GPU side (SDL GPU device,
# shaders, material preview, the prismlab_render tool) is added below when the apps are built.
add_library(
    prismlab_render_core STATIC
    mesh.cpp scene.cpp cull.cpp stress.cpp instances_entities.cpp
)
add_library(prismlab::render_core ALIAS prismlab_render_core)
target_include_directories(prismlab_render_core PUBLIC ..)
target_link_libraries(prismlab_render_core PUBLIC engine::core engine::entities engine::jobs engine::profile)
engine_target_warnings(prismlab_render_core)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(prismlab_render_tests SOURCES tests/render_tests.cpp LIBS prismlab::render_core)
endif()
