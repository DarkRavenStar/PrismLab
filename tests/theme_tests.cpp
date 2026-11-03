// tests/theme_tests.cpp
// ApplyTheme fills an ImGuiStyle: accent colour on the checkmark, dark window background, rounded frames.
#include <editor/theme.h>
#include <test/TestFramework.h>

#include "imgui.h"

TEST_CASE(ThemeSetsAccentAndDarkBackground)
{
    ImGuiStyle style;
    editor::ApplyTheme(style);
    const ImVec4 check = style.Colors[ImGuiCol_CheckMark];
    TEST_CHECK(check.z > check.x);  // blue accent: blue channel above red
    const ImVec4 bg = style.Colors[ImGuiCol_WindowBg];
    TEST_CHECK(bg.x < 0.2f && bg.y < 0.2f && bg.z < 0.2f);
    TEST_CHECK(style.FrameRounding > 0.0f);
}
