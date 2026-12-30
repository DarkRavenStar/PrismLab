// Source/Platform/Thermal.cpp
// Thermal level mapping and render-scale policy (pure), and PollThermalState per platform.

#include "Platform/Thermal.h"

#include <cmath>

#include "Platform/PlatformContext.h"

#if PLATFORM_IS_WINDOWS
#include <windows.h>
#elif PLATFORM_IS_ANDROID
#include <android/thermal.h>
#endif

namespace
{
	constexpr i32 ANDROID_THERMAL_STATUS_NONE = 0;
	constexpr i32 ANDROID_THERMAL_STATUS_SHUTDOWN = 6;

	// OpenHarmony/HarmonyOS ThermalLevel (COOL .. EMERGENCY) to ThermalLevel. COOL and NORMAL are both "no limit".
	constexpr platform::ThermalLevel HARMONY_LEVELS[] =
	{
		platform::ThermalLevel::NONE, // 0 COOL
		platform::ThermalLevel::NONE, // 1 NORMAL
		platform::ThermalLevel::LIGHT, // 2 WARM
		platform::ThermalLevel::MODERATE, // 3 HOT
		platform::ThermalLevel::SEVERE, // 4 OVERHEATED
		platform::ThermalLevel::CRITICAL, // 5 WARNING
		platform::ThermalLevel::EMERGENCY, // 6 EMERGENCY
	};
	constexpr i32 HARMONY_LEVEL_COUNT = static_cast<i32>(sizeof(HARMONY_LEVELS) / sizeof(HARMONY_LEVELS[0]));

	// how far ahead the system is asked to predict
	[[maybe_unused]] constexpr f32 HEADROOM_FORECAST_SECONDS = 10.0f;

	f32 Minimum(f32 first, f32 second)
	{
		return first < second ? first : second;
	}

	f32 Maximum(f32 first, f32 second)
	{
		return first > second ? first : second;
	}

	// Fills the fields that Android and Windows can read. Returns false when nothing could be read.
	bool ReadSystemState(platform::PlatformContext& context, platform::ThermalState& state)
	{
#if PLATFORM_IS_WINDOWS
		SYSTEM_POWER_STATUS power = {};

		if (!GetSystemPowerStatus(&power))
		{
			return false;
		}

		MARK_UNUSED(context);
		constexpr BYTE POWER_STATUS_UNKNOWN = 255;
		// Windows has no thermal level API for applications
		state.m_Level = platform::ThermalLevel::UNKNOWN;
		state.m_OnBattery = power.ACLineStatus == 0;
		state.m_PowerSaver = (power.SystemStatusFlag & 1) != 0; // 1 = battery saver on
		state.m_BatteryPercent = power.BatteryLifePercent == POWER_STATUS_UNKNOWN ? -1 : power.BatteryLifePercent;
		return true;
#elif PLATFORM_IS_ANDROID
		if (context.m_ThermalManager == nullptr)
		{
			return false;
		}

		AThermalManager* manager = static_cast<AThermalManager*>(context.m_ThermalManager);
		bool didRead = false;

		if (__builtin_available(android 30, *))
		{
			state.m_Level =
				platform::GetThermalLevelFromAndroidStatus(static_cast<i32>(AThermal_getCurrentThermalStatus(manager)));

			didRead = true;
		}

		if (__builtin_available(android 31, *))
		{
			const f32 headroom = AThermal_getThermalHeadroom(manager, static_cast<int>(HEADROOM_FORECAST_SECONDS));

			// NaN means "unsupported on this device" or "asked again too soon" (faster than about once per second), so the
			// last forecast stays; on a device without support that is the unknown marker the state starts with.
			if (headroom == headroom)
			{
				state.m_HeadroomForecast = headroom;
			}
		}

		return didRead;
#elif PLATFORM_IS_HARMONY
		const i32 level = context.m_HarmonyThermalLevel.load(std::memory_order_acquire);

		if (level < 0)
		{
			return false;
		}

		state.m_Level = platform::GetThermalLevelFromHarmonyLevel(level);
		return true;
#else
		MARK_UNUSED(context);
		MARK_UNUSED(state);
		return false;
#endif
	}
} // namespace

namespace platform
{
	ThermalLevel GetThermalLevelFromAndroidStatus(i32 androidThermalStatus)
	{
		if (androidThermalStatus < ANDROID_THERMAL_STATUS_NONE ||
			androidThermalStatus > ANDROID_THERMAL_STATUS_SHUTDOWN)
		{
			return ThermalLevel::UNKNOWN; // includes ATHERMAL_STATUS_ERROR (-1)
		}

		return static_cast<ThermalLevel>(androidThermalStatus);
	}

	ThermalLevel GetThermalLevelFromHarmonyLevel(i32 harmonyThermalLevel)
	{
		if (harmonyThermalLevel < 0 || harmonyThermalLevel >= HARMONY_LEVEL_COUNT)
		{
			return ThermalLevel::UNKNOWN;
		}

		return HARMONY_LEVELS[harmonyThermalLevel];
	}

	f32 GetRenderScale(const ThermalState& state, const ThermalPolicy& policy)
	{
		const u32 levelIndex = static_cast<u32>(state.m_Level);
		f32 scale = levelIndex < THERMAL_LEVEL_TABLE_SIZE
			? policy.m_LevelScale[levelIndex]
			: policy.m_LevelScale[0];

		const bool hasHeadroom = state.m_HeadroomForecast >= 0.0f;

		if (hasHeadroom &&
			state.m_HeadroomForecast > policy.m_HeadroomSoftLimit &&
			policy.m_HeadroomHardLimit > policy.m_HeadroomSoftLimit)
		{
			// Linear ramp from 1 at the soft limit down to the minimum at the hard limit.
			const f32 ramp = (state.m_HeadroomForecast - policy.m_HeadroomSoftLimit) /
				(policy.m_HeadroomHardLimit - policy.m_HeadroomSoftLimit);

			const f32 rampScale = 1.0f - Minimum(ramp, 1.0f) * (1.0f - policy.m_MinimumScale);
			scale = Minimum(scale, rampScale);
		}

		if (state.m_PowerSaver)
		{
			scale = Minimum(scale, policy.m_PowerSaverScale);
		}

		return Maximum(scale, policy.m_MinimumScale);
	}

	f32 GetLODErrorScale(const ThermalState& state, const ThermalPolicy& policy)
	{
		const u32 levelIndex = static_cast<u32>(state.m_Level);
		f32 scale =
			levelIndex < THERMAL_LEVEL_TABLE_SIZE
				? policy.m_LevelLodErrorScale[levelIndex]
				: policy.m_LevelLodErrorScale[0];

		const bool hasHeadroom = state.m_HeadroomForecast >= 0.0f;

		if (hasHeadroom &&
			state.m_HeadroomForecast > policy.m_HeadroomSoftLimit &&
			policy.m_HeadroomHardLimit > policy.m_HeadroomSoftLimit)
		{
			// Linear ramp from 1 at the soft limit up to the maximum at the hard limit, as GetRenderScale's ramp down.
			const f32 ramp = (state.m_HeadroomForecast - policy.m_HeadroomSoftLimit) /
				(policy.m_HeadroomHardLimit - policy.m_HeadroomSoftLimit);

			const f32 rampScale = 1.0f + Minimum(ramp, 1.0f) * (policy.m_MaximumLodErrorScale - 1.0f);

			scale = Maximum(scale, rampScale);
		}

		if (state.m_PowerSaver)
		{
			scale = Maximum(scale, policy.m_PowerSaverLodErrorScale);
		}

		return Minimum(Maximum(scale, 1.0f), Maximum(policy.m_MaximumLodErrorScale, 1.0f));
	}

	f32 SmoothThermalScale(f32 current, f32 target, f32 elapsedSeconds, f32 timeConstantSeconds)
	{
		const bool isCurrentFinite = std::isfinite(current);

		if (!(timeConstantSeconds > 0.0f) || !isCurrentFinite)
		{
			return target;
		}

		if (!(elapsedSeconds > 0.0f))
		{
			return current;
		}

		const f32 blend = 1.0f - std::exp(-elapsedSeconds / timeConstantSeconds);

		return current + (target - current) * blend;
	}

	bool HasThermalStateChanged(const ThermalState& before, const ThermalState& after)
	{
		return before.m_Level != after.m_Level ||
			before.m_OnBattery != after.m_OnBattery ||
			before.m_PowerSaver != after.m_PowerSaver;
	}

	PlatformStatus PollThermalState(PlatformContext& context, ThermalState& state)
	{
		ThermalState polled = context.m_LastThermalState;

		if (!ReadSystemState(context, polled))
		{
			// OpenHarmony/HarmonyOS: no event received yet. Others: nothing readable (old Android, unknown desktop).
			state = context.m_LastThermalState;

			return context.m_Type == PlatformType::HARMONY_OS
				? PlatformStatus::UNAVAILABLE
				: PlatformStatus::NOT_SUPPORTED;
		}

		const bool didChange = HasThermalStateChanged(context.m_LastThermalState, polled);
		context.m_LastThermalState = polled;
		state = polled;

		if (didChange && context.m_ThermalChangedCallback != nullptr)
		{
			context.m_ThermalChangedCallback(context.m_ThermalChangedUserData, polled);
		}

		return PlatformStatus::OK;
	}

	void SubmitHarmonyThermalLevel(PlatformContext& context, i32 harmonyThermalLevel)
	{
		context.m_HarmonyThermalLevel.store(harmonyThermalLevel, std::memory_order_release);
	}
} // namespace platform
