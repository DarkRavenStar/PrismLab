// Source/Editor/Tests/SchedulePanelTests.cpp
// The entity store Schedule panel's access matrix and system name lookup, built from hand-written rows (no entity store world, no window).
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Editor/SchedulePanel.h"

using editor::ScheduleAccess;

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
