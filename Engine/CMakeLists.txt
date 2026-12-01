# Engine/CMakeLists.txt
# Root of the engine libraries: engine::core, engine::doctest (tests), engine::platform, engine::profile, engine::jobs, engine::compress, engine::reflect, engine::undo, engine::graph, engine::ui, engine::entities. Use alone or as a submodule (add_subdirectory).
cmake_minimum_required(VERSION 3.22)
project(engine VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(PROJECT_IS_TOP_LEVEL)
    set(ENGINE_BUILD_TESTS_DEFAULT ON)
    enable_testing()
else()
    set(ENGINE_BUILD_TESTS_DEFAULT OFF)
endif()
option(ENGINE_BUILD_TESTS "Build the engine test executables" ${ENGINE_BUILD_TESTS_DEFAULT})
option(ENGINE_WARNINGS_AS_ERRORS "Treat warnings in engine targets as errors" ON)
option(ENGINE_BUILD_UI "Build engine::ui (the consumer must provide a Dear ImGui target named imgui)" OFF)
# Standalone builds (IDE compile database): folder with Dear ImGui sources; a core-only `imgui` target is made from it
# when ENGINE_BUILD_UI is ON and the consumer has not defined one.
set(ENGINE_IMGUI_DIR "" CACHE PATH "Dear ImGui source folder for a standalone engine::ui build; empty = consumer provides target imgui")
# doctest (https://github.com/doctest/doctest): the folder that holds doctest/doctest.h (the repository root).
set(ENGINE_DOCTEST_DIR "" CACHE PATH "doctest repository folder (holds doctest/doctest.h); needed by tests written with doctest")
# mimalloc (https://github.com/microsoft/mimalloc): the repository folder (include/mimalloc.h, src/static.c).
# Empty = core::HeapAllocator uses the C runtime heap.
set(ENGINE_MIMALLOC_DIR "" CACHE PATH "mimalloc repository folder; empty keeps core::HeapAllocator on the C runtime heap")
# Profiler behind PROFILE_ZONE / PROFILE_FRAME / PROFILE_PLOT (Engine/Profile/README.md):
#   tracy   the Tracy client is compiled in and idle until profile::StartProfiler() (default);
#   native  no Tracy: zones and plots reach only the system tracer (ATrace, HiTrace, PIX) and the zone statistics.
#           HarmonyOS always builds this way when tracy is asked for (Profile/CMakeLists.txt says why);
#   off     every profiler macro compiles to nothing and Tracy is not built (PROFILE_DISABLE).
set(ENGINE_PROFILER "tracy" CACHE STRING "Profiler behind the PROFILE_* macros: tracy, native or off")
set_property(CACHE ENGINE_PROFILER PROPERTY STRINGS tracy native off)
# Tracy (https://github.com/wolfpld/tracy): the folder that holds public/TracyClient.cpp, vendored beside the engine.
set(ENGINE_TRACY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/tracy" CACHE PATH "Tracy folder (holds public/TracyClient.cpp)")

include(Cmake/EngineUtil.cmake)
include(Cmake/TracyClient.cmake)
engine_enable_resources()

add_subdirectory(Core)
add_subdirectory(Test)
add_subdirectory(Platform)
add_subdirectory(Profile)
add_subdirectory(Jobs)
# engine::core and engine::jobs compiled again with exceptions off, so exception code in them fails the build.
option(ENGINE_CHECK_NO_EXCEPTIONS "Compile core and jobs once more with exceptions disabled" ${ENGINE_BUILD_TESTS})
if(ENGINE_CHECK_NO_EXCEPTIONS)
    add_subdirectory(NoExceptionsCheck)
endif()
add_subdirectory(Compress)
add_subdirectory(Graph)
add_subdirectory(Entities)
add_subdirectory(Reflect)
if(ENGINE_BUILD_TESTS AND ENGINE_ENTITIES_SYSTEMS)
    add_subdirectory(Entities/Tests/Generated)  # needs metagen_target() from Engine/Reflect, so it comes after it
endif()
add_subdirectory(Undo)
if(ENGINE_BUILD_UI)
    if(NOT TARGET imgui AND ENGINE_IMGUI_DIR)
        add_library(imgui STATIC "${ENGINE_IMGUI_DIR}/imgui.cpp" "${ENGINE_IMGUI_DIR}/imgui_draw.cpp"
            "${ENGINE_IMGUI_DIR}/imgui_tables.cpp" "${ENGINE_IMGUI_DIR}/imgui_widgets.cpp")
        target_include_directories(imgui SYSTEM PUBLIC "${ENGINE_IMGUI_DIR}")
        target_compile_features(imgui PUBLIC cxx_std_17)
    endif()
endif()
add_subdirectory(Ui)  # engine::ui_text always; engine::ui only with ENGINE_BUILD_UI
