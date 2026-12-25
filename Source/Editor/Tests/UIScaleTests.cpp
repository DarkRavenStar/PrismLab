// Source/Editor/Tests/UIScaleTests.cpp
// The UI scale (Editor/UIScale.h) and what follows it, without a window:
//   --ui-scale parsing and range, the scale a window or a headless run picks, the display scale applied once;
//   the ImGui style rebuilt from its unscaled baseline (a second call never compounds) with fonts scaled for rasterization;
//   the canvas view at a pixel scale: the same logical zoom draws twice as large at scale 2, screen and world round-trip,
//   zooming keeps the point under the cursor, and a fit gives a 4K canvas at scale 2 the proportions of 1080p at scale 1;
//   the stress picture's render size: the area it is shown in, tracked within its 4K range;
//   the SDL renderer a window asks for: --renderer, "software" headless, "gpu" by default on Android (crisp MSDF text).

#include <cmath>
#include <cstring>

#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/RendererChoice.h"
#include "Editor/StressPanel.h"
#include "Editor/UIScale.h"
#include "Render/PanelRenderSize.h"
#include "UI/CanvasMath.h"
#include "UI/Theme.h"

namespace
{
	constexpr f32 EPSILON = 1.0e-4f;
	constexpr f32 SCALE_4K = 2.0f; // 3840 x 2160 at the proportions of 1920 x 1080
	constexpr f32 WINDOWS_150_PERCENT = 1.5f;
	constexpr f32 RETINA_DENSITY = 2.0f;

	bool IsNear(f32 a, f32 b)
	{
		return std::fabs(a - b) <= EPSILON;
	}

	// Runs the tracker for `frames` updates of one requested size.
	void Settle(render::PanelRenderSizeTracker& tracker, u32 width, u32 height, u32 frames)
	{
		for (u32 i = 0; i < frames; ++i)
		{
			render::UpdatePanelRenderSize(tracker, width, height, editor::STRESS_PICTURE_WIDTH, editor::STRESS_PICTURE_HEIGHT);
		}
	}
} // namespace

TEST_CASE("UIScaleParsesNumbersInItsRangeOnly")
{
	f32 scale = 0.0f;
	CHECK(editor::ParseUIScale("2", scale));
	CHECK(scale == 2.0f);
	CHECK(editor::ParseUIScale("1.25", scale));
	CHECK(scale == 1.25f);
	CHECK(editor::ParseUIScale("0.5", scale));
	CHECK(editor::ParseUIScale("4.0", scale));
	CHECK(scale == editor::MAX_UI_SCALE);

	scale = 1.5f;
	CHECK_FALSE(editor::ParseUIScale("", scale));
	CHECK_FALSE(editor::ParseUIScale(nullptr, scale));
	CHECK_FALSE(editor::ParseUIScale("0.49", scale));
	CHECK_FALSE(editor::ParseUIScale("4.01", scale));
	CHECK_FALSE(editor::ParseUIScale("0", scale));
	CHECK_FALSE(editor::ParseUIScale("-1", scale));
	CHECK_FALSE(editor::ParseUIScale("2x", scale));
	CHECK_FALSE(editor::ParseUIScale("two", scale));
	CHECK_FALSE(editor::ParseUIScale("nan", scale));
	CHECK_FALSE(editor::ParseUIScale("inf", scale));
	CHECK(scale == 1.5f); // a refused text leaves the scale alone

	CHECK(editor::IsValidUIScale(editor::MIN_UI_SCALE));
	CHECK(editor::IsValidUIScale(editor::MAX_UI_SCALE));
	CHECK_FALSE(editor::IsValidUIScale(editor::NO_UI_SCALE));
	CHECK_FALSE(editor::IsValidUIScale(std::nanf("")));
}

TEST_CASE("UIScaleAppliesTheDisplayScaleOnceAndHeadlessRunsStayAtOne")
{
	// Windows: pixel coordinates (density 1), the content scale is the UI scale.
	CHECK(IsNear(editor::DisplayUIScale(WINDOWS_150_PERCENT, 1.0f), WINDOWS_150_PERCENT));
	// macOS / Wayland HiDPI: the density is already applied through the framebuffer scale, so it is divided out.
	CHECK(IsNear(editor::DisplayUIScale(RETINA_DENSITY, RETINA_DENSITY), 1.0f));
	CHECK(IsNear(editor::DisplayUIScale(RETINA_DENSITY * WINDOWS_150_PERCENT, RETINA_DENSITY), WINDOWS_150_PERCENT));

	// Nonsense from the platform counts as 1; the result stays in range.
	CHECK(IsNear(editor::DisplayUIScale(0.0f, 0.0f), 1.0f));
	CHECK(IsNear(editor::DisplayUIScale(std::nanf(""), 1.0f), 1.0f));
	CHECK(IsNear(editor::DisplayUIScale(10.0f, 1.0f), editor::MAX_UI_SCALE));
	CHECK(IsNear(editor::DisplayUIScale(0.1f, 1.0f), editor::MIN_UI_SCALE));

	// An explicit scale wins everywhere; a headless run is deterministic whatever the display says.
	CHECK(IsNear(editor::ResolveUIScale(SCALE_4K, true, WINDOWS_150_PERCENT, 1.0f), SCALE_4K));
	CHECK(IsNear(editor::ResolveUIScale(SCALE_4K, false, WINDOWS_150_PERCENT, 1.0f), SCALE_4K));
	CHECK(IsNear(editor::ResolveUIScale(editor::NO_UI_SCALE, true, WINDOWS_150_PERCENT, 1.0f), editor::HEADLESS_UI_SCALE));
	CHECK(IsNear(editor::ResolveUIScale(editor::NO_UI_SCALE, false, WINDOWS_150_PERCENT, 1.0f), WINDOWS_150_PERCENT));
}

TEST_CASE("TheFirstWindowGrowsWithTheScaleOfTheDisplayAndFitsIt")
{
	constexpr editor::WindowSize SIZE = { .m_Width = 1280, .m_Height = 720 };
	constexpr editor::WindowSize AREA_4K = { .m_Width = 3840, .m_Height = 2100 };

	const editor::WindowSize same = editor::FirstWindowSize(SIZE, 1.0f, AREA_4K);
	CHECK(same.m_Width == 1280);
	CHECK(same.m_Height == 720);

	const editor::WindowSize scaled = editor::FirstWindowSize(SIZE, WINDOWS_150_PERCENT, AREA_4K);
	CHECK(scaled.m_Width == 1920);
	CHECK(scaled.m_Height == 1080);

	// 1080p at 150 %: the usable height (1032) limits the window, which keeps its proportions
	const editor::WindowSize limited =
		editor::FirstWindowSize(SIZE, WINDOWS_150_PERCENT, { .m_Width = 1920, .m_Height = 1032 });

	CHECK(limited.m_Width == 1651);
	CHECK(limited.m_Height == 929);

	// a display smaller than the window, one that tells nothing, and a scale below 1 change nothing
	CHECK(editor::FirstWindowSize(SIZE, SCALE_4K, { .m_Width = 1024, .m_Height = 600 }).m_Width == 1280);
	CHECK(editor::FirstWindowSize(SIZE, 0.0f, {}).m_Width == 1280);
	CHECK(editor::FirstWindowSize(SIZE, 0.5f, AREA_4K).m_Height == 720);
	CHECK(editor::FirstWindowSize(SIZE, SCALE_4K, {}).m_Width == 2560);
}

TEST_CASE("ScaledStyleStartsFromTheUnscaledBaselineEveryTime")
{
	ui::Context context;
	ImGuiStyle baseline;
	ui::ApplyScaledStyle(context, baseline, 1.0f);

	ImGuiStyle style;
	ui::ApplyScaledStyle(context, style, SCALE_4K);
	CHECK(IsNear(ui::UIScale(context), SCALE_4K));
	// Fonts are rasterized at their final size: the base size stays, the DPI factor carries the scale.
	CHECK(IsNear(style.FontSizeBase, baseline.FontSizeBase));
	CHECK(IsNear(style.FontScaleDpi, SCALE_4K));
	CHECK(IsNear(style.FramePadding.y, std::trunc(baseline.FramePadding.y * SCALE_4K)));
	CHECK(IsNear(style.WindowRounding, std::trunc(baseline.WindowRounding * SCALE_4K)));
	CHECK(style.Colors[ImGuiCol_WindowBg].x == baseline.Colors[ImGuiCol_WindowBg].x);

	// Applying the same scale again, or going back to 1, never compounds.
	const ImVec2 padding = style.WindowPadding;
	ui::ApplyScaledStyle(context, style, SCALE_4K);
	CHECK(IsNear(style.WindowPadding.x, padding.x));
	CHECK(IsNear(style.FontScaleDpi, SCALE_4K));
	ui::ApplyScaledStyle(context, style, 1.0f);
	CHECK(IsNear(style.WindowPadding.x, baseline.WindowPadding.x));
	CHECK(IsNear(style.FontScaleDpi, 1.0f));
	CHECK(IsNear(ui::UIScale(context), 1.0f));

	// Scaled reads the current context.
	ui::SetCurrentContext(&context);
	ui::ApplyScaledStyle(context, style, SCALE_4K);
	CHECK(IsNear(ui::Scaled(10.0f), 20.0f));
	ui::SetCurrentContext(nullptr);
}

TEST_CASE("CanvasViewAtAPixelScaleDrawsLargerAndHitsTheSamePoints")
{
	const ui::Vec2 origin = { .x = 100.0f, .y = 50.0f };
	const ui::Vec2 world = { .x = 30.0f, .y = -12.0f };
	ui::View small;
	small.m_Pan = { .x = 10.0f, .y = 4.0f };
	small.m_Zoom = 0.8f;
	ui::View large = small;
	large.m_PixelScale = SCALE_4K;

	// The same logical zoom draws twice as large: geometry and text sizes (both PixelsPerWorldUnit) follow.
	CHECK(IsNear(ui::PixelsPerWorldUnit(large), ui::PixelsPerWorldUnit(small) * SCALE_4K));
	const ui::Vec2 smallScreen = ui::WorldToScreen(small, origin, world);
	const ui::Vec2 largeScreen = ui::WorldToScreen(large, origin, world);
	CHECK(IsNear(largeScreen.x - origin.x, (smallScreen.x - origin.x) * SCALE_4K));
	CHECK(IsNear(largeScreen.y - origin.y, (smallScreen.y - origin.y) * SCALE_4K));

	// Hit tests run in world space: the screen point maps back to the same world point.
	const ui::Vec2 back = ui::ScreenToWorld(large, origin, largeScreen);
	CHECK(IsNear(back.x, world.x));
	CHECK(IsNear(back.y, world.y));

	// The visible world of a 2x larger screen at scale 2 is the same as the 1x screen at scale 1.
	const ui::Vec2 screen1080 = { .x = 1920.0f, .y = 1080.0f };
	const ui::Rect visible1080 = ui::VisibleWorldRect(small, screen1080);
	const ui::Rect visible4K = ui::VisibleWorldRect(large, screen1080 * SCALE_4K);
	CHECK(IsNear(visible4K.max.x, visible1080.max.x));
	CHECK(IsNear(visible4K.max.y, visible1080.max.y));

	// Zooming at the cursor keeps the world point under it and the pixel scale.
	const ui::Vec2 cursor = { .x = 640.0f, .y = 300.0f };
	const ui::Vec2 anchor = ui::ScreenToWorld(large, origin, cursor);
	const ui::View zoomed = ui::ZoomAtCursor(large, origin, cursor, 3.0f);
	CHECK(IsNear(zoomed.m_PixelScale, SCALE_4K));
	CHECK(zoomed.m_Zoom > large.m_Zoom);
	const ui::Vec2 anchorAfter = ui::ScreenToWorld(zoomed, origin, cursor);
	CHECK(IsNear(anchorAfter.x, anchor.x));
	CHECK(IsNear(anchorAfter.y, anchor.y));
}

TEST_CASE("CanvasFitAt4KScaleTwoMatches1080pScaleOne")
{
	const ui::Rect graph =
	{
		.min = { .x = -200.0f, .y = -100.0f },
		.max = { .x = 1400.0f, .y = 600.0f },
	};

	const f32 margin = 48.0f;
	const ui::Vec2 screen1080 = { .x = 1200.0f, .y = 700.0f };
	const ui::View fit1080 = ui::FitViewToRect(graph, screen1080, margin, 1.0f);
	const ui::View fit4K = ui::FitViewToRect(graph, screen1080 * SCALE_4K, margin * SCALE_4K, 1.0f, SCALE_4K);

	// Same logical zoom and pan: the graph fills the 4K canvas exactly as it fills the 1080p one.
	CHECK(IsNear(fit4K.m_PixelScale, SCALE_4K));
	CHECK(IsNear(fit4K.m_Zoom, fit1080.m_Zoom));
	CHECK(IsNear(fit4K.m_Pan.x, fit1080.m_Pan.x));
	CHECK(IsNear(fit4K.m_Pan.y, fit1080.m_Pan.y));
	// The zoom limits stay logical: a scale-2 fit of a tiny graph stops at 100 %, not 50 %.
	const ui::Rect tiny =
	{
		.min = { .x = 0.0f, .y = 0.0f },
		.max = { .x = 10.0f, .y = 10.0f },
	};

	CHECK(IsNear(ui::FitViewToRect(tiny, screen1080, margin, 1.0f, SCALE_4K).m_Zoom, 1.0f));
}

TEST_CASE("StressPictureIsRequestedAtTheSizeItIsShownAt")
{
	editor::StressPanel panel;
	panel.m_PictureAreaWidth = 1200;
	panel.m_PictureAreaHeight = 500;

	// Map mode, not in the Viewport: no picture is shown, so no size is asked for.
	panel.m_DisplayMode = 0;
	panel.m_ShowsInViewport = false;
	editor::StressPictureSize size = editor::StressPictureRequest(panel, 3000, 1600);
	CHECK(size.m_Width == 0);
	CHECK(size.m_Height == 0);

	// 3D in the panel: the panel's area.
	panel.m_DisplayMode = 1;
	size = editor::StressPictureRequest(panel, 3000, 1600);
	CHECK(size.m_Width == 1200);
	CHECK(size.m_Height == 500);

	// Also in a larger Viewport: the larger area, so neither is stretched up.
	panel.m_ShowsInViewport = true;
	size = editor::StressPictureRequest(panel, 3000, 1600);
	CHECK(size.m_Width == 3000);
	CHECK(size.m_Height == 1600);
	size = editor::StressPictureRequest(panel, 800, 400);
	CHECK(size.m_Width == 1200);

	// Only in the Viewport (map in the panel).
	panel.m_DisplayMode = 0;
	size = editor::StressPictureRequest(panel, 800, 400);
	CHECK(size.m_Width == 800);
	CHECK(size.m_Height == 400);
}

TEST_CASE("StressPictureSizeFollowsItsAreaUpTo4KWithHysteresis")
{
	render::PanelRenderSizeTracker tracker = editor::MakeStressPictureSizeTracker();
	// Unknown area: the default 640 x 360.
	CHECK(render::UpdatePanelRenderSize(tracker, 0, 0, editor::STRESS_PICTURE_WIDTH, editor::STRESS_PICTURE_HEIGHT));

	CHECK(tracker.m_CurrentWidth == editor::STRESS_PICTURE_WIDTH);
	CHECK(tracker.m_CurrentHeight == editor::STRESS_PICTURE_HEIGHT);

	// A 4K Viewport is taken 1:1 once it has settled, not on its first frame.
	CHECK_FALSE(render::UpdatePanelRenderSize(tracker, 3840, 2160, editor::STRESS_PICTURE_WIDTH, editor::STRESS_PICTURE_HEIGHT)
	);

	Settle(tracker, 3840, 2160, render::PANEL_RENDER_SETTLE_FRAMES);
	CHECK(tracker.m_CurrentWidth == 3840);
	CHECK(tracker.m_CurrentHeight == 2160);

	// A splitter jiggle smaller than the hysteresis changes nothing.
	Settle(tracker, 3840 - render::PANEL_RENDER_HYSTERESIS_PIXELS / 2, 2160, render::PANEL_RENDER_SETTLE_FRAMES * 2);

	CHECK(tracker.m_CurrentWidth == 3840);

	// Larger than 4K is capped per side; tiny is raised to the minimum.
	Settle(tracker, 7680, 4320, render::PANEL_RENDER_SETTLE_FRAMES);
	CHECK(tracker.m_CurrentWidth == editor::STRESS_PICTURE_MAX_SIDE);
	CHECK(tracker.m_CurrentHeight == editor::STRESS_PICTURE_MAX_SIDE);
	Settle(tracker, 10, 10, render::PANEL_RENDER_SETTLE_FRAMES);
	CHECK(tracker.m_CurrentWidth == editor::STRESS_PICTURE_MIN_SIDE);
	CHECK(tracker.m_CurrentHeight == editor::STRESS_PICTURE_MIN_SIDE);
}

TEST_CASE("WindowAsksForTheGPURendererWhereItIsTheDefault")
{
	// --renderer wins
	CHECK(std::strcmp(editor::PickRendererName("software", false, true), "software") == 0);

	CHECK(std::strcmp(editor::PickRendererName("gpu", true, false), "gpu") == 0);
	// headless needs no GPU
	CHECK(std::strcmp(editor::PickRendererName(nullptr, true, true), editor::SOFTWARE_RENDERER_NAME) == 0);

	// Android window
	CHECK(std::strcmp(editor::PickRendererName(nullptr, false, true), editor::GPU_RENDERER_NAME) == 0);

	CHECK(editor::PickRendererName(nullptr, false, false) == nullptr); // desktop window: SDL's default

	// "auto" already tried native Vulkan: it picks like no name
	CHECK(std::strcmp(editor::PickRendererName(editor::AUTO_RENDERER_NAME, true, true), editor::SOFTWARE_RENDERER_NAME) == 0);
	CHECK(std::strcmp(editor::PickRendererName(editor::AUTO_RENDERER_NAME, false, true), editor::GPU_RENDERER_NAME) == 0);
	CHECK(editor::PickRendererName(editor::AUTO_RENDERER_NAME, false, false) == nullptr);
#ifdef __ANDROID__
	CHECK(editor::IS_GPU_RENDERER_DEFAULT);
#else
	CHECK(!editor::IS_GPU_RENDERER_DEFAULT);
#endif
}

TEST_CASE("RendererChoiceStartsAWindowOnNativeVulkanAndFallsBackOnlyWhenNotNamed")
{
	// a window with no renderer named, or "auto": native Vulkan first
	CHECK(editor::ShouldTryNativeVulkan(nullptr, false, false));
	CHECK(editor::ShouldTryNativeVulkan(editor::AUTO_RENDERER_NAME, false, false));
	CHECK(editor::ShouldTryNativeVulkan(editor::AUTO_RENDERER_NAME, true, false));

	// a headless run without a name keeps "software"; another named SDL renderer is kept
	CHECK_FALSE(editor::ShouldTryNativeVulkan(nullptr, true, false));
	CHECK_FALSE(editor::ShouldTryNativeVulkan(editor::GPU_RENDERER_NAME, false, false));
	CHECK_FALSE(editor::ShouldTryNativeVulkan(editor::SOFTWARE_RENDERER_NAME, false, false));

	// after native Vulkan failed to start by default, the second start is on SDL
	CHECK_FALSE(editor::ShouldTryNativeVulkan(nullptr, false, true));
	CHECK_FALSE(editor::ShouldTryNativeVulkan(editor::AUTO_RENDERER_NAME, false, true));

	// a named "vulkan-native" is always native Vulkan and never falls back
	CHECK(editor::ShouldTryNativeVulkan(editor::NATIVE_VULKAN_RENDERER_NAME, true, true));
	CHECK_FALSE(editor::MayFallBackFromNativeVulkan(editor::NATIVE_VULKAN_RENDERER_NAME));
	CHECK(editor::MayFallBackFromNativeVulkan(nullptr));
	CHECK(editor::MayFallBackFromNativeVulkan(editor::AUTO_RENDERER_NAME));
}

// A window that fills its screen cannot be made larger: the scale comes down until the longest menu fits, but not so far
// that text and rows get too small. Sizes in pixels, as a phone's window coordinates are.
TEST_CASE("AScreenLowersTheScaleUntilItsShorterSideHoldsTheLayout")
{
	constexpr f32 PIXEL_6_PRO_SCALE = 3.5f;
	constexpr editor::WindowSize LANDSCAPE = { .m_Width = 3120, .m_Height = 1440 };
	constexpr editor::WindowSize PORTRAIT = { .m_Width = 1440, .m_Height = 3120 };
	CHECK(IsNear(editor::FitUIScaleToScreen(PIXEL_6_PRO_SCALE, LANDSCAPE), 3.0f));
	CHECK(IsNear(editor::FitUIScaleToScreen(PIXEL_6_PRO_SCALE, PORTRAIT), 3.0f));

	constexpr editor::WindowSize SMALL_PHONE = { .m_Width = 1280, .m_Height = 720 };
	constexpr f32 SMALL_PHONE_SCALE = 2.0f;
	CHECK(IsNear(editor::FitUIScaleToScreen(SMALL_PHONE_SCALE, SMALL_PHONE), 1.5f));

	// the readable share is the floor
	constexpr editor::WindowSize TINY = { .m_Width = 800, .m_Height = 480 };
	CHECK(IsNear(editor::FitUIScaleToScreen(SMALL_PHONE_SCALE, TINY), SMALL_PHONE_SCALE * editor::MIN_SCREEN_SCALE_SHARE));

	// a tablet has room: the display's scale stays
	constexpr editor::WindowSize TABLET = { .m_Width = 2560, .m_Height = 1600 };
	CHECK(IsNear(editor::FitUIScaleToScreen(SMALL_PHONE_SCALE, TABLET), SMALL_PHONE_SCALE));
}

TEST_CASE("AResizableWindowAndAChosenScaleAreNotFittedToAScreen")
{
	constexpr editor::WindowSize SMALL = { .m_Width = 800, .m_Height = 480 };
	CHECK(IsNear(editor::FitUIScaleToScreen(WINDOWS_150_PERCENT, {}), WINDOWS_150_PERCENT));
	CHECK(IsNear(editor::ResolveUIScale(editor::NO_UI_SCALE, false, WINDOWS_150_PERCENT, 1.0f), WINDOWS_150_PERCENT));
	CHECK(IsNear(editor::ResolveUIScale(3.5f, false, 3.5f, 1.0f, SMALL), 3.5f));
	CHECK(editor::ResolveUIScale(editor::NO_UI_SCALE, true, 3.5f, 1.0f, SMALL) == editor::HEADLESS_UI_SCALE);
}
