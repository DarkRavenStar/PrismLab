# tests/CMakeLists.txt
# prismlab_tests: unit tests on engine::test. The theme test needs the imgui target, so it is only built with the apps.
set(PRISMLAB_TEST_SOURCES core_tests.cpp)
set(PRISMLAB_TEST_LIBS prismlab::app)
if(PRISMLAB_BUILD_APPS)
    list(APPEND PRISMLAB_TEST_SOURCES theme_tests.cpp editor_tests.cpp touch_tests.cpp)
    list(APPEND PRISMLAB_TEST_LIBS prismlab::editor)
endif()
engine_add_tests(prismlab_tests SOURCES ${PRISMLAB_TEST_SOURCES} LIBS ${PRISMLAB_TEST_LIBS})
