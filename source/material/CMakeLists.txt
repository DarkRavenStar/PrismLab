# source/material/CMakeLists.txt
# prismlab_material: node catalogue (nodes/*.meta through metagen), graph -> IR lowering, optimiser, CPU interpreter,
# HLSL backend, DXC shader service with cache. Tests and the compile benchmark are host-only (they need metagen).
add_library(prismlab_material STATIC NodeCatalog.cpp CompileSystem.cpp Ir.cpp Compiler.cpp HlslBackend.cpp ShaderService.cpp
    Xml.cpp MaterialXMapping.cpp MaterialXExport.cpp MaterialXImport.cpp MaterialXBatch.cpp)
add_library(prismlab::material ALIAS prismlab_material)
target_include_directories(prismlab_material PUBLIC ..)
target_link_libraries(prismlab_material PUBLIC engine::graph engine::reflect engine::core engine::jobs engine::profile)
engine_target_warnings(prismlab_material)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(prismlab_material PUBLIC Threads::Threads)
endif()

if(TARGET metagen)
    metagen_target(prismlab_material HEADERS ShaderService.h Compiler.h TABLES nodes/material_nodes.meta)
else()
    # Cross build without a host metagen (android): the library builds, RegisterNodeRecords returns false.
    target_compile_definitions(prismlab_material PRIVATE PRISMLAB_MATERIAL_NO_CATALOG)
endif()

if(PRISMLAB_BUILD_TESTS AND TARGET metagen)
    engine_add_tests(prismlab_material_tests SOURCES tests/MaterialTests.cpp tests/MaterialXTests.cpp LIBS prismlab::material)
    target_compile_definitions(prismlab_material_tests PRIVATE PRISMLAB_MATERIAL_TEST_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests")
    add_executable(prismlab_material_bench bench/MaterialBench.cpp)
    target_link_libraries(prismlab_material_bench PRIVATE prismlab::material)
    engine_target_warnings(prismlab_material_bench)
    engine_embed_manifest(prismlab_material_bench)
    # Allocator modes (passed / global) on the material and frame graph compilers: engine/core/BENCHMARKS.md.
    add_executable(prismlab_allocator_bench bench/AllocatorModesBench.cpp)
    target_link_libraries(prismlab_allocator_bench PRIVATE prismlab::material prismlab::render_core)
    engine_target_warnings(prismlab_allocator_bench)
    engine_embed_manifest(prismlab_allocator_bench)
endif()
