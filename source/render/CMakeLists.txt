# source/render/CMakeLists.txt
# prismlab_render_core (prismlab::render_core): host-free renderer data (meshes, tables, cull, sort, draw stream, stress scene).
# No SDL, so it builds and tests with every compiler. The GPU side (SDL GPU device,
# shaders, material preview, the prismlab_render tool) is added below when the apps are built.
add_library(
    prismlab_render_core STATIC
    Mesh.cpp SceneTables.cpp Cull.cpp RenderSystems.cpp RenderReflection.cpp Occlusion.cpp StressScene.cpp framegraph/FrameGraph.cpp ModelAsset.cpp PbrConstants.cpp GltfImport.cpp ImageDecode.cpp ImageDecodeExr.cpp Ibl.cpp Lights.cpp ModelShowcase.cpp
)
add_library(prismlab::render_core ALIAS prismlab_render_core)
target_include_directories(prismlab_render_core PUBLIC ..)
# cgltf and stb_image: vendored single headers (thirdparty/cgltf, thirdparty/stb), their warnings are not ours.
target_include_directories(prismlab_render_core SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/thirdparty ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
# miniz (deflate for EXR files): third-party C, compiled without our warning flags.
add_library(prismlab_miniz STATIC ${CMAKE_SOURCE_DIR}/thirdparty/miniz/miniz.c)
target_include_directories(prismlab_miniz SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
target_link_libraries(prismlab_render_core PRIVATE prismlab_miniz)
target_link_libraries(prismlab_render_core PUBLIC engine::core engine::jobs engine::profile engine::reflect)
if(TARGET metagen)
    # Light, shadow and occlusion settings are reflected (inspector, JSON read their field tables); an Android cross build has no host
    # metagen and goes without (the macros expand to nothing and the structs are plain ones).
    metagen_target(prismlab_render_core HEADERS Lights.h Ibl.h SceneTables.h Cull.h framegraph/FrameGraph.h StressScene.h Occlusion.h ModelMaterial.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
    target_compile_definitions(prismlab_render_core PUBLIC PRISMLAB_HAS_REFLECT)
endif()
engine_target_warnings(prismlab_render_core)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(prismlab_render_tests SOURCES tests/RenderCoreTests.cpp tests/FrameGraphTests.cpp tests/FrameGraphComputeTests.cpp tests/OcclusionTests.cpp tests/GltfImportTests.cpp tests/IblTests.cpp tests/LightTests.cpp tests/MaterialTests.cpp tests/RenderSystemsTests.cpp tests/AssetJobTests.cpp tests/ReflectedTypesTests.cpp tests/GpuLayoutTests.cpp LIBS prismlab::render_core)
    target_compile_definitions(prismlab_render_tests PRIVATE PRISMLAB_SHADER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders")

    # Not a CTest test: what a jobs::JobSystem ParallelFor gives the DOD frame preparation (cull, keys, radix sort, table fill).
    add_executable(render_dod_parallel_bench bench/DodParallelBench.cpp)
    target_link_libraries(render_dod_parallel_bench PRIVATE prismlab::render_core)
    engine_target_warnings(render_dod_parallel_bench)
    engine_embed_manifest(render_dod_parallel_bench)
endif()

if(PRISMLAB_BUILD_APPS)
    # GPU side: SDL GPU device wrapper, the forward renderer, the material preview.
    add_library(prismlab_render_gpu STATIC Device.cpp Renderer.cpp MaterialPreview.cpp MaterialProgram.cpp EditorPreview.cpp ui/SdlTextureUpload.cpp framegraph/FrameGraphExecutor.cpp GpuCuller.cpp ModelViewer.cpp ParticleSystem.cpp ui/MsdfTextRenderer.cpp)
    add_library(prismlab::render_gpu ALIAS prismlab_render_gpu)
    target_link_libraries(prismlab_render_gpu PUBLIC prismlab::render_core prismlab::material engine::ui_text ${PRISMLAB_SDL_TARGET})
    engine_target_warnings(prismlab_render_gpu)

    # ImGui stats panel (instances, draws, uploads, CPU split; the editor adds it as a dock tab) and the preview -> SDL_Texture bridge.
    add_library(prismlab_render_ui STATIC ui/StatsPanel.cpp)
    add_library(prismlab::render_ui ALIAS prismlab_render_ui)
    target_link_libraries(prismlab_render_ui PUBLIC prismlab::render_gpu engine::ui engine::reflect imgui)
    engine_target_warnings(prismlab_render_ui)
    if(PRISMLAB_BUILD_TESTS)
        engine_add_tests(prismlab_render_ui_tests SOURCES tests/StatsPanelTests.cpp LIBS prismlab::render_ui)
        target_include_directories(prismlab_render_ui_tests PRIVATE .)
    endif()

    # On Android only the command-line tool is built, as a native executable pushed with adb (tools/android.py render); the APK carries the editor.
    if(NOT ANDROID OR PRISMLAB_ANDROID_RENDER_TOOL)
        # prismlab_render: --caps, --preview, --golden-check, --scene stress (no window, no input).
        add_executable(prismlab_render tools/RenderTool.cpp)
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
                DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/Forward.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/Cull.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/Hiz.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/Pbr.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/PbrLighting.hlsli" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/Particles.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/MsdfText.hlsl"
                COMMENT "Compiling shaders (DXC)"
                VERBATIM
            )
            add_dependencies(prismlab_render_shaders prismlab_render)
        endif()

        # The same picture on both backends against one stored image (tolerance in RenderTool.cpp). Exit code 77 = SKIP.
        foreach(backend direct3d12 vulkan)
            add_test(
                NAME prismlab_render_golden_${backend}
                COMMAND prismlab_render --golden-check "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/preview_sphere.png" --backend ${backend}
            )
            set_tests_properties(prismlab_render_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK gpu)
            # The PBR model viewer: a grid of spheres (metallic x roughness) lit by the procedural sky through image based lighting.
            add_test(
                NAME prismlab_render_viewer_golden_${backend}
                COMMAND prismlab_render --viewer-golden "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/viewer_material_grid.png" --backend ${backend}
            )
            set_tests_properties(prismlab_render_viewer_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK gpu)
            # Direct lights: the lit grid with the sky's sun as a shadow-casting directional light.
            add_test(
                NAME prismlab_render_viewer_lights_golden_${backend}
                COMMAND prismlab_render --viewer-lights-golden "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/viewer_lit_grid.png" --backend ${backend}
            )
            set_tests_properties(prismlab_render_viewer_lights_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK gpu)
            # Alpha: blended panes sorted back to front, a masked card with a cut-out shadow.
            add_test(
                NAME prismlab_render_viewer_alpha_golden_${backend}
                COMMAND prismlab_render --viewer-alpha-golden "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/viewer_alpha_blend.png" --backend ${backend}
            )
            set_tests_properties(prismlab_render_viewer_alpha_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK gpu)
            # Texture transforms (UV set 1, scale, rotation, offset, sampler wrap) and clearcoat.
            add_test(
                NAME prismlab_render_viewer_coat_golden_${backend}
                COMMAND prismlab_render --viewer-coat-golden "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/viewer_clearcoat_transform.png" --backend ${backend}
            )
            set_tests_properties(prismlab_render_viewer_coat_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120 RESOURCE_LOCK gpu)
        endforeach()
        # Compiled materials: the CPU interpreter against the generated HLSL on the GPU, per fixture (needs metagen, DXC, a GPU).
        if(TARGET metagen AND PRISMLAB_BUILD_TESTS)
            add_executable(prismlab_render_material_test tests/MaterialGpuTest.cpp)
            target_link_libraries(prismlab_render_material_test PRIVATE prismlab::render_gpu)
            engine_target_warnings(prismlab_render_material_test)
            engine_embed_manifest(prismlab_render_material_test)
            add_dependencies(prismlab_render_material_test prismlab_render_shaders)
            foreach(backend direct3d12 vulkan)
                add_test(NAME prismlab_render_material_golden_${backend} COMMAND prismlab_render_material_test --backend ${backend})
                set_tests_properties(prismlab_render_material_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK gpu)
            endforeach()
        endif()
        # GPU-driven culling against the CPU path, per backend; exit code 77 = skipped.
        if(PRISMLAB_BUILD_TESTS)
            add_executable(prismlab_render_gpu_cull_test tests/GpuCullTest.cpp)
            target_link_libraries(prismlab_render_gpu_cull_test PRIVATE prismlab::render_gpu)
            engine_target_warnings(prismlab_render_gpu_cull_test)
            engine_embed_manifest(prismlab_render_gpu_cull_test)
            if(TARGET prismlab_render_shaders)
                add_dependencies(prismlab_render_gpu_cull_test prismlab_render_shaders)
            endif()
            foreach(backend direct3d12 vulkan)
                add_test(NAME prismlab_render_gpu_cull_${backend} COMMAND prismlab_render_gpu_cull_test --backend ${backend})
                set_tests_properties(prismlab_render_gpu_cull_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK gpu)
            endforeach()
        endif()
        # Hi-Z occlusion culling: conservative (never culls what the picture shows), per backend.
        if(PRISMLAB_BUILD_TESTS)
            add_executable(prismlab_render_occlusion_test tests/OcclusionGpuTest.cpp)
            target_link_libraries(prismlab_render_occlusion_test PRIVATE prismlab::render_gpu)
            engine_target_warnings(prismlab_render_occlusion_test)
            engine_embed_manifest(prismlab_render_occlusion_test)
            if(TARGET prismlab_render_shaders)
                add_dependencies(prismlab_render_occlusion_test prismlab_render_shaders)
            endif()
            foreach(backend direct3d12 vulkan)
                add_test(NAME prismlab_render_occlusion_${backend} COMMAND prismlab_render_occlusion_test --backend ${backend})
                set_tests_properties(prismlab_render_occlusion_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK gpu)
            endforeach()
        endif()
        # MSDF canvas text at 0.25x, 1x and 8x: CPU reference, GPU and stored goldens, per backend; exit code 77 = skipped.
        if(PRISMLAB_BUILD_TESTS)
            add_executable(prismlab_render_text_test tests/MsdfTextGpuTest.cpp)
            target_link_libraries(prismlab_render_text_test PRIVATE prismlab::render_gpu engine::jobs)
            target_compile_definitions(prismlab_render_text_test PRIVATE
                PRISMLAB_TEST_FONT="${CMAKE_SOURCE_DIR}/thirdparty/fonts/NotoSans-Regular.ttf"
                PRISMLAB_TEXT_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden")
            engine_target_warnings(prismlab_render_text_test)
            engine_embed_manifest(prismlab_render_text_test)
            if(TARGET prismlab_render_shaders)
                add_dependencies(prismlab_render_text_test prismlab_render_shaders)
            endif()
            foreach(backend direct3d12 vulkan)
                add_test(NAME prismlab_render_text_golden_${backend} COMMAND prismlab_render_text_test --backend ${backend})
                set_tests_properties(prismlab_render_text_golden_${backend} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60 RESOURCE_LOCK gpu)
            endforeach()
        endif()
        add_test(NAME prismlab_render_stress_bench COMMAND prismlab_render --scene stress --bench --instances 2000 --frames 5)
        set_tests_properties(prismlab_render_stress_bench PROPERTIES TIMEOUT 60 RESOURCE_LOCK gpu)
    endif()
endif()
