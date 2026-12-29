// Source/Platform/FrameLimiter.h
// Frame limiter with idle rest: finish the frame, then rest until the next frame is due, to save battery and heat.
//
// How it works:
//   - FrameLimiterConfig and FrameLimiterState are plain records.
//   - The target and rest arithmetic are pure functions.
//   - EndFrame is the only call that sleeps, and it reaches the system only through the FrameClock table.
//   - So a test can drive it with a fake clock.
//   - No threads: the calling thread rests.
//
// Clocks:
//   - Windows: high-resolution waitable timer and QueryPerformanceCounter.
//     The timer needs Windows 10 1803 or later. Older systems fall back to Sleep.
//   - Android, OpenHarmony/HarmonyOS, Linux: clock_gettime(CLOCK_MONOTONIC) and clock_nanosleep.
//
// Precision:
//   - The last part of every rest is a spin on the clock.
//   - That is because a sleep can wake late by up to a millisecond or more.

#pragma once

#include "Platform/PlatformConfig.h"
#include "Platform/Thermal.h"

namespace platform
{
	inline constexpr u64 NANOSECONDS_PER_SECOND = 1000000000ull;

	struct FrameLimiterConfig
	{
		bool m_IsEnabled = true; // false for benchmarks (--no-frame-limit): EndFrame never rests
		f32 m_TargetFramesPerSecond = 60.0f; // normal rate while the user is active
		// rate while the thermal headroom is low or the power saver is on
		f32 m_ThrottledFramesPerSecond = 30.0f;
		// rate while nothing changed; the next change ends the idle state at once
		f32 m_IdleFramesPerSecond = 15.0f;
		u32 m_IdleAfterFrames = 30; // frames without any change before the idle rate applies
		// the last 1.5 ms of a rest are spent spinning, not sleeping
		u64 m_SpinNanoseconds = 1500000ull;
		// Thermal limits use the same policy as the render scale: headroom at or above m_HeadroomSoftLimit, a level of
		// m_ThrottleLevel or worse, or the power saver, lower the rate to m_ThrottledFramesPerSecond.
		ThermalPolicy m_ThermalPolicy;
		ThermalLevel m_ThrottleLevel = ThermalLevel::MODERATE;
	};

	struct FrameLimiterState
	{
		// clock time the current frame is measured from; valid when m_HasFrameStart
		u64 m_FrameStartNanoseconds = 0;
		bool m_HasFrameStart = false;
		u32 m_UnchangedFrameCount = 0; // consecutive frames reported without any change
		// what the last EndFrame asked to rest, for the log and the tests
		u64 m_LastRestNanoseconds = 0;
		void* m_NativeTimer = nullptr; // Windows waitable timer handle; null elsewhere
	};

	// The system, as the limiter sees it. Tests fill it with a fake clock; GetSystemFrameClock fills it for real.
	struct FrameClock
	{
		u64 (*m_NowNanoseconds)(void* userData) = nullptr; // monotonic
		void (*m_SleepNanoseconds)(void* userData, u64 nanoseconds) = nullptr; // may wake late
		void* m_UserData = nullptr;
	};

	// Range of display refresh rates the active frame target follows (a 120 Hz panel runs at 120 FPS), and the rate used when
	// the display reports nothing (headless, a dummy driver: 0 Hz).
	inline constexpr f32 MIN_TARGET_FRAMES_PER_SECOND = 60.0f;
	inline constexpr f32 MAX_TARGET_FRAMES_PER_SECOND = 240.0f;
	inline constexpr f32 DEFAULT_TARGET_FRAMES_PER_SECOND = 60.0f;

	// The active frame rate for a display refresh rate in Hz: clamped to MIN..MAX_TARGET_FRAMES_PER_SECOND, and
	// DEFAULT_TARGET_FRAMES_PER_SECOND when the rate is zero, negative or NaN.
	f32 GetTargetFramesPerSecondForRefreshRate(f32 refreshRateHz);

	// The frame time for a rate; a rate of zero or less (or NaN) gives 0, meaning no limit.
	u64 GetFrameNanoseconds(f32 framesPerSecond);

	// True when the thermal state asks for the lowered rate (see FrameLimiterConfig).
	bool IsThermalThrottled(const ThermalState& thermal, const FrameLimiterConfig& config);

	// The frame time to aim at now: the slowest of the normal rate, the throttled rate (when throttled) and the idle rate
	// (when idle). 0 means no limit (disabled).
	u64 GetTargetFrameNanoseconds
	(
		const FrameLimiterConfig& config,
		const FrameLimiterState& state,
		const ThermalState& thermal
	);

	// Time left until the frame is due: target minus the time the frame took, 0 when it already took longer.
	u64 GetRestNanoseconds(u64 targetFrameNanoseconds, u64 frameStartNanoseconds, u64 nowNanoseconds);

	struct RestPlan
	{
		u64 m_SleepNanoseconds = 0; // handed to the sleep
		u64 m_SpinNanoseconds = 0; // spent on the clock afterwards
	};

	// Splits a rest: all but the last spinNanoseconds are slept, the rest is spun. A rest not longer than the spin is spun whole.
	RestPlan SplitRest(u64 restNanoseconds, u64 spinNanoseconds);

	// The real clock and sleep of this platform. Call CreateFrameLimiter first: the Windows timer lives in `state`.
	FrameClock GetSystemFrameClock(FrameLimiterState& state);

	// Windows: creates the high-resolution timer (a failure only means Sleep is used). Elsewhere nothing to do.
	void CreateFrameLimiter(FrameLimiterState& state);

	// Releases the Windows timer; on Windows, clocks holding that timer must no longer be used.
	void DestroyFrameLimiter(FrameLimiterState& state);

	// Call once per frame after the frame's work and present. `hasChanged` is true when this frame had input, an event or
	// anything else the user could see change; the idle rate applies only after m_IdleAfterFrames frames in a row without.
	// Rests until the frame time is reached (sleep, then spin) and starts the next frame's measurement. Returns the rest
	// that was asked for in nanoseconds. The first call only starts the measurement.
	u64 EndFrame
	(
		const FrameLimiterConfig& config,
		FrameLimiterState& state,
		const FrameClock& clock,
		const ThermalState& thermal,
		bool hasChanged
	);
} // namespace platform
