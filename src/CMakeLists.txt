# src/CMakeLists.txt
# prismlab_core: version info. prismlab_ui: theme (needs only the imgui headers' style types, so it links imgui).
add_library(prismlab_core STATIC prismlab/version.cpp)
add_library(prismlab::core ALIAS prismlab_core)
target_include_directories(prismlab_core PUBLIC .)
target_link_libraries(prismlab_core PUBLIC kit::base)
target_compile_definitions(prismlab_core PUBLIC PRISMLAB_VERSION_STRING="${PROJECT_VERSION}")
kit_target_warnings(prismlab_core)

if(PRISMLAB_BUILD_APPS)
    add_library(prismlab_ui STATIC ui/theme.cpp)
    add_library(prismlab::ui ALIAS prismlab_ui)
    target_include_directories(prismlab_ui PUBLIC .)
    target_link_libraries(prismlab_ui PUBLIC prismlab::core imgui)
    kit_target_warnings(prismlab_ui)
endif()
