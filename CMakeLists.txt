# CMakeLists.txt
# PrismLab: node-graph material workbench. Builds the engine modules (Source/), SDL3 and Dear ImGui (docking, from the ThirdParty/ submodules).
cmake_minimum_required(VERSION 3.22)  # 3.22 so the Android SDK CMake (3.22.1) can build it
# The version is set only here: PrismLabCLI --version, the package texts and the Android and OpenHarmony/HarmonyOS apps read it.
project(prismlab VERSION 1.0.0 LANGUAGES C CXX)

# The OpenHarmony/HarmonyOS SDK's libc++ (15) hides std::ranges algorithms unless experimental parts are enabled.
if(OHOS)
    add_compile_definitions(_LIBCPP_ENABLE_EXPERIMENTAL)
endif()
# The editor as the native library of an OpenHarmony/HarmonyOS app package (Tools/OHOS.py app) instead of a plain executable.
option(PRISMLAB_OHOS_APP "Build the editor as libmain.so for an OpenHarmony/HarmonyOS app package" OFF)
if(PRISMLAB_OHOS_APP)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    # An app package carries libSDL3.so only: no versioned names, or the loader asks for libSDL3.so.0.
    set(CMAKE_PLATFORM_NO_VERSIONED_SONAME ON)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No code here uses C++ modules. SDL's build file lets newer CMake versions scan for them, and CMake 4.5 then compiles the
# build machine's own standard library modules for Android, which fails.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Bin/$<CONFIG>")

option(PRISMLAB_BUILD_APPS "Build Source/Editor and Source/CLI" ON)
option(PRISMLAB_BUILD_TESTS "Build tests" ON)

enable_testing()
include(Cmake/Sanitizers.cmake)  # before any target: the flags apply to every target created after it
include(Cmake/SourcePaths.cmake)  # likewise: Release programs hold repository-relative source paths
include(Cmake/Deps.cmake)

# Windows gives the main thread of a program 1 MiB of stack, Linux 8 MiB. The main thread compiles shaders too, when the job
# system runs a blocking job on its caller (a full queue, or inline mode), and DXC needs about 3.3 MiB for a material at
# material::MAX_SHADER_INSTRUCTIONS. So every program reserves what a job thread does (jobs::JOB_THREAD_STACK_BYTES).
# A reservation: no more memory is committed.
if(WIN32)
    set(PRISMLAB_MAIN_THREAD_STACK_BYTES 8388608)
    if(MINGW)
        set(stackOption "LINKER:--stack,${PRISMLAB_MAIN_THREAD_STACK_BYTES}")
    else()
        set(stackOption "LINKER:/STACK:${PRISMLAB_MAIN_THREAD_STACK_BYTES}")
    endif()
    add_link_options("$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,EXECUTABLE>:${stackOption}>")
endif()

# Engine build options. The engine modules (Source/Core ... Source/UI) are added by Source/CMakeLists.txt; the helpers they use
# (engine_target_warnings, engine_embed_manifest, engine_add_tests) come from Cmake/EngineUtil.cmake.
option(ENGINE_WARNINGS_AS_ERRORS "Treat warnings in engine targets as errors" ON)
set(ENGINE_BUILD_TESTS ${PRISMLAB_BUILD_TESTS} CACHE BOOL "" FORCE)  # engine tests run in this tree too, with every compiler; forced, so switch tests with PRISMLAB_BUILD_TESTS
set(ENGINE_BUILD_UI ${PRISMLAB_BUILD_APPS} CACHE BOOL "" FORCE)  # engine::ui needs the imgui target defined below
set(ENGINE_UI_TEST_FONT "${CMAKE_SOURCE_DIR}/ThirdParty/fonts/NotoSans-Regular.ttf" CACHE FILEPATH "" FORCE)  # the MSDF atlas tests load this font
# Profiler behind PROFILE_ZONE / PROFILE_FRAME / PROFILE_PLOT (Docs/Modules/Profile.md):
#   tracy   the Tracy client is compiled in and idle until profile::StartProfiler() (default);
#   native  no Tracy: zones and plots reach only the system tracer (ATrace, HiTrace, PIX) and the zone statistics.
#           OpenHarmony/HarmonyOS always builds this way when tracy is asked for (Source/Profile/CMakeLists.txt says why);
#   off     every profiler macro compiles to nothing and Tracy is not built (PROFILE_DISABLE).
set(ENGINE_PROFILER "tracy" CACHE STRING "Profiler behind the PROFILE_* macros: tracy, native or off")
set_property(CACHE ENGINE_PROFILER PROPERTY STRINGS tracy native off)
# Tracy (https://github.com/wolfpld/tracy): the folder that holds public/TracyClient.cpp.
set(ENGINE_TRACY_DIR "${CMAKE_SOURCE_DIR}/ThirdParty/tracy" CACHE PATH "Tracy folder (holds public/TracyClient.cpp)")
# The other vendored libraries (zstd, xxhash, FreeType, msdfgen, stb_truetype).
set(ENGINE_THIRDPARTY_DIR "${CMAKE_SOURCE_DIR}/ThirdParty" CACHE PATH "Folder holding zstd, xxhash, freetype, msdfgen and stb_truetype")
# The modules that use no exceptions, compiled again with exceptions off, so exception code in them fails the build
# (Tests/NoExceptionsCheck, added after their targets).
option(ENGINE_CHECK_NO_EXCEPTIONS "Compile the exception-free modules once more with exceptions disabled" ${PRISMLAB_BUILD_TESTS})
include(Cmake/EngineUtil.cmake)
include(Cmake/TracyClient.cmake)
engine_enable_resources()

# metagen (Tools/Metagen) is found by Source/Reflect/Cmake/MetagenTool.cmake and built with this compiler.
if(PRISMLAB_BUILD_TESTS)
    prismlab_dep_dir(doctest DOCTEST_DIR)  # tests written with doctest (engine::doctest)
    set(ENGINE_DOCTEST_DIR "${DOCTEST_DIR}" CACHE PATH "" FORCE)
    set(TOOLS_DOCTEST_DIR "${DOCTEST_DIR}" CACHE PATH "" FORCE)  # MetagenTests (Tools/Metagen)
endif()
prismlab_dep_dir(mimalloc MIMALLOC_DIR)  # general-purpose heap behind core::HeapAllocator (Source/Core)
set(ENGINE_MIMALLOC_DIR "${MIMALLOC_DIR}" CACHE PATH "" FORCE)

if(PRISMLAB_BUILD_APPS)
    prismlab_add_sdl()
    prismlab_add_imgui()
endif()

# Repository lints as tests: target layers and bypass rules (rules of Tools/CheckSource.py, CheckRepository.py and CheckBinaries.py).
# CMake runs CMAKE_TEST_LAUNCHER (the memory cap of Tools/Check.py) only for tests of a target, so tests of another program name it.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND NOT ANDROID)
    # <test name>:<script Tools/Check<...>.py>:<its rule>
    foreach(lint
            layers:Source:layers
            integration:Source:integration
            reflected_types:Source:reflected
            lint_caps:Repository:lint-caps
            notices:Repository:notices
            test_trailer:Repository:test-trailer
            include_caps:Source:includes
            natvis_coverage:Source:views
            allocation_budgets:Repository:allocations
            build_paths:Binaries:paths)
        string(REPLACE ":" ";" lintParts ${lint})
        list(GET lintParts 0 lintTestName)
        list(GET lintParts 1 lintScript)
        list(GET lintParts 2 lintRule)
        add_test(NAME prismlab_check_${lintTestName}
                 COMMAND ${CMAKE_TEST_LAUNCHER} "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/Tools/Check${lintScript}.py"
                         --rule ${lintRule} --selftest)
    endforeach()
endif()

add_subdirectory(Source)

# Precompiled headers for the targets with the most files: the standard headers nearly every file includes, Dear ImGui's header
# where the target draws UI, and SDL's header where the target talks to the window or the GPU.
# Every file still has to include what it uses. The Linux presets check that for the code Linux compiles: they set
# CMAKE_DISABLE_PRECOMPILE_HEADERS, which turns precompiled headers off.
foreach(pchTarget engine_ui prismlab_editor_lib)
    if(TARGET ${pchTarget})
        target_precompile_headers(${pchTarget} PRIVATE
            <algorithm> <cstdint> <string> <string_view> <vector> <imgui.h>)
    endif()
endforeach()

foreach(pchTarget PrismLabEditor prismlab_render_gpu PrismLabRender)
    if(TARGET ${pchTarget})
        target_precompile_headers(${pchTarget} PRIVATE
            <algorithm> <atomic> <cmath> <cstdint> <cstdio> <cstring> <memory> <mutex> <string> <string_view> <utility> <vector> <SDL3/SDL.h>)
    endif()
endforeach()

if(TARGET PrismLabEditor)
    target_precompile_headers(PrismLabEditor PRIVATE <imgui.h>)
endif()

# The shipped programs name no folder of the machine that built them. Release configurations only: a Debug build keeps full paths.
if(PRISMLAB_BUILD_TESTS AND Python3_Interpreter_FOUND AND TARGET PrismLabEditor AND NOT ANDROID)
    add_test(NAME prismlab_release_build_paths CONFIGURATIONS Release MinSizeRel
             COMMAND ${CMAKE_TEST_LAUNCHER} "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/Tools/CheckBinaries.py"
                     --rule paths --root "${CMAKE_SOURCE_DIR}" $<TARGET_FILE:PrismLabEditor> $<TARGET_FILE:PrismLabCLI>)
endif()

if(PRISMLAB_BUILD_TESTS)
    add_subdirectory(Tests)
    add_subdirectory(Docs/Style)  # compiles and runs the coding standard examples

    # The same for the test programs with the most files, and for the check that compiles the engine once more without exceptions.
    foreach(pchTarget PrismLabEditorDocumentTests PrismLabRenderTests)
        if(TARGET ${pchTarget})
            target_precompile_headers(${pchTarget} PRIVATE
                <algorithm> <cmath> <cstdint> <cstdio> <cstring> <filesystem> <memory> <string> <string_view> <vector> <doctest/doctest.h>)
        endif()
    endforeach()

    if(TARGET engine_no_exceptions_check)
        target_precompile_headers(engine_no_exceptions_check PRIVATE
            <algorithm> <atomic> <cmath> <cstdint> <cstdio> <cstring> <memory> <mutex> <string> <string_view> <utility> <vector>)
    endif()
endif()
