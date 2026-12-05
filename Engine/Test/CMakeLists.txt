# Engine/Test/CMakeLists.txt
# Target engine::quiet_crash_dialogs: test executables that link it end on an assert, abort() or crash with an error
# code instead of a dialog box waiting for a click (see QuietCrashDialogs.cpp). engine::doctest links it;
# a test executable with its own main() links it directly.
add_library(engine_quiet_crash_dialogs INTERFACE)
add_library(engine::quiet_crash_dialogs ALIAS engine_quiet_crash_dialogs)
target_sources(engine_quiet_crash_dialogs INTERFACE "${CMAKE_CURRENT_LIST_DIR}/QuietCrashDialogs.cpp")

# Target engine::doctest: doctest plus a main() (compiled once in engine_doctest_main). Needs ENGINE_DOCTEST_DIR.
# Every test executable links it through engine_add_tests(...).
if(ENGINE_DOCTEST_DIR AND EXISTS "${ENGINE_DOCTEST_DIR}/doctest/doctest.h")
    add_library(engine_doctest_main STATIC DoctestMain.cpp)
    target_include_directories(engine_doctest_main SYSTEM PUBLIC "${ENGINE_DOCTEST_DIR}")
    target_include_directories(engine_doctest_main PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")  # Test/TestSkip.h
    target_compile_features(engine_doctest_main PUBLIC cxx_std_20)
    add_library(engine_doctest INTERFACE)
    add_library(engine::doctest ALIAS engine_doctest)
    target_link_libraries(engine_doctest INTERFACE engine_doctest_main engine::core engine::quiet_crash_dialogs)
else()
    add_library(engine_doctest INTERFACE)
    add_library(engine::doctest ALIAS engine_doctest)
    target_link_libraries(engine_doctest INTERFACE engine::quiet_crash_dialogs)
    if(ENGINE_BUILD_TESTS)
        message(STATUS "engine::doctest: ENGINE_DOCTEST_DIR not set; tests that use doctest cannot be built")
    endif()
endif()
