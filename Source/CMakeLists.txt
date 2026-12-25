# Source/CMakeLists.txt
# Engine modules first (the application modules below link them), then prismlab_app: shared app code (version).
# Executables and the editor library live in Source/Editor and Source/CLI.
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

add_subdirectory(App)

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
        add_subdirectory(CLI)
    endif()
endif()

# libFuzzer targets for the loaders of user files (preset linux-clang-fuzz).
option(PRISMLAB_BUILD_FUZZERS "Build the libFuzzer targets of Source/Fuzz (clang only)" OFF)

# the editor's loaders need the editor library; the test of Source/Fuzz/Tests runs in every build that has both
if(PRISMLAB_BUILD_FUZZERS OR (PRISMLAB_BUILD_TESTS AND TARGET prismlab_editor_lib))
    add_subdirectory(Fuzz)
endif()
