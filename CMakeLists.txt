# CMakeLists.txt
# PrismLab: node-graph material workbench. Consumes kit, SDL3 and Dear ImGui (docking) from third_party/ submodules.
cmake_minimum_required(VERSION 3.25)
project(prismlab VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")

option(PRISMLAB_BUILD_APPS "Build apps/editor and apps/cli" ON)
option(PRISMLAB_BUILD_TESTS "Build tests" ON)

enable_testing()
if(WIN32)
    enable_language(RC)
endif()
include(cmake/Deps.cmake)

# kit comes first: it provides kit_target_warnings / kit_embed_manifest / kit_add_tests.
set(KIT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
prismlab_dep_dir(kit KIT_DIR)
add_subdirectory("${KIT_DIR}" third_party/kit)

if(PRISMLAB_BUILD_APPS)
    prismlab_add_sdl()
    prismlab_add_imgui()
endif()

add_subdirectory(src)
if(PRISMLAB_BUILD_APPS)
    add_subdirectory(apps/editor)
    add_subdirectory(apps/cli)
endif()
if(PRISMLAB_BUILD_TESTS)
    add_subdirectory(tests)
endif()
