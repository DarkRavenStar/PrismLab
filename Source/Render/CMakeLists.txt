# Source/Render/CMakeLists.txt
# prismlab_render_core (prismlab::render_core): host-free renderer data (meshes, scene tables, cull, sort, draw stream, frame graph,
# lights, PBR constants, stress scene). No SDL and no third-party library, so it builds and tests with every compiler and a
# runtime that only draws (the scene library) links nothing it does not use.
# prismlab_render_import (prismlab::render_import): editor-time asset work on the same layer: glTF import, image decode (PNG, JPEG,
# EXR), tangents, mesh optimisation, texture compression and its cache, IBL bake. It links the vendored codecs and encoders.
# The GPU side (device, shaders, material preview, the prismlab_render tool) is added below when the apps are built.
# The sources of each library are listed in its add_library call.
add_library(
    prismlab_render_core STATIC
    Mesh.cpp HalfFloat.cpp RenderTables.cpp Cull.cpp RenderSystems.cpp RenderReflection.cpp Occlusion.cpp StressScene.cpp FrameGraph/FrameGraph.cpp ModelAsset.cpp PbrConstants.cpp GraphMaterialPipelines.cpp Lights.cpp ModelShowcase.cpp TextureFormatInfo.cpp ViewerDrawLists.cpp DescriptorSetCache.cpp SrgbConversion.cpp CameraControls.cpp
)
add_library(prismlab::render_core ALIAS prismlab_render_core)
target_include_directories(prismlab_render_core PUBLIC ..)
add_library(
    prismlab_render_import STATIC
    GltfImport.cpp GltfMeshopt.cpp ImageDecode.cpp ImageDecodeExr.cpp Tangents.cpp MeshOptimize.cpp TextureCompression.cpp TextureEncoders.cpp TextureCache.cpp Ibl.cpp PackedVertex.cpp
)
add_library(prismlab::render_import ALIAS prismlab_render_import)
target_link_libraries(prismlab_render_import PUBLIC prismlab::render_core)
# cgltf and stb_image: vendored single headers (thirdparty/cgltf, thirdparty/stb), their warnings are not ours.
target_include_directories(prismlab_render_import SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/thirdparty ${CMAKE_SOURCE_DIR}/thirdparty/miniz)
include(thirdparty.cmake)  # miniz, bc7enc, astcenc, libktx, our KTX2 writer, MikkTSpace, meshoptimizer
# prismlab_miniz (EXR deflate) reaches render_import through prismlab_libktx, which links it once.
target_link_libraries(prismlab_render_import PRIVATE prismlab_bc7enc prismlab_astcenc prismlab_ktx2_writer prismlab_libktx)
target_link_libraries(prismlab_render_import PRIVATE prismlab_meshoptimizer prismlab_mikktspace)
target_link_libraries(prismlab_render_core PUBLIC engine::core engine::jobs engine::profile engine::reflect engine::platform)
# The debugger views of the frame graph's transition rows and of the instance table's rows: an INTERFACE source reaches every
# executable that links render_core, and CMake passes a .natvis source to the MSVC-style linker as /NATVIS.
if(MSVC)
    target_sources(
        prismlab_render_core INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/FrameGraph/framegraph.natvis" "${CMAKE_CURRENT_SOURCE_DIR}/rendertables.natvis"
    )
endif()
# Light, shadow and occlusion settings are reflected (inspector, JSON read their field tables).
# HLSL_HEADER: every struct tagged .Hlsl = true (RenderTables.h, Device.h) is also written as GpuStructs.generated.hlsli, which the shaders include.
metagen_target(prismlab_render_core HEADERS Lights.h Ibl.h RenderTables.h Device.h Cull.h FrameGraph/FrameGraph.h StressScene.h Occlusion.h ModelMaterial.h MeshOptimize.h ParticleDesc.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." HLSL_HEADER GpuStructs.generated.hlsli)
engine_target_warnings(prismlab_render_core)
engine_target_warnings(prismlab_render_import)

if(PRISMLAB_BUILD_APPS)
    # GPU side: Device (native Vulkan and SDL GPU backends), the forward renderer, the material preview.
    add_library(
        prismlab_render_gpu STATIC
        Device.cpp ShaderBlobs.cpp Renderer.cpp MaterialPreview.cpp MaterialCompile.cpp MaterialProgram.cpp EditorPreview.cpp Ui/SdlTextureUpload.cpp FrameGraph/FrameGraphExecutor.cpp GpuCuller.cpp ModelViewer.cpp ParticleSystem.cpp Ui/MsdfTextRenderer.cpp TextureUpload.cpp BufferGrowth.cpp
        Vulkan/VulkanLoader.cpp Vulkan/VulkanDevice.cpp Vulkan/VulkanCommands.cpp Vulkan/VulkanMemory.cpp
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
        Vulkan/VulkanDevice.cpp Vulkan/VulkanCommands.cpp Vulkan/VulkanMemory.cpp Device.cpp
        PROPERTIES COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:Clang,GNU>:-Wno-missing-field-initializers>"
    )
    engine_target_warnings(prismlab_render_gpu)

    # ImGui stats panel (instances, draws, uploads, CPU split; the editor adds it as a dock tab) and the preview -> SDL_Texture bridge.
    add_library(prismlab_render_ui STATIC Ui/StatsPanel.cpp)
    add_library(prismlab::render_ui ALIAS prismlab_render_ui)
    target_link_libraries(prismlab_render_ui PUBLIC prismlab::render_gpu engine::ui engine::reflect imgui)
    engine_target_warnings(prismlab_render_ui)

    # What the GPU test programs and the prismlab_render tool share: the skip exit code, --backend / --disable-tier,
    # device creation with the skip message, SavePng, picture comparison, the closing PASS / FAIL line.
    add_library(prismlab_render_gpu_test_support STATIC Tests/GpuTestSupport.cpp)
    target_include_directories(prismlab_render_gpu_test_support PUBLIC tests)
    target_link_libraries(prismlab_render_gpu_test_support PUBLIC prismlab::render_gpu PRIVATE ${PRISMLAB_SDL_TARGET})
    engine_target_warnings(prismlab_render_gpu_test_support)

    # On Android SDL needs a Java VM, so the command-line tool cannot be a plain executable. With PRISMLAB_ANDROID_RENDER_APP it is
    # built as the SDL main library (libmain.so) of a render-only APK (tools/android.py render); the editor APK carries the editor.
    if(NOT ANDROID OR PRISMLAB_ANDROID_RENDER_APP)
        # prismlab_render: --caps, --preview, --golden-check, --scene stress (no window, no input).
        if(ANDROID)
            add_library(prismlab_render SHARED Tools/RenderTool.cpp)
            set_target_properties(prismlab_render PROPERTIES OUTPUT_NAME main)
            set(PRISMLAB_SHADER_OUTPUT "${CMAKE_BINARY_DIR}/android-shaders")
        else()
            add_executable(prismlab_render Tools/RenderTool.cpp)
            set(PRISMLAB_SHADER_OUTPUT "$<TARGET_FILE_DIR:prismlab_render>/shaders")
        endif()
        target_link_libraries(prismlab_render PRIVATE prismlab::render_gpu prismlab_render_gpu_test_support)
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
        if(Python3_Interpreter_FOUND)  # found once, in the top-level CMakeLists.txt
            # Every shader and include of the folder (the same set the script globs), and the script itself: a new shader
            # needs no list edit, and a changed flag in the script reruns it (the script's stamp then rebuilds every blob).
            file(GLOB PRISMLAB_SHADER_SOURCES CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/Shaders/*.hlsl" "${CMAKE_CURRENT_SOURCE_DIR}/Shaders/*.hlsli")
            # GpuStructs.generated.hlsli: the HLSL of the C++ structs tagged .Hlsl = true, written by metagen (the folder is a property of
            # prismlab_render_core); the shaders include it, so the shader build waits for that target and searches the folder.
            get_target_property(PRISMLAB_GPU_STRUCTS_DIRECTORY prismlab_render_core METAGEN_OUTPUT_DIRECTORY)
            add_custom_target(
                prismlab_render_shaders ALL
                COMMAND ${Python3_EXECUTABLE} -I "${CMAKE_SOURCE_DIR}/tools/compile_shaders.py"
                        "${CMAKE_CURRENT_SOURCE_DIR}/Shaders" "${PRISMLAB_SHADER_OUTPUT}" ${PRISMLAB_DXC_MISSING_ARGUMENT}
                        --include-dir "${PRISMLAB_GPU_STRUCTS_DIRECTORY}"
                DEPENDS ${PRISMLAB_SHADER_SOURCES} "${PRISMLAB_GPU_STRUCTS_DIRECTORY}/GpuStructs.generated.hlsli" "${CMAKE_SOURCE_DIR}/tools/compile_shaders.py"
                COMMENT "Compiling shaders (DXC)"
                VERBATIM
            )
            add_dependencies(prismlab_render_shaders prismlab_render prismlab_render_core)
        endif()
    endif()
endif()

# Every test target and CTest entry of this folder (host-free tests, GPU test programs, the picture cases) lives in Tests/.
set(PRISMLAB_RENDER_SOURCE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")  # Tests/ reads the sources and shaders of this folder
add_subdirectory(Tests)
