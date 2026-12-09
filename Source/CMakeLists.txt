# Source/CMakeLists.txt
# Engine modules first (the application modules below link them), then prismlab_app: shared app code (version).
# Executables and the editor library live in Source/Editor and Source/Cli.
add_subdirectory(Core)
add_subdirectory(Test)
add_subdirectory(Platform)
add_subdirectory(Profile)
add_subdirectory(Jobs)
add_subdirectory(Compression)
add_subdirectory(Graph)
add_subdirectory(Reflect)
add_subdirectory(Undo)
add_subdirectory(UI)  # engine::ui_text always; engine::ui only with ENGINE_BUILD_UI (needs the imgui target defined by the root)

add_library(prismlab_app STATIC App/Version.cpp)
add_library(prismlab::app ALIAS prismlab_app)
target_include_directories(prismlab_app PUBLIC .)
target_link_libraries(prismlab_app PUBLIC engine::core)
target_compile_definitions(prismlab_app PUBLIC PRISMLAB_VERSION_STRING="${PROJECT_VERSION}")
engine_target_warnings(prismlab_app)

# Material compiler: built for every preset, apps or not.
add_subdirectory(Material)

# Renderer: host-free tables and culling for every preset; the SDL GPU part joins with the apps.
add_subdirectory(Render)

# Editor scene: node tables, transform propagation job, history, JSON through reflection.
add_subdirectory(Scene)

if(PRISMLAB_BUILD_APPS)
    if(NOT PRISMLAB_ANDROID_RENDER_APP)
        add_subdirectory(Editor)
    endif()
    if(NOT ANDROID)
        add_subdirectory(Cli)
    endif()
endif()
