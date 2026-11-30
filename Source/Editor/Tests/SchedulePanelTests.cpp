// Source/Editor/Tests/SchedulePanelTests.cpp
// The entity store Schedule panel without a window: its access matrix and system name lookup, built from hand-written rows, and
// its refresh from a schedule that was built again or replaced.
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Entities/EntityComponentStore.h"
#include "Entities/SystemRaw.h"
#include "Editor/SchedulePanel.h"
#include "Jobs/JobSystem.h"

using editor::ScheduleAccess;

namespace
{
	void RunNothingChunk(entities::SystemRunState&)
	{
	}

	// Two systems that declare no access and do nothing.
	void RegisterIdleSystems(entities::Schedule& schedule)
	{
		for (const char* name : { "First", "Second" })
		{
			entities::RawSystemDesc desc;
			desc.m_Desc.m_Name = name;
			desc.m_RunChunk = &RunNothingChunk;
			entities::AddSystemRaw(schedule, desc);
		}
	}
} // namespace

TEST_CASE("SchedulePanelRefreshesForARebuiltOrReplacedSchedule")
{
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	entities::EntityComponentStore core(jobs);
	entities::Schedule schedule(core);
	RegisterIdleSystems(schedule);
	REQUIRE(schedule.Build());

	editor::SchedulePanel panel;
	editor::RefreshScheduleRows(panel, schedule);
	REQUIRE(panel.m_Systems.size() == 2);
	// A changed name shows whether the rows were made again.
	panel.m_Systems[0].m_Name = "stale";

	// Build has nothing to do, so the rows stay.
	const u64 firstNumber = schedule.BuildNumber();
	REQUIRE(schedule.Build());
	CHECK(schedule.BuildNumber() == firstNumber);
	editor::RefreshScheduleRows(panel, schedule);
	CHECK(panel.m_Systems[0].m_Name == "stale");

	// Built again, with the same systems and nodes.
	const u32 nodeCount = schedule.NodeCount();
	schedule.RequestRebuild();
	REQUIRE(schedule.Build());
	CHECK(schedule.NodeCount() == nodeCount);
	CHECK(schedule.BuildNumber() != firstNumber);
	editor::RefreshScheduleRows(panel, schedule);
	REQUIRE(panel.m_Systems.size() == 2);
	CHECK(panel.m_Systems[0].m_Name == "First");

	// Another schedule of the same shape.
	panel.m_Systems[0].m_Name = "stale";
	entities::Schedule replacement(core);
	RegisterIdleSystems(replacement);
	REQUIRE(replacement.Build());
	CHECK(replacement.NodeCount() == nodeCount);
	CHECK(replacement.BuildNumber() != schedule.BuildNumber());
	editor::RefreshScheduleRows(panel, replacement);
	REQUIRE(panel.m_Systems.size() == 2);
	CHECK(panel.m_Systems[0].m_Name == "First");

	// Schedules that were never built differ too.
	const entities::Schedule unbuilt(core);
	const entities::Schedule alsoUnbuilt(core);
	CHECK(unbuilt.BuildNumber() != alsoUnbuilt.BuildNumber());
}

TEST_CASE("SchedulePanelBuildsTheAccessMatrixAndTheNames")
{
	editor::SchedulePanel panel;
	// Rows in stage order, so the row of a system is not its id.
	panel.m_Systems =
	{
		{
			.m_System = 2,
			.m_Stage = 0,
			.m_Name = "Spawn",
			.m_Reads = {},
			.m_Writes = {},
		},
		{
			.m_System = 0,
			.m_Stage = 1,
			.m_Name = "Move",
			.m_Reads = {},
			.m_Writes = {},
		},
		{
			.m_System = 1,
			.m_Stage = 1,
			.m_Name = "Draw",
			.m_Reads = {},
			.m_Writes = {},
		},
	};
	// Component 3 and singleton 3 are two columns: the index alone does not name a type.
	panel.m_AccessRows =
	{
		{
			.m_System = 0,
			.m_TypeIndex = 3,
			.m_IsRead = true,
			.m_IsWrite = true,
			.m_Name = "Position",
		},
		{
			.m_System = 0,
			.m_IsSingleton = true,
			.m_TypeIndex = 3,
			.m_IsRead = true,
			.m_Name = "FrameTime",
		},
		{
			.m_System = 1,
			.m_TypeIndex = 3,
			.m_IsRead = true,
			.m_Name = "Position",
		},
		{
			.m_System = 2,
			.m_TypeIndex = 5,
			.m_IsWrite = true,
			.m_Name = "Velocity",
		},
	};

	editor::BuildScheduleLookups(panel);

	REQUIRE(panel.m_AccessColumns.size() == 3);
	CHECK(panel.m_AccessColumns[0].m_Label == "Position");
	CHECK(panel.m_AccessColumns[1].m_Label == "singleton FrameTime");
	CHECK(panel.m_AccessColumns[2].m_Label == "Velocity");
	const std::vector<ScheduleAccess> expected =
	{
		ScheduleAccess::NONE, ScheduleAccess::NONE, ScheduleAccess::WRITE, // Spawn
		ScheduleAccess::READ_WRITE, ScheduleAccess::READ, ScheduleAccess::NONE, // Move
		ScheduleAccess::READ, ScheduleAccess::NONE, ScheduleAccess::NONE, // Draw
	};
	CHECK((panel.m_AccessCells == expected));
	CHECK(std::string(editor::ScheduleSystemName(panel, 0)) == "Move");
	CHECK(std::string(editor::ScheduleSystemName(panel, 2)) == "Spawn");
	CHECK(std::string(editor::ScheduleSystemName(panel, 7)) == "?");

	// A new shape replaces the matrix.
	panel.m_Systems.resize(1);
	panel.m_AccessRows.clear();
	editor::BuildScheduleLookups(panel);
	CHECK(panel.m_AccessColumns.empty());
	CHECK(panel.m_AccessCells.empty());
	CHECK(std::string(editor::ScheduleSystemName(panel, 0)) == "?");
}
