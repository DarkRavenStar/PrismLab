# source/editor/CMakeLists.txt
# prismlab_editor_lib: editor code testable without a window (theme, catalogue, mock document, scenes, workspace). prismlab_editor: the SDL3 + ImGui host executable
# (name avoids setup/install/update/patch/upgrade).
add_library(prismlab_editor_lib STATIC theme.cpp catalogue.cpp document_mock.cpp graph_document.cpp scenes.cpp inspector_reflect.cpp material_document.cpp frame_graph_panel.cpp stress_panel.cpp stress_gpu.cpp model_viewer_panel.cpp model_viewer_gpu.cpp workspace.cpp touch.cpp)
add_library(prismlab::editor ALIAS prismlab_editor_lib)
target_include_directories(prismlab_editor_lib PUBLIC ..)
target_link_libraries(prismlab_editor_lib PUBLIC prismlab::app engine::ui engine::graph engine::reflect prismlab::material prismlab::render_core imgui)
engine_target_warnings(prismlab_editor_lib)
if(TARGET metagen)
    # The inspector is generated from the reflected NodeSettings type; without a host metagen (Android cross build) the
    # hand-written panel is used.
    metagen_target(prismlab_editor_lib HEADERS node_settings.h INCLUDE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
    target_compile_definitions(prismlab_editor_lib PUBLIC PRISMLAB_HAS_REFLECT)
endif()

if(ANDROID)
    # The SDL Java host loads libmain.so and calls SDL_main (main() with SDL_main.h).
    add_library(prismlab_editor SHARED main.cpp capture.cpp selftest.cpp)
    set_target_properties(prismlab_editor PROPERTIES OUTPUT_NAME main)
else()
    add_executable(prismlab_editor main.cpp capture.cpp selftest.cpp)
endif()
target_link_libraries(prismlab_editor PRIVATE prismlab::editor prismlab::render_gpu engine::profile imgui ${PRISMLAB_SDL_TARGET})
engine_target_warnings(prismlab_editor)
if(NOT ANDROID)
    # Bundled fonts (thirdparty/fonts, SIL OFL) next to the executable: the editor reads <exe folder>/fonts/.
    add_custom_command(TARGET prismlab_editor POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/thirdparty/fonts" "$<TARGET_FILE_DIR:prismlab_editor>/fonts")
    engine_embed_manifest(prismlab_editor)
    add_test(NAME prismlab_editor_smoke COMMAND prismlab_editor --smoke)
    # One headless smoke run per demo scene; the screenshot test also proves the PNG path works.
    add_test(NAME prismlab_editor_selftest COMMAND prismlab_editor --selftest --scene material)
    foreach(scene material stress showcase empty)
        add_test(NAME prismlab_editor_smoke_${scene} COMMAND prismlab_editor --smoke --scene ${scene})
    endforeach()
    add_test(NAME prismlab_editor_screenshot
             COMMAND prismlab_editor --screenshot ${CMAKE_BINARY_DIR}/smoke_screenshot.png --after 6 --scene material --size 960x600)
endif()
