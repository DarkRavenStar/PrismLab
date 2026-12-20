# Source/Profile/CMakeLists.txt
# Target engine::profile: zones, frame marks and plots (Tracy, ENGINE_PROFILER=tracy by default) and the in-process zone
# statistics that tests and benchmarks read back. ENGINE_PROFILER=off compiles the macros to nothing.
add_library(engine_profile STATIC Profile.cpp)
add_library(engine::profile ALIAS engine_profile)
target_include_directories(engine_profile PUBLIC ..)
target_compile_features(engine_profile PUBLIC cxx_std_20)
target_link_libraries(engine_profile PUBLIC engine::trace)
target_link_libraries(engine_profile PRIVATE engine::platform)  # WriteZoneSummary writes through platform::WriteFileAtomically
engine_target_warnings(engine_profile)

# Tracy 0.14.1 does not compile against HarmonyOS's C library (musl has no pthread_setcancelstate or
# program_invocation_name), so there "tracy" means "native". Decided here, not as a cache default, so a build folder
# configured earlier keeps working.
set(ENGINE_PROFILER_EFFECTIVE "${ENGINE_PROFILER}")
if(OHOS AND ENGINE_PROFILER STREQUAL "tracy")
    set(ENGINE_PROFILER_EFFECTIVE "native")
endif()

if(ENGINE_PROFILER_EFFECTIVE STREQUAL "tracy")
    engine_add_tracy_client(engine_tracy_client "${ENGINE_TRACY_DIR}")
    target_link_libraries(engine_profile PUBLIC engine_tracy_client)
    target_compile_definitions(engine_profile PUBLIC PROFILE_TRACY=1)
    message(STATUS "engine::profile: Tracy (${ENGINE_TRACY_DIR})")
elseif(ENGINE_PROFILER_EFFECTIVE STREQUAL "native")
    message(STATUS "engine::profile: native (system tracer and zone statistics, no Tracy)")
elseif(ENGINE_PROFILER_EFFECTIVE STREQUAL "off")
    target_compile_definitions(engine_profile PUBLIC PROFILE_DISABLE=1)
    message(STATUS "engine::profile: off (PROFILE_* macros compile to nothing)")
else()
    message(FATAL_ERROR "ENGINE_PROFILER must be tracy, native or off, not '${ENGINE_PROFILER}'")
endif()

if(ENGINE_BUILD_TESTS)
    engine_add_tests(engine_profile_tests LABELS stress LIBS engine::profile engine::platform SOURCES Tests/ProfileTests.cpp)
endif()
