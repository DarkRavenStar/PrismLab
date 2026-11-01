# CMakeLists.txt
# PrismLab: node-graph material workbench. Consumes the engine (submodule engine/), SDL3 and Dear ImGui (docking) from thirdparty/ submodules.
cmake_minimum_required(VERSION 3.22)  # 3.22 so the Android SDK CMake (3.22.1) can build it
project(prismlab VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")

option(PRISMLAB_BUILD_APPS "Build source/editor and source/cli" ON)
option(PRISMLAB_BUILD_TESTS "Build tests" ON)
option(PRISMLAB_BUILD_DOCUMENTED "Also compile the commented copies in docs/annotated (written by codeformat annotate)" OFF)

enable_testing()
include(cmake/Deps.cmake)

# The engine comes first: it provides engine_target_warnings / engine_embed_manifest / engine_add_tests.
set(ENGINE_BUILD_TESTS ${PRISMLAB_BUILD_TESTS} CACHE BOOL "" FORCE)  # engine tests run in this tree too, with every compiler
set(ENGINE_BUILD_UI ${PRISMLAB_BUILD_APPS} CACHE BOOL "" FORCE)  # engine::ui needs the imgui target defined below
# First-party tools (metagen codegen) come from the programs submodule; engine/reflect builds metagen with this compiler.
if(DEFINED PRISMLAB_DEP_TOOLS_DIR AND NOT "${PRISMLAB_DEP_TOOLS_DIR}" STREQUAL "")
    set(PRISMLAB_TOOLS_DIR "${PRISMLAB_DEP_TOOLS_DIR}")
else()
    set(PRISMLAB_TOOLS_DIR "${CMAKE_SOURCE_DIR}/programs")
endif()
if(EXISTS "${PRISMLAB_TOOLS_DIR}/metagen/CMakeLists.txt")
    set(ENGINE_METAGEN_DIR "${PRISMLAB_TOOLS_DIR}/metagen" CACHE PATH "" FORCE)
endif()
if(PRISMLAB_BUILD_TESTS)
    prismlab_dep_dir(doctest DOCTEST_DIR)  # tests written with doctest (engine::doctest)
    set(ENGINE_DOCTEST_DIR "${DOCTEST_DIR}" CACHE PATH "" FORCE)
endif()
prismlab_dep_dir(engine ENGINE_DIR)
add_subdirectory("${ENGINE_DIR}" engine)

if(PRISMLAB_BUILD_APPS)
    prismlab_add_sdl()
    prismlab_add_imgui()
endif()

add_subdirectory(source)
if(PRISMLAB_BUILD_DOCUMENTED AND PRISMLAB_BUILD_APPS)
    add_subdirectory(docs/annotated)
endif()
if(PRISMLAB_BUILD_TESTS)
    add_subdirectory(tests)
    add_subdirectory(docs/style)  # compiles and runs the coding standard examples
endif()
