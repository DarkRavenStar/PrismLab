# Cmake/TracyClient.cmake
# engine_add_tracy_client(<target> <tracy folder>): a static library of the Tracy client (public/TracyClient.cpp, one
# unity file) with the settings Source/Profile/Profile.h relies on. Used by Source/Profile and by metagen's profiled
# benchmark build, so both clients behave the same.
#
# The settings, and why:
#   TRACY_ENABLE          the client is compiled in (without it every Tracy macro is empty).
#   TRACY_MANUAL_LIFETIME nothing starts at program load; profile::StartProfiler() starts the client. Test executables
#   TRACY_DELAYED_INIT    link it but never start it, so they open no socket and create no threads.
#   TRACY_ON_DEMAND       record only while a viewer or tracy-capture is connected; an editor left running with the
#                         profiler on does not fill memory with data nobody reads.
#   TRACY_ONLY_LOCALHOST  listen on 127.0.0.1 only (no firewall prompt, nothing reachable from the network).
#   TRACY_NO_BROADCAST    no UDP announcements on the local network; the viewer connects to 127.0.0.1 by address.
#   TRACY_NO_CRASH_HANDLER Source/Platform owns crash handling (CrashHandler.h, quiet dialogs in tests).
#   TRACY_NO_SYSTEM_TRACING, TRACY_NO_SAMPLING: no kernel event tracing and no call-stack sampling; both need
#                         administrator rights on Windows, and our executables run as the invoking user. Configure with
#                         -DENGINE_PROFILE_TRACY_SAMPLING=ON to leave both defines out: Tracy then samples call stacks of every
#                         thread (about 10 kHz, no instrumentation needed) and records context switches; on Windows start the
#                         program elevated (system tracing needs administrator rights).
option(ENGINE_PROFILE_TRACY_SAMPLING "Enable Tracy ETW/callstack sampling (requires elevated launch on Windows)" OFF)

function(engine_add_tracy_client target tracyDir)
    if(NOT EXISTS "${tracyDir}/public/TracyClient.cpp")
        message(FATAL_ERROR "Tracy client not found: ${tracyDir}/public/TracyClient.cpp (set ENGINE_PROFILER=off to build without a profiler)")
    endif()
    add_library(${target} STATIC "${tracyDir}/public/TracyClient.cpp")
    target_include_directories(${target} SYSTEM PUBLIC "${tracyDir}/public")
    target_compile_features(${target} PUBLIC cxx_std_17)
    target_compile_definitions(${target} PUBLIC
        TRACY_ENABLE
        TRACY_MANUAL_LIFETIME
        TRACY_DELAYED_INIT
        TRACY_ON_DEMAND
        TRACY_ONLY_LOCALHOST
        TRACY_NO_BROADCAST
        TRACY_NO_CRASH_HANDLER)
    if(NOT ENGINE_PROFILE_TRACY_SAMPLING)
        target_compile_definitions(${target} PUBLIC TRACY_NO_SYSTEM_TRACING TRACY_NO_SAMPLING)
    endif()
    if(WIN32)
        # MSVC finds these through #pragma comment(lib) in Tracy's sources; MinGW (zig) ignores those pragmas, so they
        # are named here too (secur32 for GetUserNameExA, as in Tracy's own CMakeLists.txt).
        target_link_libraries(${target} PUBLIC ws2_32 dbghelp secur32 advapi32 user32)
    else()
        find_package(Threads REQUIRED)
        target_link_libraries(${target} PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
    endif()
    if(ANDROID)
        target_link_libraries(${target} PUBLIC log)
    endif()
endfunction()
