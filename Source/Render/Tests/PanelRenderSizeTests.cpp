// Source/Render/Tests/PanelRenderSizeTests.cpp
// The panel-sized render target tracker: fallback size, caps and alignment, hysteresis, and settling after a drag.

#include "doctest/doctest.h"

#include "Render/PanelRenderSize.h"

namespace
{
	constexpr u32 DEFAULT_SIDE = 256;
	constexpr u32 START_WIDTH = 640;
	constexpr u32 START_HEIGHT = 480;

	bool Update(render::PanelRenderSizeTracker& tracker, u32 width, u32 height)
	{
		return render::UpdatePanelRenderSize(tracker, width, height, DEFAULT_SIDE, DEFAULT_SIDE);
	}
} // namespace

TEST_CASE("PanelRenderSizeUnknownRequestTakesTheDefaultOnceThenKeepsTheCurrentSize")
{
	render::PanelRenderSizeTracker tracker;
	CHECK(Update(tracker, 0, 0));
	CHECK(tracker.m_CurrentWidth == DEFAULT_SIDE);
	CHECK(tracker.m_CurrentHeight == DEFAULT_SIDE);
	CHECK_FALSE(Update(tracker, 0, START_HEIGHT));
	CHECK_FALSE(Update(tracker, START_WIDTH, 0));
	CHECK(tracker.m_CurrentWidth == DEFAULT_SIDE);
	CHECK(tracker.m_CurrentHeight == DEFAULT_SIDE);
}

TEST_CASE("PanelRenderSizeIsClampedAndAligned")
{
	render::PanelRenderSizeTracker small;
	CHECK(Update(small, 1, 10));
	CHECK(small.m_CurrentWidth == render::PANEL_RENDER_MIN_SIZE);
	CHECK(small.m_CurrentHeight == render::PANEL_RENDER_MIN_SIZE);

	render::PanelRenderSizeTracker large;
	CHECK(Update(large, 100000, 0xffffffffu));
	CHECK(large.m_CurrentWidth == render::PANEL_RENDER_MAX_SIZE);
	CHECK(large.m_CurrentHeight == render::PANEL_RENDER_MAX_SIZE);

	render::PanelRenderSizeTracker uneven;
	CHECK(Update(uneven, 321, 197));
	CHECK(uneven.m_CurrentWidth == 320);
	CHECK(uneven.m_CurrentHeight == 200);
}

TEST_CASE("PanelRenderSizeIgnoresJitterBelowTheHysteresis")
{
	render::PanelRenderSizeTracker tracker;
	REQUIRE(Update(tracker, START_WIDTH, START_HEIGHT));
	constexpr u32 JITTER = render::PANEL_RENDER_HYSTERESIS_PIXELS - render::PANEL_RENDER_ALIGNMENT;

	for (u32 frame = 0; frame < 4 * render::PANEL_RENDER_SETTLE_FRAMES; ++frame)
	{
		const u32 width = frame % 2 == 0 ? START_WIDTH + JITTER : START_WIDTH - JITTER;
		CHECK_FALSE(Update(tracker, width, START_HEIGHT + JITTER));
	}

	CHECK(tracker.m_CurrentWidth == START_WIDTH);
	CHECK(tracker.m_CurrentHeight == START_HEIGHT);
	CHECK(tracker.m_StableFrames == 0);
}

TEST_CASE("PanelRenderSizeWaitsForADragToStop")
{
	render::PanelRenderSizeTracker tracker;
	REQUIRE(Update(tracker, START_WIDTH, START_HEIGHT));
	u32 width = START_WIDTH;

	for (u32 frame = 0; frame < 20; ++frame)
	{
		width += render::PANEL_RENDER_HYSTERESIS_PIXELS; // another aligned size every frame
		CHECK_FALSE(Update(tracker, width, START_HEIGHT));
	}

	CHECK(tracker.m_CurrentWidth == START_WIDTH);

	// The last drag frame was the first one at `width`.
	for (u32 frame = 2; frame < render::PANEL_RENDER_SETTLE_FRAMES; ++frame)
	{
		CHECK_FALSE(Update(tracker, width, START_HEIGHT));
	}

	CHECK(Update(tracker, width, START_HEIGHT));
	CHECK(tracker.m_CurrentWidth == width);
}

TEST_CASE("PanelRenderSizeCommitsASettledSizeOnce")
{
	render::PanelRenderSizeTracker tracker;
	REQUIRE(Update(tracker, START_WIDTH, START_HEIGHT));
	// exactly the threshold counts
	constexpr u32 NEW_HEIGHT = START_HEIGHT + render::PANEL_RENDER_HYSTERESIS_PIXELS;

	for (u32 frame = 1; frame < render::PANEL_RENDER_SETTLE_FRAMES; ++frame)
	{
		CHECK_FALSE(Update(tracker, START_WIDTH, NEW_HEIGHT));
	}

	CHECK(Update(tracker, START_WIDTH, NEW_HEIGHT));
	CHECK(tracker.m_CurrentHeight == NEW_HEIGHT);
	CHECK(tracker.m_PendingWidth == 0);
	CHECK(tracker.m_PendingHeight == 0);

	for (u32 frame = 0; frame < 2 * render::PANEL_RENDER_SETTLE_FRAMES; ++frame)
	{
		CHECK_FALSE(Update(tracker, START_WIDTH, NEW_HEIGHT));
	}
}

// A target that could not be made at a size is not tried again at that size, only at another one (one attempt and one warning
// per refused size, not one per frame).
TEST_CASE("RefusedRenderSizeIsNotRetriedUntilTheSizeChanges")
{
	constexpr u32 REFUSED_WIDTH = 3840;
	constexpr u32 REFUSED_HEIGHT = 2160;
	render::RefusedRenderSize refused;
	CHECK(render::ShouldTryRenderSize(refused, REFUSED_WIDTH, REFUSED_HEIGHT));

	refused = { .m_Width = REFUSED_WIDTH, .m_Height = REFUSED_HEIGHT };
	CHECK_FALSE(render::ShouldTryRenderSize(refused, REFUSED_WIDTH, REFUSED_HEIGHT));
	CHECK_FALSE(render::ShouldTryRenderSize(refused, REFUSED_WIDTH, REFUSED_HEIGHT));
	CHECK(render::ShouldTryRenderSize(refused, START_WIDTH, START_HEIGHT));
	CHECK(render::ShouldTryRenderSize(refused, REFUSED_WIDTH, START_HEIGHT));
}

// The refusal is not for good: another size forgets it, and so does asking for the same one long enough.
TEST_CASE("RefusedRenderSizeExpires")
{
	constexpr u32 REFUSED_WIDTH = 3840;
	constexpr u32 REFUSED_HEIGHT = 2160;
	render::RefusedRenderSize refused = { .m_Width = REFUSED_WIDTH, .m_Height = REFUSED_HEIGHT };

	for (u32 update = 1; update < render::REFUSED_RENDER_SIZE_RETRY_UPDATES; ++update)
	{
		render::AgeRefusedRenderSize(refused, REFUSED_WIDTH, REFUSED_HEIGHT);
		CHECK_FALSE(render::ShouldTryRenderSize(refused, REFUSED_WIDTH, REFUSED_HEIGHT));
	}

	render::AgeRefusedRenderSize(refused, REFUSED_WIDTH, REFUSED_HEIGHT);
	CHECK(render::ShouldTryRenderSize(refused, REFUSED_WIDTH, REFUSED_HEIGHT));

	refused = { .m_Width = REFUSED_WIDTH, .m_Height = REFUSED_HEIGHT };
	render::AgeRefusedRenderSize(refused, START_WIDTH, START_HEIGHT);
	CHECK(render::ShouldTryRenderSize(refused, REFUSED_WIDTH, REFUSED_HEIGHT));
}

TEST_CASE("PanelRenderSizeWithMinimumAboveMaximumDoesNotCrash")
{
	render::PanelRenderSizeTracker tracker;
	tracker.m_MinSize = 512;
	tracker.m_MaxSize = 128;
	CHECK(render::FitPanelRenderSide(tracker, 64) == 512u);
	CHECK(render::FitPanelRenderSide(tracker, 4096) == 512u);
}
