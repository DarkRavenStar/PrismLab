# source/render/CMakeLists.txt
# prismlab_render_core (prismlab::render_core): host-free renderer data (meshes, tables, cull, sort, draw stream, stress scene,
# the entity store version of the instance path). No SDL, so it builds and tests with every compiler. The GPU side (SDL GPU device,
# shaders, material preview, the prismlab_render tool) is added below when the apps are built.
add_library(
    prismlab_render_core STATIC
    mesh.cpp scene.cpp cull.cpp stress.cpp instances_entities.cpp framegraph/framegraph.cpp model.cpp gltf_import.cpp image_decode.cpp exr_decode.cpp ibl.cpp showcase.cpp
)
add_library(prismlab::render_core ALIAS prismlab_render_core)
target_include_directories(prismlab_render_core PUBLIC ..)
# cgltf and stb_image: vendored single headers (thirdparty/cgltf, thirdparty/stb), their warnings are not ours.
target_include_directories(prismlab_render_core SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/thirdparty ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
# miniz (deflate for EXR files): third-party C, compiled without our warning flags.
add_library(prismlab_miniz STATIC ${CMAKE_SOURCE_DIR}/thirdparty/miniz/miniz.c)
target_include_directories(prismlab_miniz SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
target_link_libraries(prismlab_render_core PRIVATE prismlab_miniz)
target_link_libraries(prismlab_render_core PUBLIC engine::core engine::entities engine::jobs engine::profile)
engine_target_warnings(prismlab_render_core)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(prismlab_render_tests SOURCES tests/render_tests.cpp tests/framegraph_tests.cpp tests/gltf_tests.cpp tests/ibl_tests.cpp LIBS prismlab::render_core)

    # Not a CTest test: what a jobs::JobSystem ParallelFor gives the DOD frame preparation (cull, keys, radix sort, table fill).
    add_executable(render_dod_parallel_bench bench/render_dod_parallel_bench.cpp)
    target_link_libraries(render_dod_parallel_bench PRIVATE prismlab::render_core)
    engine_target_warnings(render_dod_parallel_bench)
    engine_embed_manifest(render_dod_parallel_bench)
endif()

if(PRISMLAB_BUILD_APPS)
    # GPU side: SDL GPU device wrapper, the forward renderer, the material preview.
    add_library(prismlab_render_gpu STATIC device.cpp renderer.cpp preview.cpp material_pass.cpp editor_preview.cpp ui/sdl_texture.cpp framegraph/framegraph_gpu.cpp gpu_cull.cpp model_viewer.cpp particles.cpp)
    add_library(prismlab::render_gpu ALIAS prismlab_render_gpu)
    target_link_libraries(prismlab_render_gpu PUBLIC prismlab::render_core prismlab::material ${PRISMLAB_SDL_TARGET})
    engine_target_warnings(prismlab_render_gpu)

    # ImGui stats panel (instances, draws, uploads, CPU split; the editor adds it as a dock tab) and the preview -> SDL_Texture bridge.
    add_library(prismlab_render_ui STATIC ui/stats_panel.cpp)
    add_library(prismlab::render_ui ALIAS prismlab_render_ui)
    target_link_libraries(prismlab_render_ui PUBLIC prismlab::render_gpu imgui)
    engine_target_warnings(prismlab_render_ui)
    if(PRISMLAB_BUILD_TESTS)
        engine_add_tests(prismlab_render_ui_tests SOURCES tests/stats_panel_tests.cpp LIBS prismlab::render_ui)
        target_include_directories(prismlab_render_ui_tests PRIVATE .)
    endif()

    if(NOT ANDROID)
        # prismlab_render: --caps, --preview, --golden-check, --scene stress (no window, no input).
        add_executable(prismlab_render tools/render_tool.cpp)
        target_link_libraries(prismlab_render PRIVATE prismlab::render_gpu)
        engine_target_warnings(prismlab_render)
        engine_embed_manifest(prismlab_render)

        # Shaders: HLSL -> DXIL + SPIR-V with DXC (Vulkan SDK) through tools/compile_shaders.py, next to the executable.
        # No Python or no DXC is not an error: the script skips, the GPU tests then report SKIP.
        find_program(PRISMLAB_PYTHON NAMES python3 python)
        if(PRISMLAB_PYTHON)
            add_custom_target(
                prismlab_render_shaders ALL
                COMMAND ${PRISMLAB_PYTHON} -I "${CMAKE_SOURCE_DIR}/tools/compile_shaders.py"
                        "${CMAKE_CURRENT_SOURCE_DIR}/shaders" "$<TARGET_FILE_DIR:prismlab_render>/shaders"
                DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/forward.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/cull.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pbr.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/particles.hlsl"
                COMMENT "Compiling shaders (DXC)"
                VERBATIM
            )
            add_dependencies(prismlab_render_shaders prismlab_render)
        endif()

        # The same picture on both backends against one stored image (tolerance in render_tool.cpp). Exit code 77 = SKIP.
        foreach(backend direct3d12 vulkan)
            add_test(
                NAME prismlab_render_golden_${backend}
                COMMAND prismlab_render --golden-check "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/preview_sphere.png" --backend ${backend}
            )
            set_tests_properties(prismlab_render_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
            # The PBR model viewer: a grid of spheres (metallic x roughness) lit by the procedural sky through image based lighting.
            add_test(
                NAME prismlab_render_viewer_golden_${backend}
                COMMAND prismlab_render --viewer-golden "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/viewer_material_grid.png" --backend ${backend}
            )
            set_tests_properties(prismlab_render_viewer_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        endforeach()
        # Compiled materials: the CPU interpreter against the generated HLSL on the GPU, per fixture (needs metagen, DXC, a GPU).
        if(TARGET metagen AND PRISMLAB_BUILD_TESTS)
            add_executable(prismlab_render_material_test tests/material_gpu_test.cpp)
            target_link_libraries(prismlab_render_material_test PRIVATE prismlab::render_gpu)
            engine_target_warnings(prismlab_render_material_test)
            engine_embed_manifest(prismlab_render_material_test)
            add_dependencies(prismlab_render_material_test prismlab_render_shaders)
            foreach(backend direct3d12 vulkan)
                add_test(NAME prismlab_render_material_golden_${backend} COMMAND prismlab_render_material_test --backend ${backend})
                set_tests_properties(prismlab_render_material_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
            endforeach()
        endif()
        # GPU-driven culling against the CPU path (stage R3), per backend; exit code 77 = skipped.
        if(PRISMLAB_BUILD_TESTS)
            add_executable(prismlab_render_gpu_cull_test tests/gpu_cull_test.cpp)
            target_link_libraries(prismlab_render_gpu_cull_test PRIVATE prismlab::render_gpu)
            engine_target_warnings(prismlab_render_gpu_cull_test)
            engine_embed_manifest(prismlab_render_gpu_cull_test)
            if(TARGET prismlab_render_shaders)
                add_dependencies(prismlab_render_gpu_cull_test prismlab_render_shaders)
            endif()
            foreach(backend direct3d12 vulkan)
                add_test(NAME prismlab_render_gpu_cull_${backend} COMMAND prismlab_render_gpu_cull_test --backend ${backend})
                set_tests_properties(prismlab_render_gpu_cull_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
            endforeach()
        endif()
        add_test(NAME prismlab_render_stress_bench COMMAND prismlab_render --scene stress --bench --instances 2000 --frames 5)
        set_tests_properties(prismlab_render_stress_bench PROPERTIES TIMEOUT 60)
    endif()
endif()
