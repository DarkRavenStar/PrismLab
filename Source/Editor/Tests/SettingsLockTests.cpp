// Source/Editor/Tests/SettingsLockTests.cpp
// Two running editors that save the settings file at the same moment (editor::SaveSettingsOfRun, platform::FileLock).

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

#include "doctest/doctest.h"

#include "Editor/NodeSettingsInspector.h"
#include "Editor/Settings.h"
#include "Jobs/JobSystem.h"
#include "Platform/FileLock.h"
#include "Reflect/Registry.h"

namespace
{
	// Longer than a save takes that waits for nobody.
	constexpr std::chrono::milliseconds TIME_OF_A_SAVE{ 200 };

	const reflect::Registry& SettingsRegistry()
	{
		static const reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			editor::RegisterEditorReflection(created);
			std::string errors;
			REQUIRE_MESSAGE(reflect::FinalizeRegistry(created, &errors), errors);

			return created;
		}();

		return registry;
	}

	std::string MakeSettingsPath()
	{
		const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();

		return "settings_lock_test_" + std::to_string(ticks) + ".json";
	}

	editor::UserSettings LoadSettings(const std::string& path)
	{
		editor::UserSettings settings;
		REQUIRE(editor::LoadSettingsFile(SettingsRegistry(), path.c_str(), settings) == editor::SettingsLoadStatus::LOADED);

		return settings;
	}
} // namespace

// The other copy has read the file and not written it yet when this one saves.
TEST_CASE("TwoCopiesThatSaveAtTheSameMomentKeepEachOthersSettings")
{
	const std::string path = MakeSettingsPath();
	REQUIRE(editor::SaveSettingsFile(SettingsRegistry(), path.c_str(), {}));
	editor::UserSettings known = LoadSettings(path);
	editor::UserSettings current = known;
	current.m_ShowGrid = !known.m_ShowGrid;

	platform::FileLock lock = platform::AcquireFileLock(path, 0);
	REQUIRE(platform::IsFileLockHeld(lock));
	editor::UserSettings other = LoadSettings(path);
	other.m_ShowTooltips = !known.m_ShowTooltips;
	const bool startTooltips = known.m_ShowTooltips;
	const bool startGrid = known.m_ShowGrid;

	jobs::JobSystem system(2);
	jobs::Counter saved;
	bool isSaved = false;
	jobs::Submit
	(
		system,
		"save the settings",
		&saved,
		[&] { isSaved = editor::SaveSettingsOfRun(SettingsRegistry(), path.c_str(), current, known); }
	);

	std::this_thread::sleep_for(TIME_OF_A_SAVE);
	CHECK(!jobs::IsCounterDone(saved)); // it waits for the lock
	CHECK(editor::SaveSettingsFile(SettingsRegistry(), path.c_str(), other));
	platform::ReleaseFileLock(lock);
	jobs::Wait(system, saved);
	CHECK(isSaved);

	const editor::UserSettings result = LoadSettings(path);
	CHECK(result.m_ShowGrid == !startGrid);
	CHECK(result.m_ShowTooltips == !startTooltips);
	CHECK(!std::filesystem::exists(path + ".lock"));
	std::filesystem::remove(path);
}

// A copy that hangs while it holds the lock does not keep this one from ending.
TEST_CASE("SettingsAreSavedWithoutALockThatNobodyReleases")
{
	const std::string path = MakeSettingsPath();
	REQUIRE(editor::SaveSettingsFile(SettingsRegistry(), path.c_str(), {}));
	editor::UserSettings known = LoadSettings(path);
	editor::UserSettings current = known;
	current.m_ShowGrid = !known.m_ShowGrid;
	const bool wantedGrid = current.m_ShowGrid;
	platform::FileLock lock = platform::AcquireFileLock(path, 0);
	REQUIRE(platform::IsFileLockHeld(lock));
	CHECK(editor::SaveSettingsOfRun(SettingsRegistry(), path.c_str(), current, known));
	platform::ReleaseFileLock(lock);
	CHECK(LoadSettings(path).m_ShowGrid == wantedGrid);
	std::filesystem::remove(path);
}
