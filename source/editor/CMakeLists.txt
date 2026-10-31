# source/editor/CMakeLists.txt
# prismlab_editor_lib: editor code testable without a window (theme). prismlab_editor: the SDL3 + ImGui host executable
# (name avoids setup/install/update/patch/upgrade).
add_library(prismlab_editor_lib STATIC theme.cpp)
add_library(prismlab::editor ALIAS prismlab_editor_lib)
target_include_directories(prismlab_editor_lib PUBLIC ..)
target_link_libraries(prismlab_editor_lib PUBLIC prismlab::app imgui)
engine_target_warnings(prismlab_editor_lib)

if(ANDROID)
    # The SDL Java host loads libmain.so and calls SDL_main (main() with SDL_main.h).
    add_library(prismlab_editor SHARED main.cpp)
    set_target_properties(prismlab_editor PROPERTIES OUTPUT_NAME main)
else()
    add_executable(prismlab_editor main.cpp)
endif()
target_link_libraries(prismlab_editor PRIVATE prismlab::editor engine::profile imgui ${PRISMLAB_SDL_TARGET})
engine_target_warnings(prismlab_editor)
if(NOT ANDROID)
    engine_embed_manifest(prismlab_editor)
    add_test(NAME prismlab_editor_smoke COMMAND prismlab_editor --smoke)
endif()
