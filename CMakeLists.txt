# CMakeLists.txt
# PrismLab: node-graph material workbench. Builds the engine (Engine/), SDL3 and Dear ImGui (docking, from the thirdparty/ submodules).
cmake_minimum_required(VERSION 3.22)  # 3.22 so the Android SDK CMake (3.22.1) can build it
project(prismlab VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")

option(PRISMLAB_BUILD_APPS "Build Source/Editor and Source/Cli" ON)
option(PRISMLAB_BUILD_TESTS "Build tests" ON)
# The editor scene has two backends for its per-frame work (Source/Scene/README.md): DOD tables and an Engine/Entities mirror.
# PRISMLAB_WITH_ENTITIES OFF leaves engine::entities out of the app (every scene runs DOD); PRISMLAB_SCENE_BACKEND is the default of a
# new scene, and the editor's --scene-backend=dod|entities overrides it at run time.
option(PRISMLAB_WITH_ENTITIES "Build the entity store scene backend (links engine::entities)" ON)
set(PRISMLAB_SCENE_BACKEND "dod" CACHE STRING "Default scene backend: dod or entities")
set_property(CACHE PRISMLAB_SCENE_BACKEND PROPERTY STRINGS dod entities)
if(NOT PRISMLAB_SCENE_BACKEND MATCHES "^(dod|entities)$")
    message(FATAL_ERROR "PRISMLAB_SCENE_BACKEND must be dod or entities, not '${PRISMLAB_SCENE_BACKEND}'")
endif()

enable_testing()
include(cmake/Sanitizers.cmake)  # before any target: the flags apply to every target created after it
include(cmake/Deps.cmake)

# The engine comes first: it provides engine_target_warnings / engine_embed_manifest / engine_add_tests.
set(ENGINE_BUILD_TESTS ${PRISMLAB_BUILD_TESTS} CACHE BOOL "" FORCE)  # engine tests run in this tree too, with every compiler
set(ENGINE_BUILD_UI ${PRISMLAB_BUILD_APPS} CACHE BOOL "" FORCE)  # engine::ui needs the imgui target defined below
set(ENGINE_UI_TEST_FONT "${CMAKE_SOURCE_DIR}/thirdparty/fonts/NotoSans-Regular.ttf" CACHE FILEPATH "" FORCE)  # the MSDF atlas tests load this font
# First-party tools (metagen codegen) live in tools/; Engine/Reflect builds metagen with this compiler.
set(PRISMLAB_TOOLS_DIR "${CMAKE_SOURCE_DIR}/tools")
if(EXISTS "${PRISMLAB_TOOLS_DIR}/metagen/CMakeLists.txt")
    set(ENGINE_METAGEN_DIR "${PRISMLAB_TOOLS_DIR}/metagen" CACHE PATH "" FORCE)
endif()
if(PRISMLAB_BUILD_TESTS)
    prismlab_dep_dir(doctest DOCTEST_DIR)  # tests written with doctest (engine::doctest)
    set(ENGINE_DOCTEST_DIR "${DOCTEST_DIR}" CACHE PATH "" FORCE)
    set(TOOLS_DOCTEST_DIR "${DOCTEST_DIR}" CACHE PATH "" FORCE)  # metagen_tests (tools/metagen)
endif()
prismlab_dep_dir(mimalloc MIMALLOC_DIR)  # general-purpose heap behind core::HeapAllocator (Engine/Core)
set(ENGINE_MIMALLOC_DIR "${MIMALLOC_DIR}" CACHE PATH "" FORCE)
prismlab_dep_dir(engine ENGINE_DIR)
add_subdirectory("${ENGINE_DIR}" engine)

if(PRISMLAB_BUILD_APPS)
    prismlab_add_sdl()
    prismlab_add_imgui()
endif()

# Repository lints as tests: target layers and bypass rules (tools/check_layers.py, tools/check_integration.py).
# CMake runs CMAKE_TEST_LAUNCHER (the memory cap of tools/check.py) only for tests of a target, so tests of another program name it.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND NOT ANDROID)
    foreach(lint check_layers check_integration check_reflected_types)
        add_test(NAME prismlab_${lint}
                 COMMAND ${CMAKE_TEST_LAUNCHER} "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/tools/${lint}.py" --selftest)
    endforeach()
endif()

add_subdirectory(Source)

# The entity store creation lint (Engine/Entities/README.md, "Creating components"): the types marked in the scene's component headers
# are created only as designated values handed to a creation call; a finding fails the build with file:line. The scene's
# facade functions that take a new component value count as creation calls.
file(GLOB_RECURSE prismlabComponentLintFiles CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/Source/*.h" "${CMAKE_SOURCE_DIR}/Source/*.cpp")
metagen_component_lint(
    prismlab_component_lint
    MARKED Source/Scene/Entity/EntityComponents.h Source/Scene/Transform.h
    CREATION_CALLS CreateLight CreateCamera CreateProbe
    FILES ${prismlabComponentLintFiles}
)
if(PRISMLAB_BUILD_TESTS)
    add_subdirectory(tests)
    add_subdirectory(docs/style)  # compiles and runs the coding standard examples
endif()
