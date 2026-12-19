// Source/Platform/Tests/IdleRedrawTests.cpp
// The idle redraw gate (IdleRedraw.h): it waits only after enough unchanged frames, any change ends the wait at once, animation
// and camera motion keep every frame, and an idle minute draws a small fraction of the frames the frame limiter alone draws.

#include "doctest/doctest.h"

#include "Platform/IdleRedraw.h"

namespace
{
	void RunUnchangedFrames(platform::IdleRedrawState& state, u32 count)
	{
		const platform::IdleRedrawFrame unchanged;

		for (u32 frame = 0; frame < count; ++frame)
		{
			platform::NoteIdleRedrawFrame(state, unchanged);
		}
	}
} // namespace

TEST_CASE("idle redraw: no wait before m_IdleAfterFrames unchanged frames, then the keep-alive wait")
{
	const platform::IdleRedrawConfig config;
	platform::IdleRedrawState state;
	CHECK(platform::GetIdleWaitMilliseconds(config, state) == 0);
	RunUnchangedFrames(state, config.m_IdleAfterFrames - 1);
	CHECK(platform::GetIdleWaitMilliseconds(config, state) == 0);
	RunUnchangedFrames(state, 1);
	CHECK(platform::GetIdleWaitMilliseconds(config, state) == config.m_KeepAliveMilliseconds);
	CHECK(state.m_WaitCount == 1);
}

TEST_CASE("idle redraw: every kind of change ends the idle state at once")
{
	const platform::IdleRedrawConfig config;

	for (u32 changeIndex = 0; changeIndex < 4; ++changeIndex)
	{
		platform::IdleRedrawState state;
		RunUnchangedFrames(state, config.m_IdleAfterFrames * 2);
		REQUIRE(platform::GetIdleWaitMilliseconds(config, state) > 0);
		platform::IdleRedrawFrame changed;
		changed.m_HasInputEvent = changeIndex == 0;
		changed.m_IsAnimating = changeIndex == 1;
		changed.m_IsCameraMoving = changeIndex == 2;
		changed.m_HasPendingWork = changeIndex == 3;
		CHECK(platform::HasIdleRedrawChange(changed));
		platform::NoteIdleRedrawFrame(state, changed);
		CHECK(state.m_UnchangedFrameCount == 0);
		CHECK(platform::GetIdleWaitMilliseconds(config, state) == 0);
	}
}

TEST_CASE("idle redraw: a running animation never waits")
{
	const platform::IdleRedrawConfig config;
	platform::IdleRedrawState state;
	platform::IdleRedrawFrame animating;
	animating.m_IsAnimating = true;

	for (u32 frame = 0; frame < config.m_IdleAfterFrames * 10; ++frame)
	{
		platform::NoteIdleRedrawFrame(state, animating);
		CHECK(platform::GetIdleWaitMilliseconds(config, state) == 0);
	}

	CHECK(state.m_WaitCount == 0);
}

TEST_CASE("idle redraw: disabled or without a keep-alive it never waits")
{
	platform::IdleRedrawConfig config;
	platform::IdleRedrawState state;
	RunUnchangedFrames(state, config.m_IdleAfterFrames * 2);
	config.m_IsEnabled = false;
	CHECK(platform::GetIdleWaitMilliseconds(config, state) == 0);
	config.m_IsEnabled = true;
	config.m_KeepAliveMilliseconds = 0;
	CHECK(platform::GetIdleWaitMilliseconds(config, state) == 0);
}

TEST_CASE("idle redraw: the unchanged count saturates")
{
	platform::IdleRedrawState state;
	state.m_UnchangedFrameCount = ~0u;
	platform::NoteIdleRedrawFrame(state, {});
	CHECK(state.m_UnchangedFrameCount == ~0u);
	CHECK(platform::GetIdleWaitMilliseconds({}, state) > 0);
}

TEST_CASE("idle redraw: an idle minute draws far fewer frames than the frame limiter's idle rate alone")
{
	// The frame limiter's idle rate is 15 frames per second (FrameLimiterConfig): a frame every 66 ms.
	constexpr u32 LIMITER_IDLE_FRAME_MILLISECONDS = 66;
	constexpr u64 IDLE_MILLISECONDS = 60000;
	platform::IdleRedrawConfig gated;
	platform::IdleRedrawConfig ungated;
	ungated.m_IsEnabled = false;
	const u64 withoutGate = platform::CountIdleFrames(ungated, LIMITER_IDLE_FRAME_MILLISECONDS, IDLE_MILLISECONDS);

	const u64 withGate = platform::CountIdleFrames(gated, LIMITER_IDLE_FRAME_MILLISECONDS, IDLE_MILLISECONDS);

	CHECK(withoutGate == IDLE_MILLISECONDS / LIMITER_IDLE_FRAME_MILLISECONDS); // 909
	// 120 busy frames (7.92 s), then one frame per 250 + 66 ms: 120 + 164 = 284, under a third
	CHECK(withGate == 120 + (IDLE_MILLISECONDS - 120 * LIMITER_IDLE_FRAME_MILLISECONDS) / 316);
	CHECK(withGate * 3 < withoutGate);
	// a short idle spell never reaches the gate
	CHECK(platform::CountIdleFrames(gated, LIMITER_IDLE_FRAME_MILLISECONDS, 1000) == 1000 / 66);
	CHECK(platform::CountIdleFrames(gated, 0, IDLE_MILLISECONDS) == 0);
}

TEST_CASE("idle redraw: allowed only in an interactive run, never in a scripted or frame-counted one")
{
	CHECK(platform::IsIdleRedrawAllowed({}));
	// Each kind of non-interactive run alone turns the gate off: screenshot, tour, smoke, self test, demo, timing, benchmark.
	CHECK_FALSE(platform::IsIdleRedrawAllowed({ .m_IsHeadless = true }));
	CHECK_FALSE(platform::IsIdleRedrawAllowed({ .m_IsScripted = true }));
	CHECK_FALSE(platform::IsIdleRedrawAllowed({ .m_CountsFrames = true }));
	CHECK_FALSE(platform::IsIdleRedrawAllowed({ .m_IsBenchmark = true }));

	// A disabled gate never waits, however long the loop stays unchanged: a frame-counted capture keeps its pace.
	platform::IdleRedrawConfig config;
	config.m_IsEnabled = platform::IsIdleRedrawAllowed({ .m_CountsFrames = true });
	platform::IdleRedrawState state;
	RunUnchangedFrames(state, config.m_IdleAfterFrames * 4);
	CHECK(platform::GetIdleWaitMilliseconds(config, state) == 0);
	CHECK(state.m_WaitCount == 0);
}
