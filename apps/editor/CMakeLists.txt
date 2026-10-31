# apps/editor/CMakeLists.txt
# prismlab_editor: SDL3 + ImGui host (executable name avoids setup/install/update/patch/upgrade).
add_executable(prismlab_editor main.cpp)
target_link_libraries(prismlab_editor PRIVATE prismlab::ui kit::profile imgui SDL3::SDL3-static)
kit_target_warnings(prismlab_editor)
kit_embed_manifest(prismlab_editor)
add_test(NAME prismlab_editor_smoke COMMAND prismlab_editor --smoke)
