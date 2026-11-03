# engine/test/CMakeLists.txt
# Target engine::test: registry and runner; linking it also adds TestMain.cpp (the main function) to the executable.
add_library(engine_test STATIC src/TestFramework.cpp)
add_library(engine::test ALIAS engine_test)
target_include_directories(engine_test PUBLIC include)
target_compile_features(engine_test PUBLIC cxx_std_20)
target_link_libraries(engine_test PUBLIC engine::core)
target_sources(engine_test INTERFACE "${CMAKE_CURRENT_LIST_DIR}/src/TestMain.cpp")
engine_target_warnings(engine_test)

# Target engine::doctest: doctest plus a main() (compiled once in engine_doctest_main). Needs ENGINE_DOCTEST_DIR.
# Tests written for doctest link it through engine_add_tests(... DOCTEST ...); engine::test stays until every module is converted.
if(ENGINE_DOCTEST_DIR AND EXISTS "${ENGINE_DOCTEST_DIR}/doctest/doctest.h")
    add_library(engine_doctest_main STATIC src/DoctestMain.cpp)
    target_include_directories(engine_doctest_main SYSTEM PUBLIC "${ENGINE_DOCTEST_DIR}")
    target_compile_features(engine_doctest_main PUBLIC cxx_std_20)
    add_library(engine_doctest INTERFACE)
    add_library(engine::doctest ALIAS engine_doctest)
    target_link_libraries(engine_doctest INTERFACE engine_doctest_main engine::core)
else()
    add_library(engine_doctest INTERFACE)
    add_library(engine::doctest ALIAS engine_doctest)
    if(ENGINE_BUILD_TESTS)
        message(STATUS "engine::doctest: ENGINE_DOCTEST_DIR not set; tests that use doctest cannot be built")
    endif()
endif()
