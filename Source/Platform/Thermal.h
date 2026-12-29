// Source/Platform/Thermal.h
// Thermal status, thermal headroom and power state, polled by the app; plus a pure render-scale and level-of-detail policy.
// ThermalState and ThermalPolicy are plain records; PollThermalState is the only call that talks to the system.
// Android: AThermal_getCurrentThermalStatus (API 30) and AThermal_getThermalHeadroom (API 31).
// OpenHarmony/HarmonyOS: the SDK 5.1.1 headers have no native thermal call; the level arrives as the common event
//   usual.event.THERMAL_LEVEL_CHANGED, which the app's ArkTS or NAPI glue forwards with SubmitHarmonyThermalLevel.
// Windows: GetSystemPowerStatus (battery, battery saver); the thermal level stays UNKNOWN.

#pragma once

#include "Platform/PlatformConfig.h"

namespace platform
{
	struct PlatformContext;

	// Values 0..6 equal Android's AThermalStatus ATHERMAL_STATUS_NONE .. ATHERMAL_STATUS_SHUTDOWN.
	enum class ThermalLevel : u8
	{
		NONE = 0,
		LIGHT = 1,
		MODERATE = 2,
		SEVERE = 3,
		CRITICAL = 4,
		EMERGENCY = 5,
		SHUTDOWN = 6,
		UNKNOWN = 255,
	};

	// NONE .. SHUTDOWN: the size of ThermalPolicy::m_LevelScale
	inline constexpr u32 THERMAL_LEVEL_TABLE_SIZE = 7;
	inline constexpr f32 THERMAL_HEADROOM_UNKNOWN = -1.0f;

	struct ThermalState
	{
		ThermalLevel m_Level = ThermalLevel::UNKNOWN;
		// Forecast of how close the device is to throttling: 1.0 = throttling starts, above 1.0 = already throttled.
		// THERMAL_HEADROOM_UNKNOWN (negative) when the system gives no number.
		f32 m_HeadroomForecast = THERMAL_HEADROOM_UNKNOWN;
		i32 m_BatteryPercent = -1; // -1 unknown
		bool m_OnBattery = false;
		bool m_PowerSaver = false;
	};

	// Called from PollThermalState when the level, the battery mode or the power saver changed since the last poll.
	using ThermalChangedCallback = void (*)(void* userData, const ThermalState& state);

	// How the renderer may trade resolution for heat. Scales are factors of the render width and height in (0, 1].
	struct ThermalPolicy
	{
		// Indexed by ThermalLevel NONE .. SHUTDOWN. UNKNOWN uses the NONE entry.
		f32 m_LevelScale[THERMAL_LEVEL_TABLE_SIZE] = { 1.0f, 1.0f, 0.85f, 0.7f, 0.6f, 0.5f, 0.5f };
		f32 m_MinimumScale = 0.5f;
		f32 m_HeadroomSoftLimit = 0.9f; // below this forecast the headroom changes nothing
		f32 m_HeadroomHardLimit = 1.2f; // at or above this forecast the scale is m_MinimumScale
		f32 m_PowerSaverScale = 0.75f; // upper bound while the system power saver is on
		// Factors of the level-of-detail error tolerance (the pixels a simplified mesh may be off), indexed like m_LevelScale: a
		// hotter device accepts coarser levels and draws fewer triangles, before the frame rate or the resolution have to drop.
		f32 m_LevelLodErrorScale[THERMAL_LEVEL_TABLE_SIZE] = { 1.0f, 1.0f, 1.5f, 2.0f,
			3.0f, 4.0f, 4.0f };
		// the headroom ramp reaches it at m_HeadroomHardLimit; the upper bound of every factor
		f32 m_MaximumLodErrorScale = 4.0f;
		f32 m_PowerSaverLodErrorScale = 1.5f; // lower bound while the system power saver is on
	};

	// Pure mapping of the system numbers to ThermalLevel. Out-of-range values give UNKNOWN.
	ThermalLevel GetThermalLevelFromAndroidStatus(i32 androidThermalStatus);

	// OpenHarmony/HarmonyOS ThermalLevel: 0 COOL, 1 NORMAL, 2 WARM, 3 HOT, 4 OVERHEATED, 5 WARNING, 6 EMERGENCY.
	ThermalLevel GetThermalLevelFromHarmonyLevel(i32 harmonyThermalLevel);

	// The render scale to use now: the smallest of the level entry, the headroom ramp and the power-saver cap, never below
	// m_MinimumScale. Pure; the renderer calls it when the callback fires or once per second and changes resolution.
	f32 GetRenderScale(const ThermalState& state, const ThermalPolicy& policy);

	// The factor for the level-of-detail error tolerance now, in [1, m_MaximumLodErrorScale]: the largest of the level entry, the
	// headroom ramp (1 at m_HeadroomSoftLimit up to the maximum at m_HeadroomHardLimit) and the power-saver entry. Pure, the
	// counterpart of GetRenderScale: the renderer multiplies its LOD error in pixels with it (GPUCuller::m_LodMaxErrorPixels).
	f32 GetLODErrorScale(const ThermalState& state, const ThermalPolicy& policy);

	// Moves `current` towards `target` like a first-order filter with the time constant `timeConstantSeconds` (63 % of the way
	// after one time constant), so a thermal step changes the levels of detail over a second or two instead of in one frame.
	// A time constant of 0 or less, or a `current` that is not finite, gives `target`; no elapsed time gives `current`.
	f32 SmoothThermalScale(f32 current, f32 target, f32 elapsedSeconds, f32 timeConstantSeconds);

	// True when level, battery mode or power saver differ (the headroom alone does not count, it changes every poll).
	bool HasThermalStateChanged(const ThermalState& before, const ThermalState& after);

	// Reads the system now (cheap enough once per second) and, when the state changed, calls the context's callback.
	// On OpenHarmony/HarmonyOS the level comes from the last SubmitHarmonyThermalLevel, and the result is UNAVAILABLE before
	// the first one. NOT_SUPPORTED where nothing can be read.
	[[nodiscard]] PlatformStatus PollThermalState(PlatformContext& context, ThermalState& state);

	// OpenHarmony/HarmonyOS only: store the level of the THERMAL_LEVEL_CHANGED event. Thread safe; the next poll sees it.
	void SubmitHarmonyThermalLevel(PlatformContext& context, i32 harmonyThermalLevel);
} // namespace platform
