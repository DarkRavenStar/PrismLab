# Target engine::ui: theme, semantic colours, fonts and the node-canvas widget on Dear ImGui (ImDrawList).
# Dear ImGui is not a dependency of the engine: the consumer provides a target named `imgui` and sets ENGINE_BUILD_UI=ON.
add_library(engine_ui STATIC src/color.cpp src/theme.cpp src/canvas_math.cpp src/canvas.cpp src/canvas_draw.cpp)
add_library(engine::ui ALIAS engine_ui)
target_include_directories(engine_ui PUBLIC include)
target_compile_features(engine_ui PUBLIC cxx_std_20)
target_link_libraries(engine_ui PUBLIC engine::core engine::profile imgui)
engine_target_warnings(engine_ui)

if(ENGINE_BUILD_TESTS)
    engine_add_tests(engine_ui_tests LIBS engine::ui SOURCES tests/canvas_math_tests.cpp tests/canvas_logic_tests.cpp)
endif()
