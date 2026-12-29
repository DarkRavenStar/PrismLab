// Source/Editor/UIScale.h
// The editor's UI scale: one multiplier for fonts, ImGui style sizes, canvas geometry, canvas text and fixed panel sizes, so a
// 3840x2160 window at scale 2 shows the same layout as a 1920x1080 window at scale 1, with every glyph rasterized at its
// final pixel size (never a stretched bitmap).
//
// Where the scale comes from:
//   - --ui-scale <f>: an explicit multiplier in [MIN_UI_SCALE, MAX_UI_SCALE]. It wins everywhere.
//   - Headless runs: HEADLESS_UI_SCALE (1), so screenshots and tests stay deterministic on any monitor.
//   - A window: the display's content scale that the platform does not already apply through the framebuffer.
//     That is SDL's window display scale divided by its pixel density.
//   - On Windows the density is 1 and the content scale (125 %, 150 %, ...) is the UI scale.
//   - On macOS and Wayland the density carries the HiDPI factor.
//     Dear ImGui already applies it through DisplayFramebufferScale, so dividing it out applies it once.
//
// A screen:
//   - A window that fills its screen (a phone, a tablet) cannot be made larger.
//   - There the display's scale is lowered until the screen holds MIN_SCREEN_SHORT_SIDE (FitUIScaleToScreen).
//
// Who calls it:
//   - Host-free: no SDL, no ImGui.
//   - The host (EditorHostWindow.cpp) asks SDL for the two numbers and applies the result with ui::ApplyScaledStyle.
//     That function is in UI/Theme.h.
//   - Tests: Source/Editor/Tests/UIScaleTests.cpp.

#pragma once

#include "Core/BasicTypes.h"

namespace editor
{
	inline constexpr f32 MIN_UI_SCALE = 0.5f; // smaller text is unreadable
	inline constexpr f32 MAX_UI_SCALE = 4.0f; // an 8K display at 1080p proportions
	inline constexpr f32 HEADLESS_UI_SCALE = 1.0f;
	inline constexpr f32 NO_UI_SCALE = 0.0f; // --ui-scale was not given
	inline constexpr f32 MAX_FIRST_WINDOW_SHARE = 0.9f; // leaves room for the title bar and the frame

	// UI units (pixels at UI scale 1) the shorter side of a screen holds, in either orientation: the menu bar with the longest
	// menu under it, and the menu bar's width in portrait.
	inline constexpr f32 MIN_SCREEN_SHORT_SIDE = 480.0f;
	// A screen never lowers the scale below this share of the display's: text stays readable and a row hittable. A menu that
	// is still too tall scrolls (UI/FingerScroll.h).
	inline constexpr f32 MIN_SCREEN_SCALE_SHARE = 0.75f;

	struct WindowSize
	{
		i32 m_Width = 0;
		i32 m_Height = 0;
	};

	// True for a finite scale in [MIN_UI_SCALE, MAX_UI_SCALE].
	bool IsValidUIScale(f32 scale);

	// Reads the text of --ui-scale: a decimal number in range, nothing after it. False (scale untouched) otherwise.
	bool ParseUIScale(const char* text, f32& scale);

	// The scale a window uses when none is requested: SDL_GetWindowDisplayScale / SDL_GetWindowPixelDensity, clamped to the
	// valid range; a number that is not positive and finite counts as 1.
	f32 DisplayUIScale(f32 windowDisplayScale, f32 windowPixelDensity);

	// `displayUIScale` for a window that fills its screen, whose usable area is `screen` in window coordinates: lowered until
	// the shorter side holds MIN_SCREEN_SHORT_SIDE, by MIN_SCREEN_SCALE_SHARE at most, never raised. An empty `screen` (the
	// user sizes the window) keeps the display's scale.
	f32 FitUIScaleToScreen(f32 displayUIScale, WindowSize screen);

	// The scale the editor runs at: `requested` (NO_UI_SCALE = not given), else HEADLESS_UI_SCALE for a headless run, else
	// DisplayUIScale of the window, fitted to `screen` (FitUIScaleToScreen).
	f32 ResolveUIScale(f32 requested, bool isHeadless, f32 windowDisplayScale, f32 windowPixelDensity, WindowSize screen = {});

	// The size of the first window: `size` times the display's content scale, so that a 150 % display shows as much of the
	// editor as a 100 % one. It keeps its proportions, takes at most MAX_FIRST_WINDOW_SHARE of the usable area (0 = not known)
	// for the scale, and is never smaller than `size`.
	WindowSize FirstWindowSize(WindowSize size, f32 displayContentScale, WindowSize usableArea);
} // namespace editor
