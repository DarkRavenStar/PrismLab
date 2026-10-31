// tests/theme_tests.cpp
// ApplyTheme fills an ImGuiStyle: accent colour on the checkmark, dark window background, rounded frames.
#include "imgui.h"
#include "kit/test/test.h"
#include "ui/theme.h"

KIT_TEST(ThemeSetsAccentAndDarkBackground)
{
    ImGuiStyle style;
    prismlab::ui::ApplyTheme(style);
    const ImVec4 check = style.Colors[ImGuiCol_CheckMark];
    KIT_CHECK(check.z > check.x);  // blue accent: blue channel above red
    const ImVec4 bg = style.Colors[ImGuiCol_WindowBg];
    KIT_CHECK(bg.x < 0.2f && bg.y < 0.2f && bg.z < 0.2f);
    KIT_CHECK(style.FrameRounding > 0.0f);
}
