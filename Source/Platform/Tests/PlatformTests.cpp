// Source/Platform/Tests/PlatformTests.cpp
// Tests for engine::platform: the pure logic on every platform (path rules, core classification, thermal policy, frame
// target) and the desktop paths against the real system (virtual memory, file mapping, assets, thread role, thermal poll).
// Tests that need a device are compiled by the Android and OpenHarmony/HarmonyOS builds only.

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "doctest/doctest.h"

#include "TestFolders.h"

#include "Platform/ContentURI.h"
#include "Platform/FileRead.h"
#include "Platform/FileWrite.h"
#include "Platform/PlatformContext.h"
#include "Platform/Trace.h"
#include "Platform/VirtualMemory.h"
#include "Test/TestSkip.h"

TEST_CASE("ContentURIHandlersCanBeReplacedAndClearedRepeatedly")
{
	std::vector<u8> stored;
	const platform::ContentURIHandler handler{
		.m_Read =
			[](const char*, void* user, platform::ContentURIAppendFn append, void* destination)
		{
			const auto& bytes = *static_cast<std::vector<u8>*>(user);

			return append(destination, bytes.data(), bytes.size()) ? platform::PlatformStatus::OK
																   : platform::PlatformStatus::OUT_OF_MEMORY;
		},
		.m_Write =
			[](const char*, std::span<const u8> bytes, void* user)
		{
			auto& output = *static_cast<std::vector<u8>*>(user);
			output.assign(bytes.begin(), bytes.end());

			return platform::PlatformStatus::OK;
		},
		.m_UserData = &stored,
	};

	for (u32 i = 0; i < 10000; ++i)
	{
		platform::SetContentURIHandler(handler);
		const u8 bytes[] = { static_cast<u8>(i), static_cast<u8>(i >> 8) };
		REQUIRE(platform::WriteFileAtomically("content://test", bytes) == platform::PlatformStatus::OK);
		std::vector<u8> result;
		REQUIRE(platform::ReadWholeFile("content://test", result) == platform::PlatformStatus::OK);
		REQUIRE(result == std::vector<u8>(bytes, bytes + 2));
		platform::SetContentURIHandler({});
		CHECK(platform::GetContentURIHandler().m_Read == nullptr);
		CHECK(platform::GetContentURIHandler().m_Write == nullptr);
	}
}

TEST_CASE("ContentURIConcurrentReadersObserveCompleteHandlers")
{
	int firstData = 0;
	int secondData = 0;
	const platform::ContentURIHandler first{
		.m_Read =
			[](const char*, void*, platform::ContentURIAppendFn, void*) { return platform::PlatformStatus::OK; },
		.m_Write =
			[](const char*, std::span<const u8>, void*) { return platform::PlatformStatus::OK; },
		.m_UserData = &firstData,
	};

	const platform::ContentURIHandler second{
		.m_Read =
			[](const char*, void*, platform::ContentURIAppendFn, void*) { return platform::PlatformStatus::IO_ERROR; },
		.m_Write =
			[](const char*, std::span<const u8>, void*) { return platform::PlatformStatus::IO_ERROR; },
		.m_UserData = &secondData,
	};

	constexpr u32 UPDATE_COUNT = 100000; // Exercise many overlapping snapshots on weakly ordered CPUs.
	std::atomic<bool> done{ false };
	std::atomic<bool> torn{ false };
	platform::SetContentURIHandler(first);
	std::thread writer
	(
		[&]
		{
			for (u32 index = 0; index < UPDATE_COUNT; ++index)
			{
				platform::SetContentURIHandler((index & 1) == 0 ? second : first);
			}

			done.store(true, std::memory_order_release);
		}
	);

	while (!done.load(std::memory_order_acquire))
	{
		const platform::ContentURIHandler observed = platform::GetContentURIHandler();
		const bool matchesFirst =
			observed.m_Read == first.m_Read && observed.m_Write == first.m_Write &&
			observed.m_UserData == first.m_UserData;
		const bool matchesSecond =
			observed.m_Read == second.m_Read && observed.m_Write == second.m_Write &&
			observed.m_UserData == second.m_UserData;

		if (!matchesFirst && !matchesSecond)
		{
			torn.store(true, std::memory_order_relaxed);
		}
	}

	writer.join();
	platform::SetContentURIHandler({});
	CHECK_FALSE(torn.load(std::memory_order_relaxed));
}

#if PLATFORM_IS_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN // without it windows.h defines `small` and other everyday words
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{
	// A folder under the system temp directory with a few files, removed at the end of the test.
	struct TempFolder
	{
		std::filesystem::path m_Path;

		explicit TempFolder(const char* name)
		{
			m_Path = platform_test::MakeUniqueTemporaryFolder(name);
			std::filesystem::remove_all(m_Path);
			std::filesystem::create_directories(m_Path);
		}

		~TempFolder()
		{
			std::error_code ignored;
			std::filesystem::remove_all(m_Path, ignored);
		}

		TempFolder(const TempFolder&) = delete;
		TempFolder& operator=(const TempFolder&) = delete;

		std::string Write(const char* relativePath, const std::string& contents) const
		{
			const std::filesystem::path full = m_Path / relativePath;
			std::filesystem::create_directories(full.parent_path());

			if (std::FILE* file = std::fopen(full.string().c_str(), "wb"))
			{
				std::fwrite(contents.data(), 1, contents.size(), file);
				std::fclose(file);
			}

			return full.generic_string();
		}
	};

#if !PLATFORM_IS_MOBILE
	std::string MakePatternText(u32 length)
	{
		std::string text(length, ' ');

		for (u32 i = 0; i < length; ++i)
		{
			text[i] = static_cast<char>('a' + (i % 26));
		}

		return text;
	}
#endif // !PLATFORM_IS_MOBILE

// A sanitizer runtime owns operator new and delete (ThreadSanitizer does not link a replacement).
#if defined(__cpp_exceptions) && !defined(PRISMLAB_SANITIZE_BUILD)
	// Non-zero during the out-of-memory asset test so operator new throws std::bad_alloc deterministically.
	std::atomic<std::size_t> g_FailAllocationMinimumBytes{ 0 };

	struct ScopedAllocationFailure
	{
		explicit ScopedAllocationFailure(std::size_t minimumBytes)
		{
			g_FailAllocationMinimumBytes.store(minimumBytes, std::memory_order_release);
		}

		~ScopedAllocationFailure()
		{
			g_FailAllocationMinimumBytes.store(0, std::memory_order_release);
		}

		ScopedAllocationFailure(const ScopedAllocationFailure&) = delete;
		ScopedAllocationFailure& operator=(const ScopedAllocationFailure&) = delete;
	};
#endif
} // namespace

#if defined(__cpp_exceptions) && !defined(PRISMLAB_SANITIZE_BUILD)
void* operator new(std::size_t size)
{
	const std::size_t minimumBytes = g_FailAllocationMinimumBytes.load(std::memory_order_acquire);

	if (minimumBytes != 0 && size >= minimumBytes)
	{
		throw std::bad_alloc();
	}

	const std::size_t allocationSize = size == 0 ? 1 : size;
	void* pointer = std::malloc(allocationSize);

	if (pointer == nullptr)
	{
		throw std::bad_alloc();
	}

	return pointer;
}

void operator delete(void* pointer) noexcept
{
	std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept
{
	std::free(pointer);
}
#endif

TEST_CASE("asset paths: accepted and rejected forms")
{
	CHECK(platform::IsValidAssetPath("shaders/pbr.hlsl"));
	CHECK(platform::IsValidAssetPath("NotoSans-Regular.ttf"));
	CHECK(platform::IsValidAssetPath("a/b/c.d.e"));
	CHECK(platform::IsValidAssetPath("dots...inside/file")); // "..." is not "." or ".."
	CHECK_FALSE(platform::IsValidAssetPath(nullptr));
	CHECK_FALSE(platform::IsValidAssetPath(""));
	CHECK_FALSE(platform::IsValidAssetPath("/absolute"));
	CHECK_FALSE(platform::IsValidAssetPath("a//b"));
	CHECK_FALSE(platform::IsValidAssetPath("a/"));
	CHECK_FALSE(platform::IsValidAssetPath("./a"));
	CHECK_FALSE(platform::IsValidAssetPath("a/../b"));
	CHECK_FALSE(platform::IsValidAssetPath(".."));
	CHECK_FALSE(platform::IsValidAssetPath("a\\b"));
	CHECK_FALSE(platform::IsValidAssetPath("C:/windows"));
	CHECK_FALSE(platform::IsValidAssetPath("tab\there"));

	// The length limit counts every byte of the path, separators included (1024 bytes in all).
	constexpr u32 MAXIMUM_PATH_BYTES = 1024;
	CHECK(platform::IsValidAssetPath(std::string(MAXIMUM_PATH_BYTES, 'a').c_str()));
	CHECK_FALSE(platform::IsValidAssetPath(std::string(MAXIMUM_PATH_BYTES + 1, 'a').c_str()));

	std::string separated;

	while (separated.size() < MAXIMUM_PATH_BYTES)
	{
		separated += "a/";
	}

	// "a/a/.../a/a/" is 1024 bytes and ends in a separator; dropping the last one leaves a valid 1023-byte path.
	separated.pop_back();
	CHECK(platform::IsValidAssetPath(separated.c_str()));
	CHECK_FALSE(platform::IsValidAssetPath((separated + "/a").c_str()));
}

TEST_CASE("asset paths: Windows device names are refused")
{
	CHECK_FALSE(platform::IsValidAssetPath("fonts/NUL"));
	CHECK_FALSE(platform::IsValidAssetPath("con.txt"));
	CHECK_FALSE(platform::IsValidAssetPath("a/Com1.bin"));
	CHECK_FALSE(platform::IsValidAssetPath("lpt9"));
	CHECK(platform::IsValidAssetPath("console.txt"));
	CHECK(platform::IsValidAssetPath("nul2"));
}

TEST_CASE("asset paths: join adds exactly one separator and checks the capacity")
{
	char output[32];
	CHECK(platform::JoinAssetPath("root", "a/b.txt", output, sizeof(output)) == platform::PlatformStatus::OK);

	CHECK(std::strcmp(output, "root/a/b.txt") == 0);
	CHECK(platform::JoinAssetPath("root/", "a.txt", output, sizeof(output)) == platform::PlatformStatus::OK);

	CHECK(std::strcmp(output, "root/a.txt") == 0);
	CHECK(platform::JoinAssetPath("", "a.txt", output, sizeof(output)) == platform::PlatformStatus::OK);

	CHECK(std::strcmp(output, "a.txt") == 0);
	CHECK(platform::JoinAssetPath("root", "../a.txt", output, sizeof(output)) == platform::PlatformStatus::INVALID_ARGUMENT);

	char small[8];
	CHECK(platform::JoinAssetPath("root", "a/b.txt", small, sizeof(small)) == platform::PlatformStatus::INVALID_ARGUMENT);
}

TEST_CASE("core classification: big.LITTLE splits at three quarters of the best score")
{
	// Prime 3000, three gold 2500, four silver 1800 (megahertz-like scores): silver is below 2250.
	const platform::CPUCoreScore cores[] =
	{
		{ .m_CoreIndex = 0, .m_Score = 1800 },
		{ .m_CoreIndex = 1, .m_Score = 1800 },
		{ .m_CoreIndex = 2, .m_Score = 1800 },
		{ .m_CoreIndex = 3, .m_Score = 1800 },
		{ .m_CoreIndex = 4, .m_Score = 2500 },
		{ .m_CoreIndex = 5, .m_Score = 2500 },
		{ .m_CoreIndex = 6, .m_Score = 2500 },
		{ .m_CoreIndex = 7, .m_Score = 3000 },
	};

	const platform::CPUTopology topology = platform::ClassifyCores(cores);
	CHECK(topology.m_CoreCount == 8);
	CHECK(topology.m_EfficiencyMask == 0x0Full);
	CHECK(topology.m_PerformanceMask == 0xF0ull);
	CHECK((topology.m_EfficiencyMask & topology.m_PerformanceMask) == 0);
}

TEST_CASE("core classification: equal cores, one core, no cores, Windows efficiency classes, cores beyond 64")
{
	const platform::CPUCoreScore equalCores[] =
	{
		{ .m_CoreIndex = 0, .m_Score = 2000 },
		{ .m_CoreIndex = 1, .m_Score = 2000 },
		{ .m_CoreIndex = 2, .m_Score = 2000 },
	};

	platform::CPUTopology topology = platform::ClassifyCores(equalCores);
	CHECK(topology.m_EfficiencyMask == 0);
	CHECK(topology.m_PerformanceMask == 0x7ull);

	const platform::CPUCoreScore oneCore[] =
	{
		{ .m_CoreIndex = 0, .m_Score = 100 },
	};

	topology = platform::ClassifyCores(oneCore);
	CHECK(topology.m_EfficiencyMask == 0);
	CHECK(topology.m_PerformanceMask == 0x1ull);

	topology = platform::ClassifyCores({});
	CHECK(topology.m_CoreCount == 0);
	CHECK(topology.m_PerformanceMask == 0);

	// Windows: EfficiencyClass 0 (E core) -> score 100, class 1 (P core) -> score 200.
	const platform::CPUCoreScore hybrid[] =
	{
		{ .m_CoreIndex = 0, .m_Score = 200 },
		{ .m_CoreIndex = 1, .m_Score = 200 },
		{ .m_CoreIndex = 2, .m_Score = 100 },
		{ .m_CoreIndex = 3, .m_Score = 100 },
	};

	topology = platform::ClassifyCores(hybrid);
	CHECK(topology.m_PerformanceMask == 0x3ull);
	CHECK(topology.m_EfficiencyMask == 0xCull);

	// A core index of 64 or more is counted but has no bit to live in.
	const platform::CPUCoreScore wide[] =
	{
		{ .m_CoreIndex = 0, .m_Score = 100 },
		{ .m_CoreIndex = 64, .m_Score = 100 },
	};

	topology = platform::ClassifyCores(wide);
	CHECK(topology.m_CoreCount == 2);
	CHECK(topology.m_PerformanceMask == 0x1ull);
}

TEST_CASE("core score parser reads sysfs text")
{
	u32 score = 0;
	CHECK(platform::ParseCoreScore("1024\n", score));
	CHECK(score == 1024);
	CHECK(platform::ParseCoreScore("2803200", score));
	CHECK(score == 2803200);
	CHECK(platform::ParseCoreScore("0 \t\n", score));
	CHECK(score == 0);
	score = 7;
	CHECK_FALSE(platform::ParseCoreScore("", score));
	CHECK_FALSE(platform::ParseCoreScore("abc", score));
	CHECK_FALSE(platform::ParseCoreScore("12abc", score));
	CHECK_FALSE(platform::ParseCoreScore("-5", score));
	CHECK_FALSE(platform::ParseCoreScore("99999999999", score)); // above 32 bits
	CHECK_FALSE(platform::ParseCoreScore(nullptr, score));
	CHECK(score == 7); // a failed parse leaves the output alone
}

TEST_CASE("thread role policy: every role has a row and the order of importance holds")
{
	CHECK(platform::GetThreadRolePolicy(platform::ThreadRole::MAIN).m_Priority == platform::ThreadPriority::USER_INTERACTIVE);

	CHECK(platform::GetThreadRolePolicy(platform::ThreadRole::RENDER).m_Priority == platform::ThreadPriority::USER_INTERACTIVE);

	CHECK
	(
		platform::GetThreadRolePolicy(platform::ThreadRole::JOB_WORKER).m_Priority == platform::ThreadPriority::USER_INITIATED
	);

	CHECK(platform::GetThreadRolePolicy(platform::ThreadRole::BACKGROUND).m_Priority == platform::ThreadPriority::BACKGROUND);

	CHECK(platform::GetThreadRolePolicy(platform::ThreadRole::BACKGROUND).m_CoreClass == platform::CoreClass::EFFICIENCY);

	CHECK(platform::GetThreadRolePolicy(platform::ThreadRole::BACKGROUND).m_AllowPowerThrottling);
	CHECK_FALSE(platform::GetThreadRolePolicy(platform::ThreadRole::RENDER).m_AllowPowerThrottling);
	// A value outside the enum gives the default row instead of reading past the table.
	CHECK
	(
		platform::GetThreadRolePolicy(platform::ThreadRole::THREAD_ROLE_COUNT).m_Priority == platform::ThreadPriority::DEFAULT
	);
}

TEST_CASE("frame target from refresh rate")
{
	CHECK(platform::GetFrameTargetNanoseconds(60.0f) == 16666666);
	CHECK(platform::GetFrameTargetNanoseconds(120.0f) == 8333333);
	CHECK(platform::GetFrameTargetNanoseconds(0.0f) == 0);
	CHECK(platform::GetFrameTargetNanoseconds(-30.0f) == 0);
}

TEST_CASE("thermal level mapping")
{
	CHECK(platform::GetThermalLevelFromAndroidStatus(0) == platform::ThermalLevel::NONE);
	CHECK(platform::GetThermalLevelFromAndroidStatus(3) == platform::ThermalLevel::SEVERE);
	CHECK(platform::GetThermalLevelFromAndroidStatus(6) == platform::ThermalLevel::SHUTDOWN);
	// ATHERMAL_STATUS_ERROR
	CHECK(platform::GetThermalLevelFromAndroidStatus(-1) == platform::ThermalLevel::UNKNOWN);

	CHECK(platform::GetThermalLevelFromAndroidStatus(7) == platform::ThermalLevel::UNKNOWN);
	CHECK(platform::GetThermalLevelFromHarmonyLevel(0) == platform::ThermalLevel::NONE);
	CHECK(platform::GetThermalLevelFromHarmonyLevel(1) == platform::ThermalLevel::NONE);
	CHECK(platform::GetThermalLevelFromHarmonyLevel(3) == platform::ThermalLevel::MODERATE);
	CHECK(platform::GetThermalLevelFromHarmonyLevel(6) == platform::ThermalLevel::EMERGENCY);
	CHECK(platform::GetThermalLevelFromHarmonyLevel(7) == platform::ThermalLevel::UNKNOWN);
	CHECK(platform::GetThermalLevelFromHarmonyLevel(-1) == platform::ThermalLevel::UNKNOWN);
}

TEST_CASE("render scale policy: cooler is never smaller, headroom ramps, power saver caps")
{
	const platform::ThermalPolicy policy;
	platform::ThermalState state;

	state.m_Level = platform::ThermalLevel::UNKNOWN;
	// unknown means no limit
	CHECK(platform::GetRenderScale(state, policy) == doctest::Approx(1.0f));

	f32 previousScale = 2.0f;

	for (u32 level = 0; level < platform::THERMAL_LEVEL_TABLE_SIZE; ++level)
	{
		state.m_Level = static_cast<platform::ThermalLevel>(level);
		const f32 scale = platform::GetRenderScale(state, policy);
		CHECK(scale <= previousScale);
		CHECK(scale >= policy.m_MinimumScale);
		CHECK(scale <= 1.0f);
		previousScale = scale;
	}

	state = platform::ThermalState{};
	state.m_Level = platform::ThermalLevel::NONE;
	state.m_HeadroomForecast = 0.5f; // below the soft limit: no change
	CHECK(platform::GetRenderScale(state, policy) == doctest::Approx(1.0f));
	state.m_HeadroomForecast = 1.05f; // halfway on the ramp from 0.9 to 1.2
	CHECK(platform::GetRenderScale(state, policy) == doctest::Approx(0.75f));
	state.m_HeadroomForecast = 3.0f; // far above: the minimum
	CHECK(platform::GetRenderScale(state, policy) == doctest::Approx(policy.m_MinimumScale));
	// unknown headroom is ignored, not treated as 0 or huge
	state.m_HeadroomForecast = platform::THERMAL_HEADROOM_UNKNOWN;
	CHECK(platform::GetRenderScale(state, policy) == doctest::Approx(1.0f));

	state.m_PowerSaver = true;
	CHECK(platform::GetRenderScale(state, policy) == doctest::Approx(policy.m_PowerSaverScale));
}

TEST_CASE("LOD error scale: hotter is never finer, headroom ramps, power saver floors, bounded by the maximum")
{
	const platform::ThermalPolicy policy;
	platform::ThermalState state;

	state.m_Level = platform::ThermalLevel::UNKNOWN;
	CHECK(platform::GetLODErrorScale(state, policy) == doctest::Approx(1.0f));

	f32 previousScale = 0.0f;

	for (u32 level = 0; level < platform::THERMAL_LEVEL_TABLE_SIZE; ++level)
	{
		state.m_Level = static_cast<platform::ThermalLevel>(level);
		const f32 scale = platform::GetLODErrorScale(state, policy);
		CHECK(scale >= previousScale);
		CHECK(scale >= 1.0f);
		CHECK(scale <= policy.m_MaximumLodErrorScale);
		previousScale = scale;
	}

	// SEVERE and CRITICAL (the levels a hot phone reaches before it throttles hard) coarsen the meshes
	state.m_Level = platform::ThermalLevel::SEVERE;
	CHECK(platform::GetLODErrorScale(state, policy) > 1.0f);
	state.m_Level = platform::ThermalLevel::CRITICAL;
	CHECK
	(
		platform::GetLODErrorScale(state, policy) >
		policy.m_LevelLodErrorScale[static_cast<u32>(platform::ThermalLevel::SEVERE)] - 0.001f
	);

	state = platform::ThermalState{};
	state.m_Level = platform::ThermalLevel::NONE;
	state.m_HeadroomForecast = 0.5f; // below the soft limit: no change
	CHECK(platform::GetLODErrorScale(state, policy) == doctest::Approx(1.0f));
	state.m_HeadroomForecast = 1.05f; // halfway on the ramp from 0.9 to 1.2: halfway from 1 to 4
	CHECK(platform::GetLODErrorScale(state, policy) == doctest::Approx(2.5f));
	state.m_HeadroomForecast = 3.0f; // far above: the maximum
	CHECK(platform::GetLODErrorScale(state, policy) == doctest::Approx(policy.m_MaximumLodErrorScale));

	state.m_HeadroomForecast = platform::THERMAL_HEADROOM_UNKNOWN;
	CHECK(platform::GetLODErrorScale(state, policy) == doctest::Approx(1.0f));
	state.m_PowerSaver = true;
	CHECK(platform::GetLODErrorScale(state, policy) == doctest::Approx(policy.m_PowerSaverLodErrorScale));

	// a table entry above the maximum is clamped
	platform::ThermalPolicy wild;
	wild.m_LevelLodErrorScale[0] = 100.0f;
	state = platform::ThermalState{};
	state.m_Level = platform::ThermalLevel::NONE;
	CHECK(platform::GetLODErrorScale(state, wild) == doctest::Approx(wild.m_MaximumLodErrorScale));
}

TEST_CASE("thermal scale smoothing approaches the target without overshoot")
{
	constexpr f32 TIME_CONSTANT_SECONDS = 1.0f;
	constexpr f32 FRAME_SECONDS = 1.0f / 60.0f;
	// one time constant: 1 - 1/e of the way
	CHECK
	(
		platform::SmoothThermalScale(1.0f, 4.0f, TIME_CONSTANT_SECONDS, TIME_CONSTANT_SECONDS) ==
		doctest::Approx(1.0f + 3.0f * (1.0f - std::exp(-1.0f)))
	);

	// 60 frames of 1/60 s land where one step of 1 s lands, monotonically and never past the target
	f32 scale = 1.0f;
	f32 previous = scale;

	for (u32 frame = 0; frame < 60; ++frame)
	{
		scale = platform::SmoothThermalScale(scale, 4.0f, FRAME_SECONDS, TIME_CONSTANT_SECONDS);
		CHECK(scale >= previous);
		CHECK(scale <= 4.0f);
		previous = scale;
	}

	CHECK(scale == doctest::Approx(1.0f + 3.0f * (1.0f - std::exp(-1.0f))).epsilon(0.001));
	// also on the way back down
	CHECK(platform::SmoothThermalScale(4.0f, 1.0f, 100.0f, TIME_CONSTANT_SECONDS) == doctest::Approx(1.0f));

	// degenerate inputs
	CHECK(platform::SmoothThermalScale(2.0f, 3.0f, 0.0f, TIME_CONSTANT_SECONDS) == 2.0f);
	CHECK(platform::SmoothThermalScale(2.0f, 3.0f, FRAME_SECONDS, 0.0f) == 3.0f);
	CHECK(platform::SmoothThermalScale(NAN, 3.0f, FRAME_SECONDS, TIME_CONSTANT_SECONDS) == 3.0f);
}

TEST_CASE("thermal change detection ignores headroom")
{
	platform::ThermalState before;
	platform::ThermalState after = before;
	after.m_HeadroomForecast = 0.7f;
	CHECK_FALSE(platform::HasThermalStateChanged(before, after));
	after.m_Level = platform::ThermalLevel::LIGHT;
	CHECK(platform::HasThermalStateChanged(before, after));
	after = before;
	after.m_PowerSaver = true;
	CHECK(platform::HasThermalStateChanged(before, after));
	after = before;
	after.m_OnBattery = true;
	CHECK(platform::HasThermalStateChanged(before, after));
}

TEST_CASE("alignment helpers")
{
	CHECK(platform::AlignUp(0, 4096) == 0);
	CHECK(platform::AlignUp(1, 4096) == 4096);
	CHECK(platform::AlignUp(4096, 4096) == 4096);
	CHECK(platform::AlignUp(4097, 4096) == 8192);
	CHECK(platform::IsAligned(8192, 4096));
	CHECK_FALSE(platform::IsAligned(8193, 4096));
}

TEST_CASE("status and kind names")
{
	CHECK(std::strcmp(platform::GetPlatformStatusName(platform::PlatformStatus::OK), "OK") == 0);
	CHECK(std::strcmp(platform::GetPlatformStatusName(platform::PlatformStatus::NOT_FOUND), "NOT_FOUND") == 0);

	CHECK(platform::GetPlatformType() == platform::GetPlatformType());
	CHECK(platform::GetPlatformTypeName(platform::GetPlatformType())[0] != '\0');
}

TEST_CASE("context: create copies the asset root, rejects a root that does not fit, destroy clears handles")
{
	platform::PlatformContext context;
	platform::PlatformDesc desc;
	desc.m_AssetRootDirectory = "some/root";
	CHECK(platform::CreatePlatformContext(desc, context) == platform::PlatformStatus::OK);
	CHECK(std::strcmp(context.m_AssetRootDirectory, "some/root") == 0);
	CHECK(context.m_Type == platform::GetPlatformType());
	platform::DestroyPlatformContext(context);
	CHECK(context.m_PerformanceHintSession == nullptr);

	const std::string tooLong(platform::ASSET_ROOT_CAPACITY, 'x');
	desc.m_AssetRootDirectory = tooLong.c_str();
	CHECK(platform::CreatePlatformContext(desc, context) == platform::PlatformStatus::INVALID_ARGUMENT);
}

#if PLATFORM_IS_MOBILE
TEST_CASE("assets (mobile): unavailable with valid paths")
{
	platform::PlatformContext context;
	platform::Asset asset;
	CHECK(platform::OpenAsset(context, "font.ttf", asset) == platform::PlatformStatus::UNAVAILABLE);
	CHECK(platform::OpenAsset(context, "../font.ttf", asset) == platform::PlatformStatus::INVALID_ARGUMENT);

	u8 buffer[1] = {};
	u64 bytesRead = 1;
	CHECK(platform::ReadAsset(asset, 0, std::span<u8>(buffer), bytesRead) == platform::PlatformStatus::INVALID_ARGUMENT);

	CHECK(bytesRead == 0);
	platform::CloseAsset(asset);
}
#endif

#if !PLATFORM_IS_MOBILE

TEST_CASE("assets (desktop): open, read ranges, size, missing file, bad path")
{
	TempFolder folder("platform_tests_assets");
	const std::string text = MakePatternText(1000);
	folder.Write("data/blob.bin", text);
	folder.Write("empty.bin", "");

	platform::PlatformContext context;
	platform::PlatformDesc desc;
	const std::string root = folder.m_Path.generic_string();
	desc.m_AssetRootDirectory = root.c_str();
	REQUIRE(platform::CreatePlatformContext(desc, context) == platform::PlatformStatus::OK);

	platform::Asset asset;
	REQUIRE(platform::OpenAsset(context, "data/blob.bin", asset) == platform::PlatformStatus::OK);
	CHECK(asset.m_SizeBytes == 1000);

	u8 buffer[64] = {};
	u64 bytesRead = 0;
	CHECK(platform::ReadAsset(asset, 10, std::span<u8>(buffer, 20), bytesRead) == platform::PlatformStatus::OK);

	CHECK(bytesRead == 20);
	CHECK(std::memcmp(buffer, text.data() + 10, 20) == 0);

	// A read that crosses the end returns the part that exists.
	CHECK(platform::ReadAsset(asset, 990, std::span<u8>(buffer, 64), bytesRead) == platform::PlatformStatus::OK);

	CHECK(bytesRead == 10);
	CHECK(std::memcmp(buffer, text.data() + 990, 10) == 0);

	// A read at or past the end returns zero bytes and no error.
	CHECK(platform::ReadAsset(asset, 1000, std::span<u8>(buffer, 64), bytesRead) == platform::PlatformStatus::OK);

	CHECK(bytesRead == 0);

	// Reading backwards works (random access, no hidden position).
	CHECK(platform::ReadAsset(asset, 0, std::span<u8>(buffer, 5), bytesRead) == platform::PlatformStatus::OK);

	CHECK(bytesRead == 5);
	CHECK(std::memcmp(buffer, text.data(), 5) == 0);
	platform::CloseAsset(asset);
	CHECK(asset.m_Native == nullptr);

	CHECK(platform::OpenAsset(context, "data/missing.bin", asset) == platform::PlatformStatus::NOT_FOUND);

	// a folder
	CHECK(platform::OpenAsset(context, "data", asset) == platform::PlatformStatus::NOT_FOUND);

	CHECK(platform::OpenAsset(context, "../escape.bin", asset) == platform::PlatformStatus::INVALID_ARGUMENT);

	CHECK(platform::ReadAsset(asset, 0, std::span<u8>(buffer, 4), bytesRead) == platform::PlatformStatus::INVALID_ARGUMENT);

	std::vector<u8> bytes;
	CHECK(platform::ReadWholeAsset(context, "data/blob.bin", bytes) == platform::PlatformStatus::OK);

	REQUIRE(bytes.size() == 1000);
	CHECK(std::memcmp(bytes.data(), text.data(), 1000) == 0);
	CHECK(platform::ReadWholeAsset(context, "empty.bin", bytes) == platform::PlatformStatus::OK);
	CHECK(bytes.empty());
	CHECK(platform::ReadWholeAsset(context, "nothing.bin", bytes) == platform::PlatformStatus::NOT_FOUND);

	CHECK(bytes.empty());
	platform::DestroyPlatformContext(context);
}

#if PLATFORM_IS_WINDOWS
TEST_CASE("assets (Windows): a path that is not valid UTF-8 returns INVALID_ARGUMENT, not NOT_FOUND")
{
	TempFolder folder("platform_tests_windows_assets");
	platform::PlatformContext context;
	platform::PlatformDesc desc;
	const std::string root = folder.m_Path.generic_string();
	desc.m_AssetRootDirectory = root.c_str();
	REQUIRE(platform::CreatePlatformContext(desc, context) == platform::PlatformStatus::OK);

	platform::Asset asset;
	CHECK(platform::OpenAsset(context, "\xC3", asset) == platform::PlatformStatus::INVALID_ARGUMENT);
	platform::DestroyPlatformContext(context);
}
#endif

#if defined(__cpp_exceptions) && !defined(PRISMLAB_SANITIZE_BUILD)
TEST_CASE("ReadWholeAsset reports OUT_OF_MEMORY and closes the asset when the allocation fails")
{
	TempFolder folder("platform_tests_read_whole_asset_oom");
	constexpr u32 ASSET_BYTES = 4096; // Large enough to isolate the resize allocation from tiny helper allocations.
	const std::string text = MakePatternText(ASSET_BYTES);
	const std::string filePath = folder.Write("data/oom.bin", text);

	platform::PlatformContext context;
	platform::PlatformDesc desc;
	const std::string root = folder.m_Path.generic_string();
	desc.m_AssetRootDirectory = root.c_str();
	REQUIRE(platform::CreatePlatformContext(desc, context) == platform::PlatformStatus::OK);

	std::vector<u8> bytes = { 1, 2, 3 };
	platform::PlatformStatus status = platform::PlatformStatus::OK;

	{
		const ScopedAllocationFailure failAllocations(ASSET_BYTES);
		status = platform::ReadWholeAsset(context, "data/oom.bin", bytes);
	}

	CHECK(status == platform::PlatformStatus::OUT_OF_MEMORY);
	CHECK(bytes.empty());

	// Removing the file fails with a sharing violation on Windows if the file handle was leaked.
	std::error_code removeError;
	const bool removed = std::filesystem::remove(filePath, removeError);
	CHECK(removed);
	CHECK_FALSE(removeError);

	platform::DestroyPlatformContext(context);
}
#endif

TEST_CASE("virtual memory (desktop): reserve, commit, write, decommit, recommit reads zero, release")
{
	const u64 pageSize = platform::GetPageSize();
	REQUIRE(pageSize >= 4096);
	CHECK(platform::GetReservationGranularity() >= pageSize);

	platform::VirtualRegion region;
	const u64 reservedBytes = 64 * pageSize;
	REQUIRE(platform::ReserveAddressSpace(reservedBytes, region) == platform::PlatformStatus::OK);
	REQUIRE(region.m_Base != nullptr);
	CHECK(region.m_SizeBytes >= reservedBytes);
	void* originalBase = region.m_Base;
	CHECK(platform::ReserveAddressSpace(0, region) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK(platform::ReserveAddressSpace(pageSize, region) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK(region.m_Base == originalBase);

	// Invalid ranges are refused without touching the system.
	CHECK(platform::CommitPages(region, 1, pageSize) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK(platform::CommitPages(region, 0, pageSize + 1) == platform::PlatformStatus::INVALID_ARGUMENT);

	CHECK(platform::CommitPages(region, 0, 0) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK(platform::CommitPages(region, region.m_SizeBytes, pageSize) == platform::PlatformStatus::INVALID_ARGUMENT);

	REQUIRE(platform::CommitPages(region, 0, 4 * pageSize) == platform::PlatformStatus::OK);
	auto* bytes = static_cast<u8*>(region.m_Base);

	for (u64 i = 0; i < 4 * pageSize; i += 512)
	{
		CHECK(bytes[i] == 0); // committed memory starts as zero
		bytes[i] = static_cast<u8>(i / 512 + 1);
	}

	CHECK(bytes[4 * pageSize - 512] != 0);

	// Commit is idempotent for pages that are already committed.
	CHECK(platform::CommitPages(region, 0, pageSize) == platform::PlatformStatus::OK);
	CHECK(bytes[512] == 2);

	CHECK(platform::DecommitPages(region, 0, 4 * pageSize) == platform::PlatformStatus::OK);
	REQUIRE(platform::CommitPages(region, 0, 4 * pageSize) == platform::PlatformStatus::OK);
	CHECK(bytes[512] == 0); // decommit threw the contents away
	CHECK(bytes[4 * pageSize - 512] == 0);

	CHECK(platform::ReleaseAddressSpace(region) == platform::PlatformStatus::OK);
	CHECK(region.m_Base == nullptr);
	CHECK(platform::ReleaseAddressSpace(region) == platform::PlatformStatus::INVALID_ARGUMENT);
}

TEST_CASE("memory-mapped file (desktop): contents, empty file, missing file, directory")
{
	TempFolder folder("platform_tests_mapping");
	const std::string text = MakePatternText(5000);
	const std::string path = folder.Write("mapped.bin", text);
	const std::string emptyPath = folder.Write("empty.bin", "");

	platform::MappedFile file;
	REQUIRE(platform::MapFileReadOnly(path.c_str(), file) == platform::PlatformStatus::OK);
	REQUIRE(file.m_SizeBytes == 5000);
	CHECK(std::memcmp(file.m_Data, text.data(), 5000) == 0);
	const void* originalData = file.m_Data;
	CHECK(platform::MapFileReadOnly(path.c_str(), file) == platform::PlatformStatus::INVALID_ARGUMENT);
	CHECK(file.m_Data == originalData);
	CHECK(std::memcmp(file.m_Data, text.data(), 5000) == 0);
	platform::UnmapFile(file);
	CHECK(file.m_Data == nullptr);

	REQUIRE(platform::MapFileReadOnly(emptyPath.c_str(), file) == platform::PlatformStatus::OK);
	CHECK(file.m_SizeBytes == 0);
	CHECK(file.m_Data == nullptr);
	platform::UnmapFile(file);

	const std::string missing = (folder.m_Path / "missing.bin").generic_string();
	CHECK(platform::MapFileReadOnly(missing.c_str(), file) == platform::PlatformStatus::NOT_FOUND);
	CHECK(platform::MapFileReadOnly(nullptr, file) == platform::PlatformStatus::INVALID_ARGUMENT);
}

TEST_CASE("thread roles (desktop): applying a role never crashes and never reports a wrong-argument error")
{
	platform::PlatformContext context;
	REQUIRE(platform::CreatePlatformContext(platform::PlatformDesc{}, context) == platform::PlatformStatus::OK);

	// Run on a fresh thread so the test runner's own thread keeps its priority.
	std::vector<platform::PlatformStatus> results;
	platform::PlatformStatus nameStatus = platform::PlatformStatus::OK;
	std::thread worker
	(
		[&]()
		{
			for (u32 role = 0; role < static_cast<u32>(platform::ThreadRole::THREAD_ROLE_COUNT); ++role)
			{
				results.push_back(platform::ApplyThreadRole(context, static_cast<platform::ThreadRole>(role)));
			}

			platform::ApplyJobWorkerRoleCallback(&context, 0);
			// A name longer than the platform keeps is cut, not refused.
			const std::string longName(100, 'n');
			nameStatus = platform::SetCurrentThreadName(longName.c_str());
		}
	);

	worker.join();
	CHECK(nameStatus != platform::PlatformStatus::INVALID_ARGUMENT);
	REQUIRE(results.size() == static_cast<std::size_t>(platform::ThreadRole::THREAD_ROLE_COUNT));

	for (const platform::PlatformStatus status : results)
	{
		// OK, or PERMISSION_DENIED where the system refuses a raised priority (Linux without privileges).
		CHECK((status == platform::PlatformStatus::OK ||
			status == platform::PlatformStatus::PERMISSION_DENIED));
	}

	CHECK
	(
		platform::ApplyThreadRole(context, platform::ThreadRole::THREAD_ROLE_COUNT) ==
		platform::PlatformStatus::INVALID_ARGUMENT
	);

	// The callback registered the worker thread for the hint session (the thread id is non-zero on desktop).
	CHECK(context.m_HintThreadCount.load() == 1);
	// No hint session outside Android.
	CHECK
	(
		platform::CreateFrameHintSession(context, platform::GetFrameTargetNanoseconds(60.0f)) ==
		platform::PlatformStatus::NOT_SUPPORTED
	);

	CHECK(platform::ReportFrameDuration(context, 16000000) == platform::PlatformStatus::NOT_SUPPORTED);

	platform::DestroyPlatformContext(context);
}

TEST_CASE("hint thread registry: the same thread twice counts once; the table has a limit")
{
	platform::PlatformContext context;
	CHECK(platform::RegisterHintThread(context) == platform::PlatformStatus::OK);
	CHECK(platform::RegisterHintThread(context) == platform::PlatformStatus::OK);
	CHECK(context.m_HintThreadCount.load() == 1);

	// All threads are alive at the same time before any registers, so no operating system thread id is reused.
	constexpr u32 THREAD_COUNT = platform::HINT_THREAD_CAPACITY + 8;
	std::atomic<u32> arrivedCount{ 0 };
	std::vector<std::thread> threads;

	for (u32 i = 0; i < THREAD_COUNT; ++i)
	{
		threads.emplace_back
		(
			[&context, &arrivedCount]()
			{
				arrivedCount.fetch_add(1);

				while (arrivedCount.load() < THREAD_COUNT)
				{
					std::this_thread::yield();
				}

				// Ignored on purpose: the threads past the capacity are refused; the count below checks the outcome.
				MARK_UNUSED(platform::RegisterHintThread(context));
			}
		);
	}

	for (std::thread& thread : threads)
	{
		thread.join();
	}

	CHECK(context.m_HintThreadCount.load() == platform::HINT_THREAD_CAPACITY);
}

TEST_CASE("CPU topology (desktop): either not supported or a consistent split")
{
	platform::CPUTopology topology;
	const platform::PlatformStatus status = platform::QueryCPUTopology(topology);
	CHECK((status == platform::PlatformStatus::OK || status == platform::PlatformStatus::NOT_SUPPORTED));

	if (status == platform::PlatformStatus::OK)
	{
		CHECK(topology.m_CoreCount >= 1);
		CHECK(topology.m_PerformanceMask != 0);
		CHECK((topology.m_PerformanceMask & topology.m_EfficiencyMask) == 0);
	}
}

namespace
{
	struct ThermalCallbackCounter
	{
		u32 m_CallCount = 0;
		platform::ThermalState m_LastState;
	};

	void CountThermalCallback(void* userData, const platform::ThermalState& state)
	{
		auto* counter = static_cast<ThermalCallbackCounter*>(userData);
		++counter->m_CallCount;
		counter->m_LastState = state;
	}
} // namespace

TEST_CASE("thermal poll (desktop): fills the power fields; the callback fires on the first poll only")
{
	ThermalCallbackCounter counter;
	platform::PlatformDesc desc;
	desc.m_ThermalChangedCallback = CountThermalCallback;
	desc.m_ThermalChangedUserData = &counter;
	platform::PlatformContext context;
	REQUIRE(platform::CreatePlatformContext(desc, context) == platform::PlatformStatus::OK);

	platform::ThermalState state;
	const platform::PlatformStatus status = platform::PollThermalState(context, state);
#if PLATFORM_IS_WINDOWS
	REQUIRE(status == platform::PlatformStatus::OK);
	CHECK(state.m_Level == platform::ThermalLevel::UNKNOWN); // Windows gives no thermal level
	CHECK(state.m_BatteryPercent >= -1);
	CHECK(state.m_BatteryPercent <= 100);
	// The first poll differs from the initial state only if the power mode differs from the defaults (AC power, no saver).
	const u32 callsAfterFirstPoll = counter.m_CallCount;
	CHECK(callsAfterFirstPoll <= 1);
	CHECK(platform::PollThermalState(context, state) == platform::PlatformStatus::OK);
	CHECK(counter.m_CallCount == callsAfterFirstPoll); // nothing changed between two polls
#else
	CHECK((status == platform::PlatformStatus::OK || status == platform::PlatformStatus::NOT_SUPPORTED));
#endif
	platform::DestroyPlatformContext(context);
}

#if PLATFORM_IS_WINDOWS
TEST_CASE("thread names (Windows): a long name is cut between characters")
{
	using GetThreadDescriptionFunction = HRESULT(WINAPI*)(HANDLE, PWSTR*);
	const GetThreadDescriptionFunction getThreadDescription = reinterpret_cast<GetThreadDescriptionFunction>
	(
		reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"))
	);

	if (getThreadDescription == nullptr)
	{
		MESSAGE("skipped: this Windows has no thread descriptions");
		engine::test::MarkTestSkipped();

		return;
	}

	// 62 letters, then a character of two UTF-16 units: only its first half would fit in the 63 units kept.
	const std::string name = std::string(62, 'n') + "\xF0\x9F\x98\x80" + std::string(37, 'n');
	std::wstring readBack;
	std::thread worker
	(
		[&name, &readBack, getThreadDescription]
		{
			if (platform::SetCurrentThreadName(name.c_str()) == platform::PlatformStatus::OK)
			{
				PWSTR description = nullptr;

				if (SUCCEEDED(getThreadDescription(GetCurrentThread(), &description)))
				{
					readBack = description;
					LocalFree(description);
				}
			}
		}
	);

	worker.join();
	CHECK(readBack == std::wstring(62, L'n'));
}
#endif

TEST_CASE("trace markers (desktop): callable from any thread, no tracer needed")
{
	// The markers have no result to check: what can fail is a crash or a hang, so every thread must come back from
	// them.
	constexpr u32 TRACE_THREAD_COUNT = 4;
	std::atomic<u32> finishedCount{ 0 };
	std::vector<std::thread> workers;

	for (u32 i = 0; i < TRACE_THREAD_COUNT; ++i)
	{
		workers.emplace_back
		(
			[&finishedCount]
			{
				platform::TraceBegin("platform_test_section");
				platform::TraceBeginAsync("platform_test_async", 1);
				platform::TraceCounter("platform_test_counter", 42);
				platform::TraceEndAsync("platform_test_async", 1);
				platform::TraceEnd();
				finishedCount.fetch_add(1);
			}
		);
	}

	for (std::thread& worker : workers)
	{
		worker.join();
	}

	CHECK(finishedCount.load() == TRACE_THREAD_COUNT);
}

#endif // !PLATFORM_IS_MOBILE
