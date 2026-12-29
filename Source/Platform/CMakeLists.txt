# Source/Platform/CMakeLists.txt
# Target engine::platform: thread QoS and core placement, native trace markers, thermal state, frame limiter, bundled assets, file reading
# and writing and crash files. Target engine::platform_study: file change notification, address space and mapped files.
# The back end is chosen by the compiler's predefined macros (_WIN32, __ANDROID__, __OHOS__, __linux__), not by CMake options.
set(ENGINE_PLATFORM_PIX_INCLUDE_DIR "" CACHE PATH "Folder holding pix3.h (WinPixEventRuntime); empty = no PIX markers on Windows")

add_library(engine_trace STATIC Trace.cpp)
add_library(engine::trace ALIAS engine_trace)
target_include_directories(engine_trace PUBLIC ..)
target_compile_features(engine_trace PUBLIC cxx_std_20)
engine_target_warnings(engine_trace)

add_library(engine_platform STATIC
    Assets.cpp
    ConsoleWindow.cpp
    ContentURI.cpp
    CrashHandler.cpp
    FileLock.cpp
    FilePath.cpp
    FileRead.cpp
    FileStamp.cpp
    FileWrite.cpp
    FrameLimiter.cpp
    IdleRedraw.cpp
    PlatformContext.cpp
    ProcessArguments.cpp
    ProcessNumber.cpp
    Thermal.cpp
    ThreadQos.cpp)
add_library(engine::platform ALIAS engine_platform)
target_include_directories(engine_platform PUBLIC ..)
target_compile_features(engine_platform PUBLIC cxx_std_20)
target_link_libraries(engine_platform PUBLIC engine::core engine::trace)
engine_target_warnings(engine_platform)

# Working code that only tests exercise (Docs/Modules/Platform.md, "Used by"): engine::platform does not contain it.
add_library(engine_platform_study STATIC FileWatcher.cpp VirtualMemory.cpp)
add_library(engine::platform_study ALIAS engine_platform_study)
target_link_libraries(engine_platform_study PUBLIC engine::platform)
engine_target_warnings(engine_platform_study)

if(ANDROID)
    # Lets the sources name NDK functions newer than the app's minimum API level; each call sits behind __builtin_available.
    target_compile_definitions(engine_platform PRIVATE __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__)
    target_compile_definitions(engine_trace PRIVATE __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__)
    target_link_libraries(engine_trace PUBLIC android)
    target_link_libraries(engine_platform PRIVATE android)  # thermal and performance hint
elseif(OHOS)
    # OpenHarmony/HarmonyOS native libraries for QoS and HiTrace (names as in the SDK sysroot).
    target_link_libraries(engine_platform PRIVATE qos)
    target_link_libraries(engine_trace PUBLIC hitrace_ndk.z)
endif()

if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # ThreadQos.cpp uses Windows 10 calls (CPU sets, SetThreadInformation); the MinGW headers default to an older target.
    # Only GCC needs it: zig and clang already target Windows 10 and reject a second, differently spelled definition.
    target_compile_definitions(engine_platform PRIVATE _WIN32_WINNT=0x0A00)
    target_compile_definitions(engine_platform_study PRIVATE _WIN32_WINNT=0x0A00)
endif()

if(WIN32 AND ENGINE_PLATFORM_PIX_INCLUDE_DIR AND EXISTS "${ENGINE_PLATFORM_PIX_INCLUDE_DIR}/pix3.h")
    target_include_directories(engine_trace SYSTEM PRIVATE "${ENGINE_PLATFORM_PIX_INCLUDE_DIR}")
    target_compile_definitions(engine_trace PUBLIC PLATFORM_USE_PIX=1)
    message(STATUS "engine::platform: PIX markers ON (${ENGINE_PLATFORM_PIX_INCLUDE_DIR})")
endif()

if(ENGINE_BUILD_TESTS)
    # The program CrashHandlerTests.cpp starts: it installs the handler and crashes on purpose.
    add_executable(EnginePlatformCrashChild Tests/CrashChild.cpp)
    target_link_libraries(EnginePlatformCrashChild PRIVATE engine::platform)
    engine_target_warnings(EnginePlatformCrashChild)
    engine_embed_manifest(EnginePlatformCrashChild)

    engine_add_tests(EnginePlatformTests TEST engine_platform_tests LIBS engine::platform engine::platform_study engine::jobs
                     SOURCES Tests/PlatformTests.cpp Tests/FileWatcherTests.cpp Tests/FileWriteTests.cpp Tests/FileReadTests.cpp Tests/ConsoleWindowTests.cpp Tests/CrashHandlerTests.cpp Tests/FrameLimiterTests.cpp Tests/IdleRedrawTests.cpp)
    set_tests_properties(engine_platform_tests PROPERTIES SKIP_RETURN_CODE 77)
    add_dependencies(EnginePlatformTests EnginePlatformCrashChild)
    target_compile_definitions(EnginePlatformTests PRIVATE ENGINE_CRASH_CHILD_PATH="$<TARGET_FILE:EnginePlatformCrashChild>")
    if(WIN32)
        # The program ConsoleWindowTests.cpp starts with a console of its own.
        add_executable(EnginePlatformConsoleChild Tests/ConsoleChild.cpp)
        target_link_libraries(EnginePlatformConsoleChild PRIVATE engine::platform)
        engine_target_warnings(EnginePlatformConsoleChild)
        engine_embed_manifest(EnginePlatformConsoleChild)
        add_dependencies(EnginePlatformTests EnginePlatformConsoleChild)
        target_compile_definitions(EnginePlatformTests PRIVATE ENGINE_CONSOLE_CHILD_PATH="$<TARGET_FILE:EnginePlatformConsoleChild>")
    endif()
endif()
