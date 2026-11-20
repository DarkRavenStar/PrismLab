# engine/reflect/CMakeLists.txt
# Target engine::reflect (runtime type registry + JSON), the metagen tool built for the host in the same tree, and
# metagen_target() (cmake/Metagen.cmake). Tests run every reflected type through both runtime variants.
add_library(engine_reflect STATIC Registry.cpp Json.cpp Binary.cpp CommandLine.cpp ProfileStats.cpp)
add_library(engine::reflect ALIAS engine_reflect)
target_include_directories(engine_reflect PUBLIC ..)
target_compile_features(engine_reflect PUBLIC cxx_std_20)
target_link_libraries(engine_reflect PUBLIC engine::core engine::profile)
engine_target_warnings(engine_reflect)

include(cmake/MetagenTool.cmake)  # the metagen tool: built here, or the host build a cross build passes in
include(cmake/Metagen.cmake)

option(ENGINE_REFLECT_BENCH "Build the reflection variant benchmark (200-struct fixture, both variants)" OFF)

if(ENGINE_BUILD_TESTS)
    foreach(variant table template)
        set(name engine_reflect_tests_${variant})
        engine_add_tests(${name} DOCTEST LABELS fuzz LIBS engine::reflect SOURCES tests/ReflectTests.cpp tests/ReflectBinaryTests.cpp)
        metagen_target(${name} HEADERS tests/ReflectTestTypes.h tests/ReflectBinaryTestTypes.h tests/ReflectCommentTagTypes.h tests/extra/ReflectTestTypes.h TABLES tests/ReflectTestNodes.meta VARIANT ${variant}
                       INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/tests")
        target_compile_definitions(${name} PRIVATE REFLECT_TEST_MODULE=${name} REFLECT_TEST_VARIANT="${variant}")
    endforeach()
    # A configure without a usable metagen stops with a message that says how to get one (tests/cmake/RequireMetagenTest.cmake).
    add_test(NAME engine_reflect_requires_metagen
             COMMAND "${CMAKE_COMMAND}" "-DREFLECT_CMAKE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/cmake" "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/requires_metagen"
                     "-DGENERATOR=${CMAKE_GENERATOR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cmake/RequireMetagenTest.cmake")
    set_tests_properties(engine_reflect_requires_metagen PROPERTIES TIMEOUT 120)
endif()

if(ENGINE_REFLECT_BENCH)
    add_subdirectory(bench)
endif()
