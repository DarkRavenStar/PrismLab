# engine/platform/CMakeLists.txt
# Target engine::platform: thread QoS and core placement, native trace markers, thermal state, bundled assets, virtual memory,
# file change notification and crash files.
# The back end is chosen by the compiler's predefined macros (_WIN32, __ANDROID__, __OHOS__, __linux__), not by CMake options.
set(ENGINE_PLATFORM_PIX_INCLUDE_DIR "" CACHE PATH "Folder holding pix3.h (WinPixEventRuntime); empty = no PIX markers on Windows")

add_library(engine_platform STATIC
    Assets.cpp
    CrashHandler.cpp
    FileRead.cpp
    FileWatcher.cpp
    FileWrite.cpp
    PlatformContext.cpp
    Thermal.cpp
    ThreadQos.cpp
    Trace.cpp
    VirtualMemory.cpp)
add_library(engine::platform ALIAS engine_platform)
target_include_directories(engine_platform PUBLIC ..)
target_compile_features(engine_platform PUBLIC cxx_std_20)
target_link_libraries(engine_platform PUBLIC engine::core)
engine_target_warnings(engine_platform)

if(ANDROID)
    # Lets the sources name NDK functions newer than the app's minimum API level; each call sits behind __builtin_available.
    target_compile_definitions(engine_platform PRIVATE __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__)
    target_link_libraries(engine_platform PRIVATE android)  # asset manager, thermal, trace, performance hint
elseif(OHOS)
    # OpenHarmony native libraries: QoS, HiTrace and the rawfile resource manager (names as in the SDK sysroot).
    target_link_libraries(engine_platform PRIVATE qos hitrace_ndk.z rawfile.z)
endif()

if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # ThreadQos.cpp uses Windows 10 calls (CPU sets, SetThreadInformation); the MinGW headers default to an older target.
    # Only GCC needs it: zig and clang already target Windows 10 and reject a second, differently spelled definition.
    target_compile_definitions(engine_platform PRIVATE _WIN32_WINNT=0x0A00)
endif()

if(WIN32 AND ENGINE_PLATFORM_PIX_INCLUDE_DIR AND EXISTS "${ENGINE_PLATFORM_PIX_INCLUDE_DIR}/pix3.h")
    target_include_directories(engine_platform SYSTEM PRIVATE "${ENGINE_PLATFORM_PIX_INCLUDE_DIR}")
    target_compile_definitions(engine_platform PUBLIC PLATFORM_USE_PIX=1)
    message(STATUS "engine::platform: PIX markers ON (${ENGINE_PLATFORM_PIX_INCLUDE_DIR})")
endif()

if(ENGINE_BUILD_TESTS)
    # The program CrashHandlerTests.cpp starts: it installs the handler and crashes on purpose.
    add_executable(engine_platform_crash_child tests/CrashChild.cpp)
    target_link_libraries(engine_platform_crash_child PRIVATE engine::platform)
    engine_target_warnings(engine_platform_crash_child)
    engine_embed_manifest(engine_platform_crash_child)

    engine_add_tests(engine_platform_tests DOCTEST LIBS engine::platform engine::jobs
                     SOURCES tests/PlatformTests.cpp tests/FileWatcherTests.cpp tests/FileWriteTests.cpp tests/FileReadTests.cpp tests/CrashHandlerTests.cpp)
    add_dependencies(engine_platform_tests engine_platform_crash_child)
    target_compile_definitions(engine_platform_tests PRIVATE ENGINE_CRASH_CHILD_PATH="$<TARGET_FILE:engine_platform_crash_child>")
endif()
