// tests/ThemeTests.cpp
// ApplyTheme fills an ImGuiStyle: accent colour on the checkmark, dark window background, rounded frames.
#include <editor/Theme.h>
#include <test/TestFramework.h>

#include "imgui.h"

TEST_CASE(ThemeSetsAccentAndDarkBackground)
{
    ImGuiStyle style;
    editor::ApplyTheme(style);
    const ImVec4 checkMarkColor = style.Colors[ImGuiCol_CheckMark];
    TEST_CHECK(checkMarkColor.z > checkMarkColor.x);  // blue accent: blue channel above red
    const ImVec4 windowBackground = style.Colors[ImGuiCol_WindowBg];
    TEST_CHECK(windowBackground.x < 0.2f && windowBackground.y < 0.2f && windowBackground.z < 0.2f);
    TEST_CHECK(style.FrameRounding > 0.0f);
}
