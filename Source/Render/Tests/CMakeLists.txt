# Source/Render/Tests/CMakeLists.txt
# The test targets and CTest entries of Source/Render: host-free doctest programs, the frame graph benchmark, and (with the apps)
# the GPU test programs and the prismlab_render picture cases.
# Variables and targets of the parent folder that this file uses: PRISMLAB_RENDER_SOURCE_DIRECTORY, prismlab::render_gpu,
# prismlab_render_gpu_test_support, prismlab_render, prismlab_render_shaders (set or created before add_subdirectory(Tests)).
if(PRISMLAB_BUILD_TESTS)
    # ShaderConstantsTests.cpp: the numbers Cull.hlsl copies from C++ match the C++ constants.
    engine_add_tests(prismlab_render_tests SOURCES RenderCoreTests.cpp SampleCountTests.cpp FrameGraphTests.cpp FrameGraphMultisampleTests.cpp FrameGraphComputeTests.cpp FrameGraphPrepareTests.cpp OcclusionTests.cpp GLTFImportTests.cpp GLTFMeshoptTests.cpp GraphMaterialPipelinesTests.cpp IBLTests.cpp DamagedImageTests.cpp EXRLineOrderTests.cpp LightTests.cpp MaterialTests.cpp ViewerDrawSortParityTests.cpp MeshOptimizeTests.cpp MeshOptimizeSeamTests.cpp TangentTests.cpp RenderSystemsTests.cpp AssetJobTests.cpp ReflectedTypesTests.cpp GPULayoutTests.cpp TextureCompressionTests.cpp DescriptorSetCacheTests.cpp FrameDataRingTests.cpp FrameSlotTests.cpp CameraControlsTests.cpp PanelRenderSizeTests.cpp SceneColorAtlasTests.cpp ShaderConstantsTests.cpp FrameGraphInvariantTests.cpp LIBS prismlab::render_import engine::core_study engine::graph prismlab_meshoptimizer)
    # IBLTests.cpp calls the vendored stb_image through read callbacks, an entry point the app does not use.
    target_include_directories(prismlab_render_tests SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/ThirdParty)
    target_compile_definitions(prismlab_render_tests PRIVATE PRISMLAB_SHADER_SOURCE_DIR="${PRISMLAB_RENDER_SOURCE_DIRECTORY}/Shaders")
    # Its own executable because it replaces the global operator new: a repeated frame of the model viewer's draw lists allocates nothing.
    if(NOT "thread" IN_LIST PRISMLAB_SANITIZE)  # Cmake/Sanitizers.cmake
        engine_add_tests(prismlab_render_draw_list_allocation_tests SOURCES ViewerDrawListAllocationTests.cpp LIBS prismlab::render_core)
    endif()

    # The debugger views (framegraph.natvis, rendertables.natvis): well-formed, in the schema subset the project's views use.
    # Whether they read right is checked by hand in a debugger.
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(
        NAME prismlab_render_natvis
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/Cmake/CheckNatvis.py"
                "${PRISMLAB_RENDER_SOURCE_DIRECTORY}/FrameGraph/framegraph.natvis"
                "${PRISMLAB_RENDER_SOURCE_DIRECTORY}/rendertables.natvis"
    )
    # The sheen albedo table in PBRLighting.hlsli is the integral Tools/SheenAlbedoTable.py computes (KHR_materials_sheen).
    add_test(NAME prismlab_render_sheen_albedo_table COMMAND ${CMAKE_TEST_LAUNCHER} "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/Tools/SheenAlbedoTable.py" --check)
    set_tests_properties(prismlab_render_sheen_albedo_table PROPERTIES TIMEOUT 300)

    # Per-frame viewer draw-list preparation, without a GPU.
    engine_add_benchmark(prismlab_viewer_prepare_bench SOURCES ${PRISMLAB_RENDER_SOURCE_DIRECTORY}/Bench/ViewerPrepareBench.cpp LIBS prismlab::render_core)

    # Not a CTest test: what a jobs::JobSystem ParallelFor gives the DOD frame preparation (cull, keys, radix sort, table fill).
    engine_add_benchmark(prismlab_render_dod_parallel_bench SOURCES ${PRISMLAB_RENDER_SOURCE_DIRECTORY}/Bench/DODParallelBench.cpp LIBS prismlab::render_core)

    # Not a CTest test: bytes, encode time, quality and mip residency of every texture codec on the images of one model (Docs/Benchmarks/Render.md).
    engine_add_benchmark(prismlab_texture_codec_bench SOURCES TextureCodecBench.cpp LIBS prismlab::render_import)
endif()

if(PRISMLAB_BUILD_APPS)
    if(PRISMLAB_BUILD_TESTS)
        engine_add_tests(prismlab_render_ui_tests SOURCES StatsPanelTests.cpp LIBS prismlab::render_ui)
        target_include_directories(prismlab_render_ui_tests PRIVATE ${PRISMLAB_RENDER_SOURCE_DIRECTORY})
    endif()
    # Host-free tests of what the GPU library does without a device: the frame graph executor's plan walk (imported
    # textures only), the material compile step, the model viewer's picture hash and the shader blob reader.
    if(PRISMLAB_BUILD_TESTS)
        engine_add_tests(
            prismlab_render_executor_tests SOURCES BindlessPipelineChoiceTests.cpp FrameGraphExecutorTests.cpp RenderDocCaptureTests.cpp GPUCullProbeTests.cpp MaterialCompileTests.cpp ParticleSystemTests.cpp ViewerPictureHashTests.cpp ShaderBlobTests.cpp PictureCompareTests.cpp ModelViewerNullDeviceTests.cpp RendererPolicyTests.cpp VulkanDeviceGuardTests.cpp LIBS prismlab::render_gpu prismlab_render_gpu_test_support prismlab_vulkan_thirdparty engine::core_study
        )
    endif()

    if(NOT ANDROID OR PRISMLAB_ANDROID_RENDER_APP)
        # Every GPU test goes through these two functions, so the rules about skipping, locking and time limits live
        # in one place: exit code 77 = SKIP (no such device, or shaders not compiled), RESOURCE_LOCK gpu = one device at a time
        # (Check.py counts the tests that carry it), and a time limit so a hung device cannot hold the machine.
        set(PRISMLAB_GPU_BACKENDS direct3d12 sdlgpu-vulkan vulkan)  # SDL GPU on Direct3D 12, SDL GPU on Vulkan, native Vulkan
        set(PRISMLAB_GPU_SKIP_EXIT_CODE 77)
        set(PRISMLAB_GPU_TEST_TIMEOUT_SECONDS 60)
        set(PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS 120)  # the viewer pictures render several frames
        # Native Vulkan: load the validation layer (when installed) and its synchronisation checks.
        set(PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT
            PRISMLAB_VULKAN_VALIDATION=1 VK_LAYER_VALIDATE_SYNC=1 VK_KHRONOS_VALIDATION_VALIDATE_SYNC=1
        )
        # One CTest entry:  prismlab_add_gpu_case(<test name> COMMAND <exe> <args...> [TIMEOUT s] [ENVIRONMENT VAR=value ...])
        function(prismlab_add_gpu_case name)
            cmake_parse_arguments(ARG "" "TIMEOUT" "COMMAND;ENVIRONMENT" ${ARGN})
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
            target_link_libraries(${target} PRIVATE engine::quiet_crash_dialogs prismlab::render_gpu prismlab_render_gpu_test_support ${ARG_LIBS})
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
        #   viewer_studio: the material grid in the bundled studio environment (OpenEXR) with HDR bloom, the larger IBL bake
        set(
            PRISMLAB_RENDER_PICTURES
            "golden|--golden-check|preview_sphere.png|${PRISMLAB_GPU_TEST_TIMEOUT_SECONDS}|OFF"
            "viewer_golden|--viewer-golden|viewer_material_grid.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|OFF"
            "viewer_lights_golden|--viewer-lights-golden|viewer_lit_grid.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|ON"
            "viewer_alpha_golden|--viewer-alpha-golden|viewer_alpha_blend.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|ON"
            "viewer_normal_golden|--viewer-normal-golden|viewer_normal_map.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|OFF"
            "viewer_coat_golden|--viewer-coat-golden|viewer_clearcoat_transform.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|ON"
            "viewer_studio_golden|--viewer-studio-golden|viewer_studio_bloom.png|${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS}|OFF"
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
                    COMMAND prismlab_render ${pictureOption} "${CMAKE_CURRENT_SOURCE_DIR}/Golden/${pictureFile}" --backend ${backend}
                )
                # Picture options on the command line must not change a golden run: one picture stands for all of them.
                if(pictureName STREQUAL "viewer_golden")
                    prismlab_add_gpu_case(
                        prismlab_render_${pictureName}_${backend}_default_options TIMEOUT ${pictureTimeout}
                        COMMAND prismlab_render ${pictureOption} "${CMAKE_CURRENT_SOURCE_DIR}/Golden/${pictureFile}"
                                --backend ${backend} --exposure 2 --distance-scale 0.5 --env-yaw 1 --background-peak 1
                                --lods 2 --tangents off --bloom off --bloom-intensity 2 --hdr-format rgba16f --ibl-size 32
                                --background-size 32 --light none --shadow off --shadow-size 32 --sun-scale 2 --yaw 1
                                --pitch 1 --size 32 --shape cube --color 0,1,0 --metallic 1 --roughness 1 --msaa 4 --env sky
                    )
                endif()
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
                COMMAND prismlab_render ${pictureOption} "${CMAKE_CURRENT_SOURCE_DIR}/Golden/${pictureFile}" --backend vulkan
                ENVIRONMENT "PRISMLAB_PLANNED_BARRIERS=1"
            )
            # The full-barrier path (PRISMLAB_PLANNED_BARRIERS=0) keeps its own run so it matches the same stored images.
            prismlab_add_gpu_case(
                prismlab_render_${pictureName}_vulkan_full_barrier TIMEOUT ${pictureTimeout}
                COMMAND prismlab_render ${pictureOption} "${CMAKE_CURRENT_SOURCE_DIR}/Golden/${pictureFile}" --backend vulkan
                ENVIRONMENT "PRISMLAB_PLANNED_BARRIERS=0"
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
                        COMMAND prismlab_render ${pictureOption} "${CMAKE_CURRENT_SOURCE_DIR}/Golden/${pictureFile}" --backend vulkan --disable-tier all
                    )
                endif()
            endforeach()
            prismlab_add_gpu_case(prismlab_render_caps_vulkan COMMAND prismlab_render --caps --backend vulkan)

            # Compiled materials: the CPU interpreter against the generated HLSL on the GPU, per fixture (needs metagen, DXC, a GPU).
            prismlab_add_gpu_test(
                prismlab_render_material_gpu_tests SOURCES MaterialGPUTest.cpp NAME_PREFIX prismlab_render_material_golden
                LIBS engine::core_study
            )
            # GPU-driven culling against the CPU path, per backend.
            prismlab_add_gpu_test(prismlab_render_gpu_cull_gpu_tests SOURCES GPUCullTest.cpp NAME_PREFIX prismlab_render_gpu_cull)
            # Uploads through the ring (bands larger than the ring, many recycles, RGBA16F and BC7 readback, stale destinations), per backend.
            prismlab_add_gpu_test(prismlab_render_upload_gpu_tests SOURCES UploadGPUTest.cpp NAME_PREFIX prismlab_render_upload)
            # Frame graph prepare jobs through the executor and RenderScene: job counts, culled passes, plan order, device thread; per backend.
            prismlab_add_gpu_test(
                prismlab_render_frame_prepare_gpu_tests SOURCES FrameGraphPrepareGPUTest.cpp NAME_PREFIX prismlab_render_frame_prepare
            )
            prismlab_add_gpu_test(
                prismlab_render_frame_slots_gpu_tests SOURCES FrameSlotsGPUTest.cpp NAME_PREFIX prismlab_render_frame_slots
                LIBS prismlab_vulkan_thirdparty
            )
            prismlab_add_gpu_case(
                prismlab_render_frame_slots_vulkan_validation
                COMMAND prismlab_render_frame_slots_gpu_tests --backend vulkan ENVIRONMENT "PRISMLAB_VULKAN_VALIDATION=1"
            )
            # The same with PRISMLAB_FRAME_SLOTS set around it: the program checks the requested counts all the same. No skip
            # exit code here, so a program that gives up because of the variable fails.
            add_test(
                NAME prismlab_render_frame_slots_vulkan_environment
                COMMAND prismlab_render_frame_slots_gpu_tests --backend vulkan
            )
            set_tests_properties(
                prismlab_render_frame_slots_vulkan_environment
                PROPERTIES ENVIRONMENT PRISMLAB_FRAME_SLOTS=1 SKIP_REGULAR_EXPRESSION "SKIP: no GPU device"
                           TIMEOUT ${PRISMLAB_GPU_TEST_TIMEOUT_SECONDS} RESOURCE_LOCK gpu
            )
            # The validation layer reports a deliberate fault (a buffer of size 0, a write-after-write hazard) and stays silent on the
            # corrected one: a clean run of the other tests means the layer was active. Skips when the layer is not installed.
            # Native Vulkan only (no case for the other backends: a skipped GPU test fails a run that requires a GPU).
            add_executable(prismlab_render_validation_probe_gpu_tests ValidationProbeGPUTest.cpp)
            target_link_libraries(
                prismlab_render_validation_probe_gpu_tests
                PRIVATE engine::quiet_crash_dialogs prismlab::render_gpu prismlab_render_gpu_test_support prismlab_vulkan_thirdparty
            )
            # Vulkan create-info structs are filled with designated initializers that leave pNext and other fields zero on purpose.
            set_source_files_properties(
                ValidationProbeGPUTest.cpp PROPERTIES COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:Clang,GNU>:-Wno-missing-field-initializers>"
            )
            engine_target_warnings(prismlab_render_validation_probe_gpu_tests)
            engine_embed_manifest(prismlab_render_validation_probe_gpu_tests)
            if(TARGET prismlab_render_shaders)
                add_dependencies(prismlab_render_validation_probe_gpu_tests prismlab_render_shaders)
            endif()
            prismlab_add_gpu_case(
                prismlab_render_validation_probe_vulkan COMMAND prismlab_render_validation_probe_gpu_tests --backend vulkan
            )
            # The probe under the exact environment of the *_sync_validation tests: it fails when that environment does not make the
            # layer report an unsynchronized write, so those tests really check synchronization.
            prismlab_add_gpu_case(
                prismlab_render_validation_probe_vulkan_sync_environment
                COMMAND prismlab_render_validation_probe_gpu_tests --backend vulkan --use-environment
                ENVIRONMENT PRISMLAB_VULKAN_VALIDATION=1 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            # The persistent VkPipelineCache (cold and warm timings, damaged files) and the tile-memory policy. Native Vulkan only.
            add_executable(prismlab_render_pipeline_cache_gpu_tests PipelineCacheGPUTest.cpp)
            target_link_libraries(
                prismlab_render_pipeline_cache_gpu_tests
                PRIVATE engine::quiet_crash_dialogs prismlab::render_gpu prismlab_render_gpu_test_support prismlab_vulkan_thirdparty
            )
            engine_target_warnings(prismlab_render_pipeline_cache_gpu_tests)
            engine_embed_manifest(prismlab_render_pipeline_cache_gpu_tests)
            if(TARGET prismlab_render_shaders)
                add_dependencies(prismlab_render_pipeline_cache_gpu_tests prismlab_render_shaders)
            endif()
            prismlab_add_gpu_case(
                prismlab_render_pipeline_cache_vulkan COMMAND prismlab_render_pipeline_cache_gpu_tests --backend vulkan
            )
            # Resource caps, bindless slot lifetime inside a frame and the validation message count, per backend.
            prismlab_add_gpu_test(
                prismlab_render_device_limits_gpu_tests SOURCES DeviceLimitsGPUTest.cpp NAME_PREFIX prismlab_render_device_limits
                LIBS prismlab_vulkan_thirdparty
            )
            # The same on native Vulkan with the validation layer loaded when installed; any message it reports fails the test.
            prismlab_add_gpu_case(
                prismlab_render_device_limits_vulkan_validation
                COMMAND prismlab_render_device_limits_gpu_tests --backend vulkan ENVIRONMENT "PRISMLAB_VULKAN_VALIDATION=1"
            )
            # And with two frame slots: the frame-data ring checks run on the rings of both.
            prismlab_add_gpu_case(
                prismlab_render_device_limits_vulkan_two_slots
                COMMAND prismlab_render_device_limits_gpu_tests --backend vulkan --frame-slots 2
                ENVIRONMENT "PRISMLAB_VULKAN_VALIDATION=1"
            )
            # CPU culling with particles (the barriers between their compute passes and the draw) and the tables of two scenes,
            # per backend; on native Vulkan again with the planned barriers under synchronisation validation.
            prismlab_add_gpu_test(
                prismlab_render_renderer_gpu_tests SOURCES RendererGPUTest.cpp NAME_PREFIX prismlab_render_renderer
                LIBS prismlab_vulkan_thirdparty
            )
            # KHR_materials_transmission / volume: a glass sphere shows, bends and absorbs the backdrop behind it, per backend; on native
            # Vulkan again with the validation layer and the planned barriers: the copy of the opaque scene is sampled and then drawn
            # into again, so every transition has to be right.
            prismlab_add_gpu_test(
                prismlab_render_transmission_gpu_tests SOURCES TransmissionGPUTest.cpp NAME_PREFIX prismlab_render_transmission
            )
            # Rules of the glTF specification that show only in a picture (facing, layers of glass, energy), per backend.
            prismlab_add_gpu_test(
                prismlab_render_surface_rules_gpu_tests SOURCES SurfaceRulesGPUTest.cpp NAME_PREFIX prismlab_render_surface_rules
            )
            prismlab_add_gpu_case(
                prismlab_render_transmission_vulkan_sync_validation COMMAND prismlab_render_transmission_gpu_tests --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=1 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            prismlab_add_gpu_case(
                prismlab_render_transmission_vulkan_full_barrier_sync_validation
                COMMAND prismlab_render_transmission_gpu_tests --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=0 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            prismlab_add_gpu_case(
                prismlab_render_renderer_vulkan_sync_validation COMMAND prismlab_render_renderer_gpu_tests --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=1 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            prismlab_add_gpu_case(
                prismlab_render_renderer_vulkan_full_barrier_sync_validation
                COMMAND prismlab_render_renderer_gpu_tests --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=0 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            # MSAA: a 4-sample clear resolved without shaders, the multisampled readback refused, and the material preview at 1 and
            # 4 samples (partly covered edge pixels only with 4), per backend; on native Vulkan again with the planned barriers
            # under synchronisation validation (the resolve target's transition and the multisampled attachments).
            prismlab_add_gpu_test(
                prismlab_render_multisample_gpu_tests SOURCES MultisampleGPUTest.cpp NAME_PREFIX prismlab_render_multisample
            )
            prismlab_add_gpu_case(
                prismlab_render_multisample_vulkan_sync_validation COMMAND prismlab_render_multisample_gpu_tests --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=1 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            prismlab_add_gpu_case(
                prismlab_render_multisample_vulkan_full_barrier_sync_validation
                COMMAND prismlab_render_multisample_gpu_tests --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=0 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            # The model showcase lit by an environment, with the debug layers on, per backend; on native Vulkan again with planned
            # barriers under synchronisation validation. A message of a layer fails the run, whichever way it is reported.
            prismlab_add_gpu_test(
                prismlab_render_showcase_environment_gpu_tests SOURCES ShowcaseEnvironmentGPUTest.cpp
                NAME_PREFIX prismlab_render_showcase_environment
            )
            prismlab_add_gpu_case(
                prismlab_render_showcase_environment_vulkan_sync_validation
                COMMAND prismlab_render_showcase_environment_gpu_tests --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=1 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            prismlab_add_gpu_case(
                prismlab_render_showcase_environment_vulkan_full_barrier_sync_validation
                COMMAND prismlab_render_showcase_environment_gpu_tests --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=0 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            set(
                showcaseEnvironmentTests
                prismlab_render_showcase_environment_vulkan_sync_validation
                prismlab_render_showcase_environment_vulkan_full_barrier_sync_validation
            )
            foreach(backend ${PRISMLAB_GPU_BACKENDS})
                list(APPEND showcaseEnvironmentTests prismlab_render_showcase_environment_${backend})
            endforeach()
            set_tests_properties(
                ${showcaseEnvironmentTests}
                PROPERTIES FAIL_REGULAR_EXPRESSION "Validation Error;Validation Warning;VUID-;D3D12 ERROR;D3D12 WARNING"
            )
            # Where the shader step may not skip (PRISMLAB_REQUIRE_DXC) a build has the blobs, so these programs fail a
            # section (or a picture) that finds none. Elsewhere they report it as a skip (exit code 77).
            if(PRISMLAB_REQUIRE_DXC AND TARGET prismlab_render_shaders AND NOT ANDROID)
                foreach(target prismlab_render_frame_prepare_gpu_tests prismlab_render_device_limits_gpu_tests
                        prismlab_render_renderer_gpu_tests prismlab_render_transmission_gpu_tests prismlab_render
                        prismlab_render_surface_rules_gpu_tests
                        prismlab_render_showcase_environment_gpu_tests prismlab_render_material_gpu_tests
                        prismlab_render_pipeline_cache_gpu_tests
                        prismlab_render_multisample_gpu_tests)
                    target_compile_definitions(${target} PRIVATE PRISMLAB_HAS_SHADER_BLOBS=1)
                endforeach()
            endif()
            # A folder named with --shaders that holds none is a mistake in the command, in every build: a failure, not a skip.
            if(NOT ANDROID)
                foreach(option golden-check viewer-golden)
                    string(REPLACE "-" "_" optionName "${option}")
                    set(test prismlab_render_missing_shaders_${optionName}_vulkan)
                    add_test(
                        NAME ${test}
                        COMMAND prismlab_render --${option} "${CMAKE_CURRENT_BINARY_DIR}/unused.png" --backend vulkan
                                --shaders "${CMAKE_CURRENT_BINARY_DIR}/no_shaders_here"
                    )
                    set_tests_properties(
                        ${test}
                        PROPERTIES PASS_REGULAR_EXPRESSION "FAIL: shaders not loaded" SKIP_REGULAR_EXPRESSION "SKIP: no GPU device"
                                   TIMEOUT ${PRISMLAB_GPU_TEST_TIMEOUT_SECONDS} RESOURCE_LOCK gpu
                    )
                endforeach()
            endif()
            # Planned barriers with synchronisation validation: any message fails the run.
            prismlab_add_gpu_case(
                prismlab_render_golden_vulkan_sync_validation
                COMMAND prismlab_render --golden-check "${CMAKE_CURRENT_SOURCE_DIR}/Golden/preview_sphere.png" --backend vulkan
                ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=1 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            # Hi-Z occlusion culling: conservative (never culls what the picture shows), per backend.
            prismlab_add_gpu_test(prismlab_render_occlusion_gpu_tests SOURCES OcclusionGPUTest.cpp NAME_PREFIX prismlab_render_occlusion)
            # MSDF canvas text at 0.25x, 1x and 8x: CPU reference, GPU and stored goldens, per backend.
            prismlab_add_gpu_test(
                prismlab_render_text_gpu_tests SOURCES MSDFTextGPUTest.cpp NAME_PREFIX prismlab_render_text_golden LIBS engine::jobs
                DEFINITIONS
                    PRISMLAB_TEST_FONT="${CMAKE_SOURCE_DIR}/ThirdParty/fonts/NotoSans-Regular.ttf"
                    PRISMLAB_TEXT_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/Golden"
            )
            # Same rule as for the programs above: where the build has the blobs, these fail a run that finds none.
            if(PRISMLAB_REQUIRE_DXC AND TARGET prismlab_render_shaders AND NOT ANDROID)
                foreach(target prismlab_render_gpu_cull_gpu_tests prismlab_render_occlusion_gpu_tests prismlab_render_text_gpu_tests)
                    target_compile_definitions(${target} PRIVATE PRISMLAB_HAS_SHADER_BLOBS=1)
                endforeach()
            endif()
            # GPU culling and Hi-Z occlusion with the frame graph's planned barriers (native Vulkan): the same checks must pass.
            prismlab_add_gpu_case(
                prismlab_render_gpu_cull_vulkan_planned COMMAND prismlab_render_gpu_cull_gpu_tests --backend vulkan ENVIRONMENT "PRISMLAB_PLANNED_BARRIERS=1"
            )
            prismlab_add_gpu_case(
                prismlab_render_occlusion_vulkan_planned COMMAND prismlab_render_occlusion_gpu_tests --backend vulkan ENVIRONMENT "PRISMLAB_PLANNED_BARRIERS=1"
            )
            # Again under synchronisation validation: on a device with a MAX depth resolve the 4-sample case covers the barrier
            # from the depth resolve (end of the first forward pass) to the Hi-Z build that samples the resolved depth. A message
            # of the layer fails the run.
            prismlab_add_gpu_case(
                prismlab_render_occlusion_vulkan_sync_validation COMMAND prismlab_render_occlusion_gpu_tests --backend vulkan
                TIMEOUT ${PRISMLAB_GPU_PICTURE_TIMEOUT_SECONDS} ENVIRONMENT PRISMLAB_PLANNED_BARRIERS=1 ${PRISMLAB_GPU_SYNC_VALIDATION_ENVIRONMENT}
            )
            set_tests_properties(
                prismlab_render_occlusion_vulkan_sync_validation
                PROPERTIES FAIL_REGULAR_EXPRESSION "Validation Error;Validation Warning;VUID-"
            )
            # The tiers off, for the programs that report a culling result.
            foreach(tier bindless buffer-address indirect-count transient aliasing async-compute timestamps pipeline-cache wave-ops all)
                prismlab_add_gpu_case(
                    prismlab_render_golden_vulkan_without_${tier}
                    COMMAND prismlab_render --golden-check "${CMAKE_CURRENT_SOURCE_DIR}/Golden/preview_sphere.png" --backend vulkan --disable-tier ${tier}
                )
                prismlab_add_gpu_case(
                    prismlab_render_gpu_cull_vulkan_without_${tier} COMMAND prismlab_render_gpu_cull_gpu_tests --backend vulkan --disable-tier ${tier}
                )
                prismlab_add_gpu_case(
                    prismlab_render_occlusion_vulkan_without_${tier} COMMAND prismlab_render_occlusion_gpu_tests --backend vulkan --disable-tier ${tier}
                )
            endforeach()
        endif()
        add_test(NAME prismlab_render_stress_bench COMMAND prismlab_render --scene stress --bench --instances 2000 --frames 5)
        set_tests_properties(prismlab_render_stress_bench PROPERTIES TIMEOUT 60 RESOURCE_LOCK gpu)
        # A run shorter than the warm-up still measures its last frame.
        add_test(NAME prismlab_render_stress_bench_of_one_frame
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} "-DEXPECTED_OUTPUT=draw commands recorded [1-9]"
                         "-DCOMMAND_LINE=$<TARGET_FILE:prismlab_render>;--scene;stress;--instances;2000;--frames;1"
                         -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
        # It draws, unlike the run above: skipped without a GPU.
        set_tests_properties(prismlab_render_stress_bench_of_one_frame
                             PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP: no GPU device|SKIP: shaders not compiled" TIMEOUT 60 RESOURCE_LOCK gpu)
        # What the import of a model leaves out is said for the models of the stress scene too, as --viewer says it.
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/unknown_extension.gltf" [=[{
            "asset": { "version": "2.0" },
            "extensionsUsed": ["EXT_of_another_program"],
            "scene": 0,
            "scenes": [{ "nodes": [0] }],
            "nodes": [{ "mesh": 0 }],
            "meshes": [{ "primitives": [{ "attributes": { "POSITION": 0 } }] }],
            "accessors": [{ "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0] }],
            "bufferViews": [{ "buffer": 0, "byteLength": 36 }],
            "buffers": [{ "byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA" }]
        }]=])
        add_test(NAME prismlab_render_stress_models_name_what_is_left_out
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} "-DEXPECTED_OUTPUT=warning: .*EXT_of_another_program"
                         "-DCOMMAND_LINE=$<TARGET_FILE:prismlab_render>;--scene;stress;--models;${CMAKE_CURRENT_BINARY_DIR}/unknown_extension.gltf;--no-env;--instances;1;--frames;1"
                         -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
        set_tests_properties(prismlab_render_stress_models_name_what_is_left_out
                             PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP: no GPU device|SKIP: shaders not compiled" TIMEOUT 60 RESOURCE_LOCK gpu)
        # An --instances value outside the range is an argument error, not a scene of billions of rows.
        foreach(instanceCount -1 1000001)
            add_test(
                NAME prismlab_render_rejects_instances_${instanceCount}
                COMMAND prismlab_render --scene stress --bench --instances ${instanceCount} --frames 1
            )
            set_tests_properties(
                prismlab_render_rejects_instances_${instanceCount}
                PROPERTIES PASS_REGULAR_EXPRESSION "--instances must be a number from 0 to" TIMEOUT 60
            )
        endforeach()
        # Usage errors exit 2 with a message (ExpectExitCode.cmake checks the code and the text; no device is opened):
        # an unknown option is never ignored, and the CPU stress benchmark refuses the options only its GPU path reads.
        function(prismlab_add_render_usage_test name expectedOutput)
            add_test(NAME ${name}
                     COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} -DEXPECTED_EXIT_CODE=2 "-DEXPECTED_OUTPUT=${expectedOutput}"
                             "-DCOMMAND_LINE=$<TARGET_FILE:prismlab_render>;${ARGN}"
                             -P ${CMAKE_SOURCE_DIR}/Source/CLI/Tests/ExpectExitCode.cmake)
            set_tests_properties(${name} PROPERTIES TIMEOUT 60)
        endfunction()
        prismlab_add_render_usage_test(prismlab_render_rejects_unknown_option "unknown or incomplete option --no-such-option"
                                       --caps --no-such-option)
        prismlab_add_render_usage_test(prismlab_render_rejects_incomplete_option "unknown or incomplete option --backend"
                                       --caps --backend)
        # An option is never taken as another option's value: --frames lacks its count, and --no-such-option is still unknown.
        prismlab_add_render_usage_test(prismlab_render_rejects_option_as_value "unknown or incomplete option --frames"
                                       --frames --no-such-option --caps)
        # A misspelt name must not end as a skipped test or as a picture without what was asked for.
        prismlab_add_render_usage_test(prismlab_render_rejects_unknown_backend "--backend vulkn: expected vulkan"
                                       --caps --backend vulkn)
        prismlab_add_render_usage_test(prismlab_render_rejects_unknown_tier "--disable-tier transient,bindles: expected"
                                       --caps --disable-tier transient,bindles)
        prismlab_add_render_usage_test(prismlab_render_rejects_unknown_light "--light sun,spott: expected"
                                       --caps --light sun,spott)
        prismlab_add_render_usage_test(prismlab_render_rejects_bad_cull_mode "--cull fast: expected cpu, gpu or auto"
                                       --caps --cull fast)
        # A count or size option that is negative, too large or not a number is a usage error, not a wrapped 32-bit value.
        prismlab_add_render_usage_test(prismlab_render_rejects_negative_ibl_size
                                       "--ibl-size -1: expected a whole number from 0 to 16384" --caps --ibl-size -1)
        prismlab_add_render_usage_test(prismlab_render_rejects_negative_lods
                                       "--lods -1: expected a whole number from 0 to 16" --caps --lods -1)
        prismlab_add_render_usage_test(prismlab_render_rejects_particle_text
                                       "--particles many: expected a whole number from 0 to 1048576" --caps --particles many)
        prismlab_add_render_usage_test(prismlab_render_rejects_many_material_variants
                                       "--material-variants must be at most 65536" --scene stress --bench --material-variants 65537)
        prismlab_add_render_usage_test(prismlab_render_rejects_size_without_height
                                       "--size 512x: expected N or WxH, each from 1 to 16384" --caps --size 512x)
        prismlab_add_render_usage_test(prismlab_render_rejects_zero_size
                                       "--size 0x0: expected N or WxH, each from 1 to 16384" --caps --size 0x0)
        # A turntable writes its own pictures: one more picture or a benchmark beside it would be left out without a message.
        prismlab_add_render_usage_test(prismlab_render_rejects_turntable_with_screenshot
                                       "--turntable cannot be used with --screenshot or --bench"
                                       --viewer no_such_model.glb --turntable unused_folder --screenshot unused.png)
        prismlab_add_render_usage_test(prismlab_render_rejects_turntable_with_bench
                                       "--turntable cannot be used with --screenshot or --bench"
                                       --viewer no_such_model.glb --turntable unused_folder --bench)
        prismlab_add_render_usage_test(prismlab_render_rejects_turntable_without_viewer
                                       "--turntable needs --viewer" --scene stress --instances 1 --frames 1 --turntable unused_folder)
        # Text where a number belongs is a usage error, not a 0 (a black picture for --exposure).
        prismlab_add_render_usage_test(prismlab_render_rejects_exposure_text "--exposure bright: expected a number"
                                       --caps --exposure bright)
        prismlab_add_render_usage_test(prismlab_render_rejects_number_with_unit "--yaw 90deg: expected a number"
                                       --caps --yaw 90deg)
        prismlab_add_render_usage_test(prismlab_render_rejects_incomplete_color
                                       "--color 0.8,0.3: expected three numbers r,g,b" --caps --color 0.8,0.3)
        prismlab_add_render_usage_test(prismlab_render_rejects_frames_text
                                       "--frames ten: expected a whole number from 0 to 1048576" --caps --frames ten)
        prismlab_add_render_usage_test(prismlab_render_rejects_large_supersample
                                       "--supersample 9: expected a whole number from 0 to 4" --caps --supersample 9)
        prismlab_add_render_usage_test(prismlab_render_rejects_three_frame_slots
                                       "--frame-slots 3: expected a whole number from 0 to 2" --caps --frame-slots 3)
        # The viewer's and the preview's pictures are square: a height is never dropped without a word.
        prismlab_add_render_usage_test(prismlab_render_rejects_wide_viewer_picture
                                       "--size 64x32: the pictures of --viewer and --preview are square"
                                       --viewer grid --size 64x32 --screenshot "${CMAKE_CURRENT_BINARY_DIR}/wide_unused.png")
        # Output that cannot be written to the file asked for is an error, not a run that ends with exit code 0.
        prismlab_add_render_usage_test(prismlab_render_rejects_stdout_file_without_folder "--stdout-file: cannot open"
                                       --scene stress --bench --instances 100 --frames 1
                                       --stdout-file "${CMAKE_CURRENT_BINARY_DIR}/no_such_folder/out.txt")
        # An Android app has no console: the file holds the reason of a failure too, not the exit code alone.
        add_test(NAME prismlab_render_rejects_model_into_stdout_file
                 COMMAND ${CMAKE_TEST_LAUNCHER} ${CMAKE_COMMAND} "-DTOOL=$<TARGET_FILE:prismlab_render>"
                         "-DOUTPUT_FILE=${CMAKE_CURRENT_BINARY_DIR}/stdout_file_test.txt"
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/ExpectStdoutFile.cmake)
        set_tests_properties(prismlab_render_rejects_model_into_stdout_file PROPERTIES TIMEOUT 60)
        # --msaa takes 1, 2, 4 or 8 only. A multisample count with --occlusion on needs a device with a MAX depth resolve (the
        # Hi-Z pyramid reads the depth resolved with MAX): SDL GPU has none, so the GPU stress run is refused there instead of
        # silently measuring frustum culling. Needs a GPU (skipped without one).
        prismlab_add_render_usage_test(prismlab_render_rejects_bad_msaa "--msaa 3: expected 1, 2, 4 or 8" --caps --msaa 3)
        prismlab_add_render_usage_test(prismlab_render_rejects_msaa_with_occlusion_without_max_resolve
                                       "--occlusion on --msaa [248]: no MAX depth resolve on sdlgpu"
                                       --scene stress --backend sdlgpu --instances 100 --frames 1 --cull gpu --occlusion on
                                       --msaa 4 --screenshot "${CMAKE_CURRENT_BINARY_DIR}/msaa_occlusion_unused.png")
        set_tests_properties(prismlab_render_rejects_msaa_with_occlusion_without_max_resolve
                             PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP: no GPU device|SKIP: shaders not compiled" RESOURCE_LOCK gpu)
        foreach(gpuOnlyOption "--backend;vulkan" "--cull;gpu" "--occlusion;on" "--frame-graph" "--particles;100" "--msaa;4")
            list(GET gpuOnlyOption 0 optionName)
            string(REPLACE "--" "" testSuffix "${optionName}")
            prismlab_add_render_usage_test(prismlab_render_stress_bench_rejects_${testSuffix}
                                           "CPU benchmark \\(no GPU device\\) and cannot use ${optionName}"
                                           --scene stress --bench --instances 100 --frames 1 ${gpuOnlyOption})
        endforeach()
        prismlab_add_gpu_case(prismlab_render_viewer_bench COMMAND prismlab_render --viewer grid --bench --instances 100 --frames 5)
        # Guards against capturing block-local state by reference in the transmission passes (a Release-only crash otherwise: the
        # passes run after the block ended, Debug keeps those stack slots intact). The bundled glTF models with glass go through the whole import, upload and frame graph, under the validation layer.
        foreach(glassModel ToyCar FlightHelmet_1k)
            prismlab_add_gpu_case(
                prismlab_render_viewer_glass_${glassModel}
                COMMAND prismlab_render --viewer "${CMAKE_SOURCE_DIR}/Assets/${glassModel}.glb" --size 256x256
                ENVIRONMENT "PRISMLAB_VULKAN_VALIDATION=1"
            )
        endforeach()
    endif()
endif()
