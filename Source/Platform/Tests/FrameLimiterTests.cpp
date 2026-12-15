// Source/Platform/Tests/FrameLimiterTests.cpp
// Tests for the frame limiter: rest arithmetic, rate choice (normal, thermal, idle) and EndFrame against a fake clock,
// plus one run against the real clock that checks only a loose lower bound (a rest is never shorter than asked).
#include <limits>

#include "doctest/doctest.h"

#include "Platform/FrameLimiter.h"

namespace
{
	constexpr u64 FRAME_60_NANOSECONDS = 16666666ull; // 1e9 / 60, truncated
	constexpr u64 FRAME_30_NANOSECONDS = 33333333ull;
	constexpr u64 MILLISECOND = 1000000ull;
	// Time one clock read takes while spinning. The default spin part and the late wake-up below are multiples of it,
	// so a spin ends exactly at the due time.
	constexpr u64 SPIN_STEP_NANOSECONDS = 1000ull;

	struct FakeClock
	{
		u64 m_Now = 0;
		u64 m_LateWakeNanoseconds = 0; // every sleep wakes this much late
		u64 m_SleepCount = 0;
		u64 m_LastSleepNanoseconds = 0;
		u64 m_LastReadNanoseconds = ~0ull; // what the previous read returned; none yet
	};

	u64 FakeNow(void* userData)
	{
		FakeClock& fake = *static_cast<FakeClock*>(userData);

		// A read right after a read, with no work or sleep between, is the limiter spinning: time must pass or the
		// spin never ends.
		if (fake.m_Now == fake.m_LastReadNanoseconds)
		{
			fake.m_Now += SPIN_STEP_NANOSECONDS;
		}

		fake.m_LastReadNanoseconds = fake.m_Now;

		return fake.m_Now;
	}

	void FakeSleep(void* userData, u64 nanoseconds)
	{
		FakeClock& fake = *static_cast<FakeClock*>(userData);
		++fake.m_SleepCount;
		fake.m_LastSleepNanoseconds = nanoseconds;
		fake.m_Now += nanoseconds + fake.m_LateWakeNanoseconds;
	}

	platform::FrameClock MakeClock(FakeClock& fake)
	{
		return
		{
			.m_NowNanoseconds = FakeNow,
			.m_SleepNanoseconds = FakeSleep,
			.m_UserData = &fake,
		};
	}
} // namespace

TEST_CASE("frame limiter: frame time of a rate")
{
	CHECK(platform::GetFrameNanoseconds(60.0f) == FRAME_60_NANOSECONDS);
	CHECK(platform::GetFrameNanoseconds(30.0f) == FRAME_30_NANOSECONDS);
	CHECK(platform::GetFrameNanoseconds(0.0f) == 0);
	CHECK(platform::GetFrameNanoseconds(-5.0f) == 0);
}

TEST_CASE("frame limiter: rest is the target minus the frame time, never negative")
{
	CHECK
	(
		platform::GetRestNanoseconds(FRAME_60_NANOSECONDS, 1000, 1000 + 4 * MILLISECOND) ==
		FRAME_60_NANOSECONDS - 4 * MILLISECOND
	);

	CHECK(platform::GetRestNanoseconds(FRAME_60_NANOSECONDS, 0, FRAME_60_NANOSECONDS) == 0);
	CHECK(platform::GetRestNanoseconds(FRAME_60_NANOSECONDS, 0, 3 * FRAME_60_NANOSECONDS) == 0);
	CHECK(platform::GetRestNanoseconds(FRAME_60_NANOSECONDS, 500, 100) == 0); // the clock went back
}

TEST_CASE("frame limiter: a rest is slept except for the last spin part")
{
	const platform::RestPlan longRest = platform::SplitRest(10 * MILLISECOND, 2 * MILLISECOND);
	CHECK(longRest.m_SleepNanoseconds == 8 * MILLISECOND);
	CHECK(longRest.m_SpinNanoseconds == 2 * MILLISECOND);
	const platform::RestPlan shortRest = platform::SplitRest(MILLISECOND, 2 * MILLISECOND);
	CHECK(shortRest.m_SleepNanoseconds == 0);
	CHECK(shortRest.m_SpinNanoseconds == MILLISECOND);
	const platform::RestPlan none = platform::SplitRest(0, 2 * MILLISECOND);
	CHECK(none.m_SleepNanoseconds == 0);
	CHECK(none.m_SpinNanoseconds == 0);
}

TEST_CASE("frame limiter: the slowest applicable rate wins (thermal, idle, disabled)")
{
	platform::FrameLimiterConfig config;
	platform::FrameLimiterState state;
	platform::ThermalState cool;
	CHECK(platform::GetTargetFrameNanoseconds(config, state, cool) == FRAME_60_NANOSECONDS);

	platform::ThermalState hot;
	hot.m_HeadroomForecast = config.m_ThermalPolicy.m_HeadroomSoftLimit;
	CHECK(platform::IsThermalThrottled(hot, config));
	CHECK(platform::GetTargetFrameNanoseconds(config, state, hot) == FRAME_30_NANOSECONDS);

	platform::ThermalState moderate;
	moderate.m_Level = platform::ThermalLevel::MODERATE;
	CHECK(platform::GetTargetFrameNanoseconds(config, state, moderate) == FRAME_30_NANOSECONDS);
	platform::ThermalState light;
	light.m_Level = platform::ThermalLevel::LIGHT;
	CHECK(platform::GetTargetFrameNanoseconds(config, state, light) == FRAME_60_NANOSECONDS);

	platform::ThermalState saver;
	saver.m_PowerSaver = true;
	CHECK(platform::GetTargetFrameNanoseconds(config, state, saver) == FRAME_30_NANOSECONDS);

	state.m_UnchangedFrameCount = config.m_IdleAfterFrames;
	CHECK
	(
		platform::GetTargetFrameNanoseconds(config, state, cool) ==
		platform::GetFrameNanoseconds(config.m_IdleFramesPerSecond)
	);

	state.m_UnchangedFrameCount = config.m_IdleAfterFrames - 1;
	CHECK(platform::GetTargetFrameNanoseconds(config, state, cool) == FRAME_60_NANOSECONDS);

	config.m_IsEnabled = false;
	state.m_UnchangedFrameCount = config.m_IdleAfterFrames;
	CHECK(platform::GetTargetFrameNanoseconds(config, state, hot) == 0);
}

TEST_CASE("frame limiter: EndFrame rests the rest of the frame on a fake clock")
{
	platform::FrameLimiterConfig config;
	platform::FrameLimiterState state;
	FakeClock fake;
	const platform::FrameClock clock = MakeClock(fake);
	const platform::ThermalState cool;

	// the first call only starts the measurement
	CHECK(platform::EndFrame(config, state, clock, cool, true) == 0);

	CHECK(fake.m_SleepCount == 0);

	fake.m_Now += 4 * MILLISECOND; // the frame's work
	const u64 rest = platform::EndFrame(config, state, clock, cool, true);
	CHECK(rest == FRAME_60_NANOSECONDS - 4 * MILLISECOND);
	CHECK(fake.m_SleepCount == 1);
	CHECK(fake.m_LastSleepNanoseconds == rest - config.m_SpinNanoseconds);
	CHECK(fake.m_Now >= FRAME_60_NANOSECONDS); // the frame ended at its due time, not before
}

TEST_CASE("frame limiter: a slow frame does not rest, and the next frame starts at once")
{
	platform::FrameLimiterConfig config;
	platform::FrameLimiterState state;
	FakeClock fake;
	const platform::FrameClock clock = MakeClock(fake);
	const platform::ThermalState cool;
	MARK_UNUSED(platform::EndFrame(config, state, clock, cool, true));
	fake.m_Now += 3 * FRAME_60_NANOSECONDS;
	const u64 slowEnd = fake.m_Now;
	CHECK(platform::EndFrame(config, state, clock, cool, true) == 0);
	CHECK(fake.m_SleepCount == 0);
	CHECK(state.m_FrameStartNanoseconds == slowEnd); // no debt carried into the next frame
}

TEST_CASE("frame limiter: a late wake-up does not slow the following frames")
{
	platform::FrameLimiterConfig config;
	platform::FrameLimiterState state;
	FakeClock fake;
	// each sleep wakes 0.8 ms late: inside the spin part, so the spin has nothing left
	fake.m_LateWakeNanoseconds = 800000;
	const platform::FrameClock clock = MakeClock(fake);
	const platform::ThermalState cool;
	MARK_UNUSED(platform::EndFrame(config, state, clock, cool, true));
	constexpr u32 FRAME_COUNT = 30;

	for (u32 frame = 0; frame < FRAME_COUNT; ++frame)
	{
		fake.m_Now += 2 * MILLISECOND;
		MARK_UNUSED(platform::EndFrame(config, state, clock, cool, true));
	}

	// 30 frames at 60 fps are 0.5 s; late wake-ups must not add up to a visible drift.
	CHECK(fake.m_Now >= FRAME_COUNT * FRAME_60_NANOSECONDS);
	CHECK(fake.m_Now <= FRAME_COUNT * FRAME_60_NANOSECONDS + 2 * MILLISECOND);
}

TEST_CASE("frame limiter: idle frames rest longer, a change returns to the full rate")
{
	platform::FrameLimiterConfig config;
	platform::FrameLimiterState state;
	FakeClock fake;
	const platform::FrameClock clock = MakeClock(fake);
	const platform::ThermalState cool;
	MARK_UNUSED(platform::EndFrame(config, state, clock, cool, true));
	u64 rest = 0;

	for (u32 frame = 0; frame < config.m_IdleAfterFrames; ++frame)
	{
		fake.m_Now += MILLISECOND;
		rest = platform::EndFrame(config, state, clock, cool, false);
	}

	CHECK(rest > FRAME_60_NANOSECONDS); // idle rate: the frame time is longer than 1/60 s
	CHECK(rest == platform::GetFrameNanoseconds(config.m_IdleFramesPerSecond) - MILLISECOND);

	fake.m_Now += MILLISECOND;
	rest = platform::EndFrame(config, state, clock, cool, true);
	CHECK(rest == FRAME_60_NANOSECONDS - MILLISECOND);
	CHECK(state.m_UnchangedFrameCount == 0);
}

TEST_CASE("frame limiter: thermal headroom lowers the rate from 60 to 30")
{
	platform::FrameLimiterConfig config;
	platform::FrameLimiterState state;
	FakeClock fake;
	const platform::FrameClock clock = MakeClock(fake);
	platform::ThermalState thermal;
	thermal.m_HeadroomForecast = 1.0f;
	MARK_UNUSED(platform::EndFrame(config, state, clock, thermal, true));
	fake.m_Now += 2 * MILLISECOND;
	CHECK
	(
		platform::EndFrame(config, state, clock, thermal, true) ==
		FRAME_30_NANOSECONDS - 2 * MILLISECOND
	);
}

TEST_CASE("frame limiter: disabled never rests")
{
	platform::FrameLimiterConfig config;
	config.m_IsEnabled = false;
	platform::FrameLimiterState state;
	FakeClock fake;
	const platform::FrameClock clock = MakeClock(fake);
	const platform::ThermalState cool;
	MARK_UNUSED(platform::EndFrame(config, state, clock, cool, false));
	CHECK(platform::EndFrame(config, state, clock, cool, false) == 0);
	CHECK(fake.m_SleepCount == 0);
	CHECK(fake.m_Now < MILLISECOND); // no rest was spun either
}

TEST_CASE("frame limiter: the real clock rests at least the asked time")
{
	platform::FrameLimiterConfig config;
	config.m_TargetFramesPerSecond = 100.0f; // 10 ms frames
	platform::FrameLimiterState state;
	platform::CreateFrameLimiter(state);
	const platform::FrameClock clock = platform::GetSystemFrameClock(state);
	const platform::ThermalState cool;
	MARK_UNUSED(platform::EndFrame(config, state, clock, cool, true));
	const u64 before = clock.m_NowNanoseconds(clock.m_UserData);
	constexpr u32 FRAME_COUNT = 5;

	for (u32 frame = 0; frame < FRAME_COUNT; ++frame)
	{
		MARK_UNUSED(platform::EndFrame(config, state, clock, cool, true));
	}

	const u64 elapsed = clock.m_NowNanoseconds(clock.m_UserData) - before;
	// 1 ms for the first partial frame; no upper bound, CI is slow
	CHECK(elapsed >= FRAME_COUNT * 10 * MILLISECOND - MILLISECOND);
	platform::DestroyFrameLimiter(state);
}

TEST_CASE("frame limiter: the active rate follows the display refresh rate, clamped")
{
	CHECK(platform::GetTargetFramesPerSecondForRefreshRate(120.0f) == 120.0f);
	CHECK(platform::GetTargetFramesPerSecondForRefreshRate(59.94f) == 60.0f); // never below 60
	CHECK(platform::GetTargetFramesPerSecondForRefreshRate(30.0f) == 60.0f);
	CHECK(platform::GetTargetFramesPerSecondForRefreshRate(1000.0f) == 240.0f);
	// headless / dummy driver
	CHECK(platform::GetTargetFramesPerSecondForRefreshRate(0.0f) == 60.0f);

	CHECK(platform::GetTargetFramesPerSecondForRefreshRate(-1.0f) == 60.0f);
	CHECK
	(
		platform::GetTargetFramesPerSecondForRefreshRate(std::numeric_limits<f32>::quiet_NaN()) ==
		60.0f
	);
}
