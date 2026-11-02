# engine/core/CMakeLists.txt
# Target engine::core (static library) and its tests.
add_library(engine_core STATIC src/log.cpp src/assert.cpp src/arena.cpp src/string_pool.cpp)
add_library(engine::core ALIAS engine_core)
target_include_directories(engine_core PUBLIC include)
target_compile_features(engine_core PUBLIC cxx_std_20)
engine_target_warnings(engine_core)
if(ANDROID)
    target_link_libraries(engine_core PUBLIC log)  # __android_log_write for the default log sink
endif()

if(ENGINE_BUILD_TESTS)
    engine_add_tests(engine_core_tests DOCTEST LIBS engine::core SOURCES
        tests/hash_tests.cpp tests/arena_tests.cpp tests/pool_tests.cpp tests/handle_pool_tests.cpp
        tests/list_span_tests.cpp tests/string_pool_tests.cpp tests/log_assert_tests.cpp)
endif()
