// Source/Platform/FrameLimiter.cpp
// Rest arithmetic (pure), the frame rate choice, EndFrame, and the system clock and sleep per platform.
#include "Platform/FrameLimiter.h"

#if PLATFORM_IS_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <ctime>
#endif

namespace
{
#if PLATFORM_IS_WINDOWS
	// Not in older MinGW headers; the value is the documented CREATE_WAITABLE_TIMER_HIGH_RESOLUTION.
	constexpr DWORD HIGH_RESOLUTION_TIMER_FLAG = 0x00000002;
	// SetWaitableTimer counts 100 ns steps; negative = relative
	constexpr u64 NANOSECONDS_PER_TIMER_UNIT = 100;
	constexpr u64 NANOSECONDS_PER_MILLISECOND = 1000000;

	u64 SystemNowNanoseconds(void*)
	{
		LARGE_INTEGER frequency;
		LARGE_INTEGER counter;
		QueryPerformanceFrequency(&frequency);
		QueryPerformanceCounter(&counter);
		const u64 ticks = static_cast<u64>(counter.QuadPart);
		const u64 ticksPerSecond = static_cast<u64>(frequency.QuadPart);

		// Split in whole seconds and a remainder so a long uptime cannot overflow the multiplication.
		return (ticks / ticksPerSecond) * platform::NANOSECONDS_PER_SECOND +
			(ticks % ticksPerSecond) * platform::NANOSECONDS_PER_SECOND / ticksPerSecond;
	}

	void SystemSleepNanoseconds(void* userData, u64 nanoseconds)
	{
		HANDLE timer = static_cast<HANDLE>(userData);

		if (timer != nullptr)
		{
			LARGE_INTEGER dueTime;
			dueTime.QuadPart = -static_cast<LONGLONG>(nanoseconds / NANOSECONDS_PER_TIMER_UNIT);

			if (SetWaitableTimer(timer, &dueTime, 0, nullptr, nullptr, FALSE))
			{
				WaitForSingleObject(timer, INFINITE);

				return;
			}
		}

		// coarse fallback; the spin finishes the rest
		Sleep(static_cast<DWORD>(nanoseconds / NANOSECONDS_PER_MILLISECOND));
	}
#else
	u64 SystemNowNanoseconds(void*)
	{
		timespec now = {};
		clock_gettime(CLOCK_MONOTONIC, &now);

		return static_cast<u64>(now.tv_sec) * platform::NANOSECONDS_PER_SECOND +
			static_cast<u64>(now.tv_nsec);
	}

	void SystemSleepNanoseconds(void*, u64 nanoseconds)
	{
		timespec rest = {};
		rest.tv_sec = static_cast<time_t>(nanoseconds / platform::NANOSECONDS_PER_SECOND);
		rest.tv_nsec = static_cast<long>(nanoseconds % platform::NANOSECONDS_PER_SECOND);
		timespec remaining = {};

		// A relative sleep that continues after a signal; the spin absorbs what a late wake-up adds.
		while (clock_nanosleep(CLOCK_MONOTONIC, 0, &rest, &remaining) == EINTR)
		{
			rest = remaining;
		}
	}
#endif
} // namespace

namespace platform
{
	f32 GetTargetFramesPerSecondForRefreshRate(f32 refreshRateHz)
	{
		if (!(refreshRateHz > 0.0f))
		{
			return DEFAULT_TARGET_FRAMES_PER_SECOND;
		}

		if (refreshRateHz < MIN_TARGET_FRAMES_PER_SECOND)
		{
			return MIN_TARGET_FRAMES_PER_SECOND;
		}

		return refreshRateHz > MAX_TARGET_FRAMES_PER_SECOND ? MAX_TARGET_FRAMES_PER_SECOND
															: refreshRateHz;
	}

	u64 GetFrameNanoseconds(f32 framesPerSecond)
	{
		if (!(framesPerSecond > 0.0f))
		{
			return 0;
		}

		return static_cast<u64>
		(
			static_cast<f64>(NANOSECONDS_PER_SECOND) / static_cast<f64>(framesPerSecond)
		);
	}

	bool IsThermalThrottled(const ThermalState& thermal, const FrameLimiterConfig& config)
	{
		const bool isHeadroomLow =
			thermal.m_HeadroomForecast >= config.m_ThermalPolicy.m_HeadroomSoftLimit;
		const bool isLevelKnown = thermal.m_Level != ThermalLevel::UNKNOWN;
		const bool isLevelHigh = isLevelKnown &&
			static_cast<u8>(thermal.m_Level) >= static_cast<u8>(config.m_ThrottleLevel);

		return isHeadroomLow || isLevelHigh || thermal.m_PowerSaver;
	}

	u64 GetTargetFrameNanoseconds(
		const FrameLimiterConfig& config,
		const FrameLimiterState& state,
		const ThermalState& thermal
	)
	{
		if (!config.m_IsEnabled)
		{
			return 0;
		}

		u64 target = GetFrameNanoseconds(config.m_TargetFramesPerSecond);

		if (IsThermalThrottled(thermal, config))
		{
			const u64 throttled = GetFrameNanoseconds(config.m_ThrottledFramesPerSecond);
			target = throttled > target ? throttled : target;
		}

		if (state.m_UnchangedFrameCount >= config.m_IdleAfterFrames)
		{
			const u64 idle = GetFrameNanoseconds(config.m_IdleFramesPerSecond);
			target = idle > target ? idle : target;
		}

		return target;
	}

	u64 GetRestNanoseconds(
		u64 targetFrameNanoseconds,
		u64 frameStartNanoseconds,
		u64 nowNanoseconds
	)
	{
		if (nowNanoseconds < frameStartNanoseconds)
		{
			return 0; // the clock never goes back; no rest rather than a rest for ever
		}

		const u64 elapsed = nowNanoseconds - frameStartNanoseconds;

		return elapsed >= targetFrameNanoseconds ? 0 : targetFrameNanoseconds - elapsed;
	}

	RestPlan SplitRest(u64 restNanoseconds, u64 spinNanoseconds)
	{
		if (restNanoseconds <= spinNanoseconds)
		{
			return { .m_SleepNanoseconds = 0, .m_SpinNanoseconds = restNanoseconds };
		}

		return
		{ .m_SleepNanoseconds = restNanoseconds - spinNanoseconds,
				 .m_SpinNanoseconds = spinNanoseconds };
	}

	FrameClock GetSystemFrameClock(FrameLimiterState& state)
	{
		FrameClock clock;
		clock.m_NowNanoseconds = SystemNowNanoseconds;
		clock.m_SleepNanoseconds = SystemSleepNanoseconds;
		clock.m_UserData = state.m_NativeTimer;

		return clock;
	}

	void CreateFrameLimiter(FrameLimiterState& state)
	{
#if PLATFORM_IS_WINDOWS
		if (state.m_NativeTimer == nullptr)
		{
			// Null on a Windows older than 10 1803: the sleep then uses Sleep.
			state.m_NativeTimer = CreateWaitableTimerExW
			(
				nullptr,
				nullptr,
				HIGH_RESOLUTION_TIMER_FLAG,
				TIMER_ALL_ACCESS
			);
		}
#else
		MARK_UNUSED(state);
#endif
	}

	void DestroyFrameLimiter(FrameLimiterState& state)
	{
#if PLATFORM_IS_WINDOWS
		if (state.m_NativeTimer != nullptr)
		{
			CloseHandle(static_cast<HANDLE>(state.m_NativeTimer));
			state.m_NativeTimer = nullptr;
		}
#else
		MARK_UNUSED(state);
#endif
	}

	u64 EndFrame(
		const FrameLimiterConfig& config,
		FrameLimiterState& state,
		const FrameClock& clock,
		const ThermalState& thermal,
		bool hasChanged
	)
	{
		state.m_UnchangedFrameCount = hasChanged ? 0 : state.m_UnchangedFrameCount + 1;
		const u64 target = GetTargetFrameNanoseconds(config, state, thermal);
		u64 now = clock.m_NowNanoseconds(clock.m_UserData);
		u64 rest = 0;

		if (state.m_HasFrameStart && target != 0)
		{
			rest = GetRestNanoseconds(target, state.m_FrameStartNanoseconds, now);
		}

		if (rest != 0)
		{
			const RestPlan plan = SplitRest(rest, config.m_SpinNanoseconds);

			if (plan.m_SleepNanoseconds != 0)
			{
				clock.m_SleepNanoseconds(clock.m_UserData, plan.m_SleepNanoseconds);
			}

			const u64 due = now + rest;
			now = clock.m_NowNanoseconds(clock.m_UserData);

			while (now < due)
			{
				// the last fraction of the rest is spent here
				now = clock.m_NowNanoseconds(clock.m_UserData);
			}
		}

		state.m_LastRestNanoseconds = rest;
		// After a rest the next frame is measured from the due time, not from the wake-up, so a late sleep does not slow
		// every frame. A frame that overran has no due time to keep and starts now.
		const u64 dueStart = state.m_FrameStartNanoseconds + target;
		state.m_FrameStartNanoseconds = rest != 0 && dueStart <= now ? dueStart : now;
		state.m_HasFrameStart = true;

		return rest;
	}
} // namespace platform
