# source/CMakeLists.txt
# prismlab_app: shared app code (version). Executables and the editor library live in source/editor and source/cli.
add_library(prismlab_app STATIC app/version.cpp)
add_library(prismlab::app ALIAS prismlab_app)
target_include_directories(prismlab_app PUBLIC .)
target_link_libraries(prismlab_app PUBLIC engine::core)
target_compile_definitions(prismlab_app PUBLIC PRISMLAB_VERSION_STRING="${PROJECT_VERSION}")
engine_target_warnings(prismlab_app)

# Material compiler: built for every preset, apps or not.
add_subdirectory(material)

# Renderer (R0/R1): host-free tables, culling and the entity store comparison for every preset; the SDL GPU part joins with the apps.
add_subdirectory(render)

# Editor scene on engine/entities (hierarchy, propagation, selection, extraction into the renderer's instance table).
add_subdirectory(scene)

if(PRISMLAB_BUILD_APPS)
    add_subdirectory(editor)
    if(NOT ANDROID)
        add_subdirectory(cli)
    endif()
endif()
