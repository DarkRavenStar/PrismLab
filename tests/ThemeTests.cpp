// tests/ThemeTests.cpp
// ApplyTheme fills an ImGuiStyle: accent colour on the checkmark, dark window background, rounded frames.
#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/Theme.h"

TEST_CASE("ThemeSetsAccentAndDarkBackground")
{
    ImGuiStyle style;
    editor::ApplyTheme(style);
    const ImVec4 checkMarkColor = style.Colors[ImGuiCol_CheckMark];
    CHECK(checkMarkColor.z > checkMarkColor.x);  // blue accent: blue channel above red
    const ImVec4 windowBackground = style.Colors[ImGuiCol_WindowBg];
    CHECK((windowBackground.x < 0.2f && windowBackground.y < 0.2f && windowBackground.z < 0.2f));
    CHECK(style.FrameRounding > 0.0f);
}
