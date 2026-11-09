# engine/reflect/CMakeLists.txt
# Target engine::reflect (runtime type registry + JSON), the metagen tool built for the host in the same tree, and
# metagen_target() (cmake/Metagen.cmake). Tests run every reflected type through both runtime variants.
add_library(engine_reflect STATIC src/Registry.cpp src/Json.cpp src/Binary.cpp src/CommandLine.cpp src/ProfileStats.cpp)
add_library(engine::reflect ALIAS engine_reflect)
target_include_directories(engine_reflect PUBLIC include)
target_compile_features(engine_reflect PUBLIC cxx_std_20)
target_link_libraries(engine_reflect PUBLIC engine::core engine::profile)
engine_target_warnings(engine_reflect)

# metagen source: tools/metagen in the repository root (engine/ and tools/ are siblings).
set(ENGINE_METAGEN_DIR "" CACHE PATH "tools/metagen source folder; empty = tools/metagen of this repository")
set(metagenDir "${ENGINE_METAGEN_DIR}")
if(NOT metagenDir)
    foreach(candidate "${engine_SOURCE_DIR}/../tools/metagen" "${CMAKE_SOURCE_DIR}/tools/metagen")
        if(EXISTS "${candidate}/CMakeLists.txt")
            get_filename_component(metagenDir "${candidate}" ABSOLUTE)
            break()
        endif()
    endforeach()
endif()
set(METAGEN_EXECUTABLE "" CACHE FILEPATH "Prebuilt host metagen; required when cross-compiling to another OS (Android)")
if(NOT TARGET metagen AND METAGEN_EXECUTABLE)
    add_executable(metagen IMPORTED GLOBAL)
    set_property(TARGET metagen PROPERTY IMPORTED_LOCATION "${METAGEN_EXECUTABLE}")
elseif(NOT TARGET metagen AND CMAKE_CROSSCOMPILING AND NOT CMAKE_SYSTEM_NAME STREQUAL CMAKE_HOST_SYSTEM_NAME)
    # A metagen built for the target could not run here; build tools/metagen for the host and pass METAGEN_EXECUTABLE.
    message(STATUS "engine/reflect: cross-compiling to ${CMAKE_SYSTEM_NAME} without METAGEN_EXECUTABLE; reflection codegen and its tests are off")
elseif(NOT TARGET metagen)
    if(metagenDir AND EXISTS "${metagenDir}/CMakeLists.txt")
        set(METAGEN_BUILD_TESTS ${ENGINE_BUILD_TESTS} CACHE BOOL "" FORCE)
        set(METAGEN_WARNINGS_AS_ERRORS ${ENGINE_WARNINGS_AS_ERRORS} CACHE BOOL "" FORCE)
        add_subdirectory("${metagenDir}" "${CMAKE_BINARY_DIR}/tools/metagen")
    else()
        message(STATUS "engine/reflect: tools/metagen not found (set ENGINE_METAGEN_DIR); reflection codegen and its tests are off")
    endif()
endif()
include(cmake/Metagen.cmake)

option(ENGINE_REFLECT_BENCH "Build the reflection variant benchmark (200-struct fixture, both variants)" OFF)

if(ENGINE_BUILD_TESTS AND TARGET metagen)
    foreach(variant table template)
        set(name engine_reflect_tests_${variant})
        engine_add_tests(${name} DOCTEST LIBS engine::reflect SOURCES tests/ReflectTests.cpp tests/ReflectBinaryTests.cpp)
        metagen_target(${name} HEADERS tests/ReflectTestTypes.h tests/ReflectBinaryTestTypes.h tests/ReflectCommentTagTypes.h tests/extra/ReflectTestTypes.h TABLES tests/ReflectTestNodes.meta VARIANT ${variant}
                       INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        target_compile_definitions(${name} PRIVATE REFLECT_TEST_MODULE=${name} REFLECT_TEST_VARIANT="${variant}")
    endforeach()
endif()

if(ENGINE_REFLECT_BENCH AND TARGET metagen)
    add_subdirectory(bench)
endif()
