# Source/App/CMakeLists.txt
# prismlab_app: shared app code (version) and EngineContext, the services the application hands down (a header only).
add_library(prismlab_app STATIC Version.cpp)
add_library(prismlab::app ALIAS prismlab_app)
target_include_directories(prismlab_app PUBLIC ..)
target_link_libraries(prismlab_app PUBLIC engine::core)
target_compile_definitions(prismlab_app PUBLIC PRISMLAB_VERSION_STRING="${PROJECT_VERSION}")
engine_target_warnings(prismlab_app)

if(ENGINE_BUILD_TESTS)
    engine_add_tests(PrismLabAppTests TEST prismlab_app_tests LIBS prismlab::app engine::jobs engine::reflect engine::core SOURCES Tests/EngineContextTests.cpp)
endif()
