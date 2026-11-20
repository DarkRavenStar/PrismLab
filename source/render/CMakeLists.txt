# source/render/CMakeLists.txt
# prismlab_render_core (prismlab::render_core): host-free renderer data (meshes, scene tables, cull, sort, draw stream, frame graph,
# lights, PBR constants, stress scene). No SDL and no third-party library, so it builds and tests with every compiler and a
# runtime that only draws (the scene library) links nothing it does not use.
# prismlab_render_import (prismlab::render_import): editor-time asset work on the same layer: glTF import, image decode (PNG, JPEG,
# EXR), tangents, mesh optimisation, texture compression and its cache, IBL bake. It links the vendored codecs and encoders.
# The GPU side (device, shaders, material preview, the prismlab_render tool) is added below when the apps are built.
# The files still sit in one folder; moving them into core/, import/ and gpu/ waits for the coordinated file-move wave.
add_library(
    prismlab_render_core STATIC
    Mesh.cpp SceneTables.cpp Cull.cpp RenderSystems.cpp RenderReflection.cpp Occlusion.cpp StressScene.cpp framegraph/FrameGraph.cpp ModelAsset.cpp PbrConstants.cpp GraphMaterialPipelines.cpp Lights.cpp ModelShowcase.cpp TextureFormatInfo.cpp
)
add_library(prismlab::render_core ALIAS prismlab_render_core)
target_include_directories(prismlab_render_core PUBLIC ..)
add_library(
    prismlab_render_import STATIC
    GltfImport.cpp ImageDecode.cpp ImageDecodeExr.cpp Tangents.cpp MeshOptimize.cpp TextureCompression.cpp TextureEncoders.cpp TextureCache.cpp Ibl.cpp
)
add_library(prismlab::render_import ALIAS prismlab_render_import)
target_link_libraries(prismlab_render_import PUBLIC prismlab::render_core)
# cgltf and stb_image: vendored single headers (thirdparty/cgltf, thirdparty/stb), their warnings are not ours.
target_include_directories(prismlab_render_import SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/thirdparty ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
# miniz (deflate for EXR files): third-party C, compiled without our warning flags.
add_library(prismlab_miniz STATIC ${CMAKE_SOURCE_DIR}/thirdparty/miniz/miniz.c)
target_include_directories(prismlab_miniz SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
# Texture encoders (vendored, see THIRD_PARTY_NOTICES.md): bc7enc_rdo (BC7, BC4/BC5, BC7 decoder) and astcenc (ASTC 4x4).
# Third-party code, compiled without our warning flags. astcenc is built without SIMD (ASTCENC_*=0, the portable vector
# library) so one source list serves Windows, Android and HarmonyOS with every compiler; speed is the price (design note).
add_library(prismlab_bc7enc STATIC
    ${CMAKE_SOURCE_DIR}/thirdparty/bc7enc_rdo/bc7enc.cpp ${CMAKE_SOURCE_DIR}/thirdparty/bc7enc_rdo/rgbcx.cpp ${CMAKE_SOURCE_DIR}/thirdparty/bc7enc_rdo/bc7decomp.cpp)
target_include_directories(prismlab_bc7enc SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/bc7enc_rdo)
target_compile_definitions(prismlab_bc7enc PUBLIC RGBCX_USE_SMALLER_TABLES=1)
file(GLOB PRISMLAB_ASTCENC_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/thirdparty/astcenc/astcenc_*.cpp)
add_library(prismlab_astcenc STATIC ${PRISMLAB_ASTCENC_SOURCES})
target_include_directories(prismlab_astcenc SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/astcenc)
target_compile_definitions(prismlab_astcenc PRIVATE ASTCENC_SSE=0 ASTCENC_AVX=0 ASTCENC_POPCNT=0 ASTCENC_F16C=0 ASTCENC_NEON=0 ASTCENC_SVE=0)
if(NOT WIN32)  # as engine_mimalloc: on Windows the toolchain needs no pthread library (zig would look for pthreads.lib)
    find_package(Threads REQUIRED)
    target_link_libraries(prismlab_astcenc PRIVATE Threads::Threads)
endif()

# libktx 4.4.2 (KTX2 container: the texture cache files) and zstd 1.5.7 (its reader decodes zstd-compressed levels; the one copy of zstd is
# engine_zstd in engine/compress/third_party/zstd, shared with engine::compress), the
# same trimmed set Godot ships (thirdparty/README of godotengine/godot). No Basis Universal: basis_transcode.cpp is left out.
# libktx is built without KTX_FEATURE_WRITE (the writer sources are not part of this set): the write entry points are stubs and
# TextureKtx2Writer.cpp (compiled into this target for its private headers) serialises the files; KHRONOS_STATIC: no dllimport.
set(PRISMLAB_LIBKTX_DIR ${CMAKE_SOURCE_DIR}/thirdparty/libktx)
add_library(prismlab_libktx STATIC
    ${PRISMLAB_LIBKTX_DIR}/lib/checkheader.c ${PRISMLAB_LIBKTX_DIR}/lib/filestream.c ${PRISMLAB_LIBKTX_DIR}/lib/hashlist.c
    ${PRISMLAB_LIBKTX_DIR}/lib/memstream.c ${PRISMLAB_LIBKTX_DIR}/lib/miniz_wrapper.cpp ${PRISMLAB_LIBKTX_DIR}/lib/swap.c
    ${PRISMLAB_LIBKTX_DIR}/lib/texture.c ${PRISMLAB_LIBKTX_DIR}/lib/texture1.c ${PRISMLAB_LIBKTX_DIR}/lib/texture2.c
    ${PRISMLAB_LIBKTX_DIR}/lib/vkformat_check.c ${PRISMLAB_LIBKTX_DIR}/lib/vkformat_check_variant.c
    ${PRISMLAB_LIBKTX_DIR}/lib/vkformat_typesize.c
    ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/createdfd.c ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/colourspaces.c
    ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/interpretdfd.c ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/printdfd.c
    ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/queries.c ${PRISMLAB_LIBKTX_DIR}/external/dfdutils/vk2dfd.c
    ${CMAKE_CURRENT_SOURCE_DIR}/TextureKtx2Writer.cpp)
target_include_directories(prismlab_libktx SYSTEM PUBLIC ${PRISMLAB_LIBKTX_DIR}/include)
target_include_directories(prismlab_libktx SYSTEM PRIVATE
    ${PRISMLAB_LIBKTX_DIR}/lib ${PRISMLAB_LIBKTX_DIR}/utils ${PRISMLAB_LIBKTX_DIR}/other_include ${PRISMLAB_LIBKTX_DIR}/external
    ${CMAKE_CURRENT_SOURCE_DIR}/ktx_shim ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
target_compile_definitions(prismlab_libktx PUBLIC LIBKTX KHRONOS_STATIC)
target_link_libraries(prismlab_libktx PRIVATE engine_zstd prismlab_miniz engine::core)
target_link_libraries(prismlab_render_import PRIVATE prismlab_miniz prismlab_bc7enc prismlab_astcenc prismlab_libktx)
target_link_libraries(prismlab_render_import PRIVATE prismlab_meshoptimizer prismlab_mikktspace)
# MikkTSpace (zlib licence, thirdparty/mikktspace): tangent generation; C code, no warning flags.
enable_language(C)
add_library(prismlab_mikktspace STATIC ${CMAKE_SOURCE_DIR}/thirdparty/mikktspace/mikktspace.c)
target_include_directories(prismlab_mikktspace SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/mikktspace)
set_target_properties(prismlab_mikktspace PROPERTIES POSITION_INDEPENDENT_CODE ON)
# meshoptimizer (MIT, thirdparty/meshoptimizer): vertex cache / fetch order and simplification; third-party, no warning flags.
file(GLOB PRISMLAB_MESHOPT_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/thirdparty/meshoptimizer/*.cpp)
add_library(prismlab_meshoptimizer STATIC ${PRISMLAB_MESHOPT_SOURCES})
target_include_directories(prismlab_meshoptimizer SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/thirdparty/meshoptimizer)
target_compile_features(prismlab_meshoptimizer PUBLIC cxx_std_17)
set_target_properties(prismlab_meshoptimizer PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(prismlab_render_core PUBLIC engine::core engine::jobs engine::profile engine::reflect engine::platform)
# The debugger view of the frame graph's transition rows: an INTERFACE source reaches every executable that links render_core,
# and CMake passes a .natvis source to the MSVC-style linker as /NATVIS.
if(MSVC)
    target_sources(prismlab_render_core INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/framegraph/framegraph.natvis")
endif()
# Light, shadow and occlusion settings are reflected (inspector, JSON read their field tables).
metagen_target(prismlab_render_core HEADERS Lights.h Ibl.h SceneTables.h Cull.h framegraph/FrameGraph.h StressScene.h Occlusion.h ModelMaterial.h MeshOptimize.h ParticleDesc.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
engine_target_warnings(prismlab_render_core)
engine_target_warnings(prismlab_render_import)

if(PRISMLAB_BUILD_TESTS)
    engine_add_tests(prismlab_render_tests SOURCES tests/RenderCoreTests.cpp tests/FrameGraphTests.cpp tests/FrameGraphComputeTests.cpp tests/FrameGraphPrepareTests.cpp tests/OcclusionTests.cpp tests/GltfImportTests.cpp tests/GraphMaterialPipelinesTests.cpp tests/IblTests.cpp tests/LightTests.cpp tests/MaterialTests.cpp tests/MeshOptimizeTests.cpp tests/TangentTests.cpp tests/RenderSystemsTests.cpp tests/AssetJobTests.cpp tests/ReflectedTypesTests.cpp tests/GpuLayoutTests.cpp tests/TextureCompressionTests.cpp LIBS prismlab::render_import engine::core_study)
    target_compile_definitions(prismlab_render_tests PRIVATE PRISMLAB_SHADER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders")

    # Not a CTest test: what a jobs::JobSystem ParallelFor gives the DOD frame preparation (cull, keys, radix sort, table fill).
    engine_add_benchmark(render_dod_parallel_bench SOURCES bench/DodParallelBench.cpp LIBS prismlab::render_core)
endif()

if(PRISMLAB_BUILD_APPS)
    # GPU side: Device (native Vulkan and SDL GPU backends), the forward renderer, the material preview.
    add_library(
        prismlab_render_gpu STATIC
        Device.cpp Renderer.cpp MaterialPreview.cpp MaterialProgram.cpp EditorPreview.cpp ui/SdlTextureUpload.cpp framegraph/FrameGraphExecutor.cpp GpuCuller.cpp ModelViewer.cpp ParticleSystem.cpp ui/MsdfTextRenderer.cpp TextureUpload.cpp BufferGrowth.cpp
        vulkan/VulkanLoader.cpp vulkan/VulkanDevice.cpp vulkan/VulkanCommands.cpp vulkan/VulkanMemory.cpp
    )
    add_library(prismlab::render_gpu ALIAS prismlab_render_gpu)
    target_link_libraries(prismlab_render_gpu PUBLIC prismlab::render_core prismlab::render_import prismlab::material engine::ui_text ${PRISMLAB_SDL_TARGET})
    # Native Vulkan backend: the Khronos headers, volk and VulkanMemoryAllocator are vendored (thirdparty/vulkan, thirdparty/volk,
    # thirdparty/vma); volk loads the entry points at run time from the loader SDL opens (VK_NO_PROTOTYPES), so nothing links
    # against a Vulkan library. Third-party Vulkan plumbing, compiled without our warning flags (the versions Godot ships, see
    # THIRD_PARTY_NOTICES.md): volk (entry points), OffsetAllocator (Aaltonen's O(1) allocator, for bindless heap ranges).
    add_library(prismlab_vulkan_thirdparty STATIC ${CMAKE_SOURCE_DIR}/thirdparty/volk/volk.c ${CMAKE_SOURCE_DIR}/thirdparty/offset_allocator/offsetAllocator.cpp)
    target_include_directories(
        prismlab_vulkan_thirdparty SYSTEM PUBLIC
        ${CMAKE_SOURCE_DIR}/thirdparty/vulkan/include ${CMAKE_SOURCE_DIR}/thirdparty/volk ${CMAKE_SOURCE_DIR}/thirdparty/offset_allocator ${CMAKE_SOURCE_DIR}/thirdparty/vma
    )
    target_compile_definitions(prismlab_vulkan_thirdparty PUBLIC VK_NO_PROTOTYPES)
    target_link_libraries(prismlab_render_gpu PRIVATE prismlab_vulkan_thirdparty)
    # Vulkan create-info structs are filled with designated initializers that leave pNext and other fields zero on purpose;
    # clang's and GCC's -Wextra (and clang-cl's /W4) would flag every one of them.
    set_source_files_properties(
        vulkan/VulkanDevice.cpp vulkan/VulkanCommands.cpp vulkan/VulkanMemory.cpp Device.cpp
        PROPERTIES COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:Clang,GNU>:-Wno-missing-field-initializers>"
    )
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
    # Host-free tests of the frame graph executor's plan walk (imported textures only, so no device call).
    if(PRISMLAB_BUILD_TESTS)
        engine_add_tests(prismlab_render_executor_tests SOURCES tests/FrameGraphExecutorTests.cpp LIBS prismlab::render_gpu)
    endif()

    # On Android SDL needs a Java VM, so the command-line tool cannot be a plain executable. With PRISMLAB_ANDROID_RENDER_APP it is
    # built as the SDL main library (libmain.so) of a render-only APK (tools/android.py render); the editor APK carries the editor.
    if(NOT ANDROID OR PRISMLAB_ANDROID_RENDER_APP)
        # prismlab_render: --caps, --preview, --golden-check, --scene stress (no window, no input).
        if(ANDROID)
            add_library(prismlab_render SHARED tools/RenderTool.cpp)
            set_target_properties(prismlab_render PROPERTIES OUTPUT_NAME main)
            set(PRISMLAB_SHADER_OUTPUT "${CMAKE_BINARY_DIR}/android-shaders")
        else()
            add_executable(prismlab_render tools/RenderTool.cpp)
            set(PRISMLAB_SHADER_OUTPUT "$<TARGET_FILE_DIR:prismlab_render>/shaders")
        endif()
        target_link_libraries(prismlab_render PRIVATE prismlab::render_gpu)
        engine_target_warnings(prismlab_render)
        if(NOT ANDROID)
            engine_embed_manifest(prismlab_render)
        endif()

        # Shaders: HLSL -> DXIL + SPIR-V with DXC (Vulkan SDK) through tools/compile_shaders.py, next to the executable.
        # No Python is not an error (the GPU tests then report SKIP). A missing DXC skips too unless PRISMLAB_REQUIRE_DXC is ON
        # (tools/check.py sets it when "dxc" is a required capability): then the shader step fails the build.
        option(PRISMLAB_REQUIRE_DXC "A missing DXC fails the shader step instead of skipping it" OFF)
        set(PRISMLAB_DXC_MISSING_ARGUMENT "--allow-missing")
        if(PRISMLAB_REQUIRE_DXC)
            set(PRISMLAB_DXC_MISSING_ARGUMENT "")
        endif()
        find_program(PRISMLAB_PYTHON NAMES python3 python)
        if(PRISMLAB_PYTHON)
            # Every shader and include of the folder (the same set the script globs), and the script itself: a new shader
            # needs no list edit, and a changed flag in the script reruns it (the script's stamp then rebuilds every blob).
            file(GLOB PRISMLAB_SHADER_SOURCES CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.hlsli")
            add_custom_target(
                prismlab_render_shaders ALL
                COMMAND ${PRISMLAB_PYTHON} -I "${CMAKE_SOURCE_DIR}/tools/compile_shaders.py"
                        "${CMAKE_CURRENT_SOURCE_DIR}/shaders" "${PRISMLAB_SHADER_OUTPUT}" ${PRISMLAB_DXC_MISSING_ARGUMENT}
                DEPENDS ${PRISMLAB_SHADER_SOURCES} "${CMAKE_SOURCE_DIR}/tools/compile_shaders.py"
                COMMENT "Compiling shaders (DXC)"
                VERBATIM
            )
            add_dependencies(prismlab_render_shaders prismlab_render)
        endif()

        # Every GPU test goes through these two functions, so the rules about skipping, locking and time limits live
        # in one place: exit code 77 = SKIP (no such device, or shaders not compiled), RESOURCE_LOCK gpu = one device at a time
        # (check.py counts the tests that carry it), and a time limit so a hung device cannot hold the machine.
        set(PRISMLAB_GPU_BACKENDS direct3d12 sdlgpu-vulkan vulkan)  # SDL GPU on Direct3D 12, SDL GPU on Vulkan, native Vulkan
        set(PRISMLAB_GPU_SKIP_EXIT_CODE 77)
        set(PRISMLAB_GPU_TEST_TIMEOUT_SECONDS 60)
        set(PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS 120)  # the viewer pictures render several frames
        # One CTest entry:  prismlab_add_gpu_case(<test name> COMMAND <exe> <args...> [TIMEOUT s] [ENVIRONMENT VAR=value])
        function(prismlab_add_gpu_case name)
            cmake_parse_arguments(ARG "" "TIMEOUT;ENVIRONMENT" "COMMAND" ${ARGN})
            if(NOT ARG_TIMEOUT)
                set(ARG_TIMEOUT ${PRISMLAB_GPU_TEST_TIMEOUT_SECONDS})
            endif()
            add_test(NAME ${name} COMMAND ${ARG_COMMAND})
            set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE ${PRISMLAB_GPU_SKIP_EXIT_CODE} TIMEOUT ${ARG_TIMEOUT} RESOURCE_LOCK gpu)
            if(ARG_ENVIRONMENT)
                set_tests_properties(${name} PROPERTIES ENVIRONMENT "${ARG_ENVIRONMENT}")
            endif()
        endfunction()
        # A GPU test program and one CTest entry per backend (<NAME_PREFIX>_<backend>, run as `<exe> --backend <backend>`):
        #   prismlab_add_gpu_test(<exe> SOURCES a.cpp NAME_PREFIX <prefix> [LIBS ...] [DEFINITIONS ...])
        function(prismlab_add_gpu_test target)
            cmake_parse_arguments(ARG "" "NAME_PREFIX" "SOURCES;LIBS;DEFINITIONS" ${ARGN})
            add_executable(${target} ${ARG_SOURCES})
            target_link_libraries(${target} PRIVATE engine::quiet_crash_dialogs prismlab::render_gpu ${ARG_LIBS})
            if(ARG_DEFINITIONS)
                target_compile_definitions(${target} PRIVATE ${ARG_DEFINITIONS})
            endif()
            engine_target_warnings(${target})
            engine_embed_manifest(${target})
            if(TARGET prismlab_render_shaders)  # without Python no shader target exists and configure must not fail
                add_dependencies(${target} prismlab_render_shaders)
            endif()
            foreach(backend ${PRISMLAB_GPU_BACKENDS})
                prismlab_add_gpu_case(${ARG_NAME_PREFIX}_${backend} COMMAND ${target} --backend ${backend})
            endforeach()
        endfunction()

        # The pictures prismlab_render checks against stored images (tolerance in RenderTool.cpp), on every backend.
        # Each row (fields separated by |): test name infix | option | golden image | time limit | whether the vulkan "without all tiers" run exists.
        #   golden:        the preview sphere
        #   viewer_golden: the PBR model viewer, a grid of spheres (metallic x roughness) lit by the procedural sky (image based lighting)
        #   viewer_lights: direct lights, the lit grid with the sky's sun as a shadow-casting directional light
        #   viewer_alpha:  blended panes sorted back to front, a masked card with a cut-out shadow
        #   viewer_normal: MikkTSpace tangents, the normal-mapped sphere against its image and against the derivative frame
        #   viewer_coat:   texture transforms (UV set 1, scale, rotation, offset, sampler wrap) and clearcoat
        set(
            PRISMLAB_RENDER_PICTURES
            "golden|--golden-check|preview_sphere.png|${PRISMLAB_GPU_TEST_TIMEOUT_SECONDS}|OFF"
            "viewer_golden|--viewer-golden|viewer_material_grid.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|OFF"
            "viewer_lights_golden|--viewer-lights-golden|viewer_lit_grid.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|ON"
            "viewer_alpha_golden|--viewer-alpha-golden|viewer_alpha_blend.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|ON"
            "viewer_normal_golden|--viewer-normal-golden|viewer_normal_map.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|OFF"
            "viewer_coat_golden|--viewer-coat-golden|viewer_clearcoat_transform.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|ON"
        )
        foreach(picture IN LISTS PRISMLAB_RENDER_PICTURES)
            string(REPLACE "|" ";" picture "${picture}")
            list(GET picture 0 pictureName)
            list(GET picture 1 pictureOption)
            list(GET picture 2 pictureFile)
            list(GET picture 3 pictureTimeout)
            foreach(backend ${PRISMLAB_GPU_BACKENDS})
                prismlab_add_gpu_case(
                    prismlab_render_${pictureName}_${backend} TIMEOUT ${pictureTimeout}
                    COMMAND prismlab_render ${pictureOption} "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/${pictureFile}" --backend ${backend}
                )
            endforeach()
        endforeach()
        # The native Vulkan pictures again with the frame graph's planned barriers (PRISMLAB_PLANNED_BARRIERS=1): the same stored
        # images must match with the switch on, and the run fails if a planned layout disagreed with the backend's tracking.
        foreach(picture IN LISTS PRISMLAB_RENDER_PICTURES)
            string(REPLACE "|" ";" picture "${picture}")
            list(GET picture 0 pictureName)
            list(GET picture 1 pictureOption)
            list(GET picture 2 pictureFile)
            list(GET picture 3 pictureTimeout)
            prismlab_add_gpu_case(
                prismlab_render_${pictureName}_vulkan_planned TIMEOUT ${pictureTimeout}
                COMMAND prismlab_render ${pictureOption} "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/${pictureFile}" --backend vulkan
                ENVIRONMENT "PRISMLAB_PLANNED_BARRIERS=1"
            )
        endforeach()
        if(PRISMLAB_BUILD_TESTS)
            # Native Vulkan with each capability tier forced off (and all of them at once): the fallback paths must give the same
            # pictures and the same culling result as the tiers.
            foreach(picture IN LISTS PRISMLAB_RENDER_PICTURES)
                string(REPLACE "|" ";" picture "${picture}")
            list(GET picture 0 pictureName)
                list(GET picture 1 pictureOption)
                list(GET picture 2 pictureFile)
                list(GET picture 3 pictureTimeout)
                list(GET picture 4 pictureWithoutAll)
                if(pictureWithoutAll)
                    prismlab_add_gpu_case(
                        prismlab_render_${pictureName}_vulkan_without_all TIMEOUT ${pictureTimeout}
                        COMMAND prismlab_render ${pictureOption} "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/${pictureFile}" --backend vulkan --disable-tier all
                    )
                endif()
            endforeach()
            prismlab_add_gpu_case(prismlab_render_caps_vulkan COMMAND prismlab_render --caps --backend vulkan)

            # Compiled materials: the CPU interpreter against the generated HLSL on the GPU, per fixture (needs metagen, DXC, a GPU).
            prismlab_add_gpu_test(prismlab_render_material_test SOURCES tests/MaterialGpuTest.cpp NAME_PREFIX prismlab_render_material_golden)
            # GPU-driven culling against the CPU path, per backend.
            prismlab_add_gpu_test(prismlab_render_gpu_cull_test SOURCES tests/GpuCullTest.cpp NAME_PREFIX prismlab_render_gpu_cull)
            # Uploads through the ring (bands larger than the ring, many recycles, RGBA16F and BC7 readback, stale destinations), per backend.
            prismlab_add_gpu_test(prismlab_render_upload_test SOURCES tests/UploadGpuTest.cpp NAME_PREFIX prismlab_render_upload)
            # Frame graph prepare jobs through the executor and RenderScene: job counts, culled passes, plan order, device thread; per backend.
            prismlab_add_gpu_test(
                prismlab_render_frame_prepare_test SOURCES tests/FrameGraphPrepareGpuTest.cpp NAME_PREFIX prismlab_render_frame_prepare
            )
            # Resource caps, bindless slot lifetime inside a frame and the validation message count, per backend.
            prismlab_add_gpu_test(
                prismlab_render_device_limits_test SOURCES tests/DeviceLimitsGpuTest.cpp NAME_PREFIX prismlab_render_device_limits
                LIBS prismlab_vulkan_thirdparty
            )
            # The same on native Vulkan with the validation layer loaded when installed; any message it reports fails the test.
            prismlab_add_gpu_case(
                prismlab_render_device_limits_vulkan_validation
                COMMAND prismlab_render_device_limits_test --backend vulkan ENVIRONMENT "PRISMLAB_VULKAN_VALIDATION=1"
            )
            # Hi-Z occlusion culling: conservative (never culls what the picture shows), per backend.
            prismlab_add_gpu_test(prismlab_render_occlusion_test SOURCES tests/OcclusionGpuTest.cpp NAME_PREFIX prismlab_render_occlusion)
            # MSDF canvas text at 0.25x, 1x and 8x: CPU reference, GPU and stored goldens, per backend.
            prismlab_add_gpu_test(
                prismlab_render_text_test SOURCES tests/MsdfTextGpuTest.cpp NAME_PREFIX prismlab_render_text_golden LIBS engine::jobs
                DEFINITIONS
                    PRISMLAB_TEST_FONT="${CMAKE_SOURCE_DIR}/thirdparty/fonts/NotoSans-Regular.ttf"
                    PRISMLAB_TEXT_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden"
            )
            # GPU culling and Hi-Z occlusion with the frame graph's planned barriers (native Vulkan): the same checks must pass.
            prismlab_add_gpu_case(
                prismlab_render_gpu_cull_vulkan_planned COMMAND prismlab_render_gpu_cull_test --backend vulkan ENVIRONMENT "PRISMLAB_PLANNED_BARRIERS=1"
            )
            prismlab_add_gpu_case(
                prismlab_render_occlusion_vulkan_planned COMMAND prismlab_render_occlusion_test --backend vulkan ENVIRONMENT "PRISMLAB_PLANNED_BARRIERS=1"
            )
            # The tiers off, for the programs that report a culling result.
            foreach(tier bindless buffer-address indirect-count transient aliasing async-compute timestamps pipeline-cache all)
                prismlab_add_gpu_case(
                    prismlab_render_golden_vulkan_without_${tier}
                    COMMAND prismlab_render --golden-check "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/preview_sphere.png" --backend vulkan --disable-tier ${tier}
                )
                prismlab_add_gpu_case(
                    prismlab_render_gpu_cull_vulkan_without_${tier} COMMAND prismlab_render_gpu_cull_test --backend vulkan --disable-tier ${tier}
                )
                prismlab_add_gpu_case(
                    prismlab_render_occlusion_vulkan_without_${tier} COMMAND prismlab_render_occlusion_test --backend vulkan --disable-tier ${tier}
                )
            endforeach()
        endif()
        add_test(NAME prismlab_render_stress_bench COMMAND prismlab_render --scene stress --bench --instances 2000 --frames 5)
        set_tests_properties(prismlab_render_stress_bench PROPERTIES TIMEOUT 60 RESOURCE_LOCK gpu)
    endif()
endif()
