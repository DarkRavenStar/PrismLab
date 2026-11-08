# engine/CMakeLists.txt
# Root of the engine libraries: engine::core, engine::test, engine::platform, engine::profile, engine::compress, engine::entities. Use alone or as a submodule (add_subdirectory).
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
# Tracy client source folder: the folder that holds TracyClient.cpp. Empty = Tracy OFF.
set(ENGINE_TRACY_SOURCE_DIR "" CACHE PATH "Folder holding TracyClient.cpp (Tracy 0.14.1 src); empty keeps Tracy off")

include(cmake/EngineUtil.cmake)
engine_enable_resources()

add_subdirectory(core)
add_subdirectory(test)
add_subdirectory(platform)
add_subdirectory(profile)
add_subdirectory(jobs)
add_subdirectory(compress)
add_subdirectory(graph)
add_subdirectory(entities)
add_subdirectory(reflect)
if(ENGINE_BUILD_UI)
    if(NOT TARGET imgui AND ENGINE_IMGUI_DIR)
        add_library(imgui STATIC "${ENGINE_IMGUI_DIR}/imgui.cpp" "${ENGINE_IMGUI_DIR}/imgui_draw.cpp"
            "${ENGINE_IMGUI_DIR}/imgui_tables.cpp" "${ENGINE_IMGUI_DIR}/imgui_widgets.cpp")
        target_include_directories(imgui SYSTEM PUBLIC "${ENGINE_IMGUI_DIR}")
        target_compile_features(imgui PUBLIC cxx_std_17)
    endif()
endif()
add_subdirectory(ui)  # engine::ui_text always; engine::ui only with ENGINE_BUILD_UI
