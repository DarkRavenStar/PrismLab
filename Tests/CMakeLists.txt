# Tests/CMakeLists.txt
# PrismLabTests: unit tests on doctest (engine::doctest). The theme test needs the imgui target, so it is only built with the apps.
set(PRISMLAB_TEST_SOURCES VersionTests.cpp)
set(PRISMLAB_TEST_LIBS prismlab::app)
if(PRISMLAB_BUILD_APPS)
    list(APPEND PRISMLAB_TEST_SOURCES ThemeTests.cpp EditorTests.cpp TouchGestureTests.cpp)
    list(APPEND PRISMLAB_TEST_LIBS prismlab::editor)
endif()
engine_add_tests(PrismLabTests TEST prismlab_tests SOURCES ${PRISMLAB_TEST_SOURCES} LIBS ${PRISMLAB_TEST_LIBS})

# Compiles the exception-free engine modules once more with exceptions off. It reads their targets, so it comes after them.
if(ENGINE_CHECK_NO_EXCEPTIONS)
    add_subdirectory(NoExceptionsCheck)
endif()
