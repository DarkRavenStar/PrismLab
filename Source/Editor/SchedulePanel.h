// Source/Editor/SchedulePanel.h
// The "entity store Schedule" dock panel: what the entity store schedule is and what it cost, so you can see where the frame time goes.
//   Systems   every system per stage with its read / write access per component, and the time of the last frame plus
//             min / avg / max over the last SCHEDULE_HISTORY_FRAMES frames.
//   Access    the same access as a matrix: one row per system, one column per component or singleton, R / W / RW cells.
//   Timeline  the last frame as lanes, one per job-system thread, one bar per system (which systems ran side by side),
//             and the dependency list (which system waited for which, and why).
//   History   the frame time of the last frames as a plot with min / avg / max.
// Paradigm: DOD. The panel is a table of plain rows (SchedulePanelSystemRow, entities::AccessRow, entities::SystemDependency, a ring of
// per-frame milliseconds) rebuilt from entities::Schedule; Draw only reads them. The panel never starts a thread.
// Cost: while the window is hidden the schedule's span capture is off and the panel reads nothing. While it is shown, the schedule
// takes two timestamps per system run (entities::Schedule::SetSpanCapture) and the panel copies one number per system per frame.
// USAGE: `editor::SchedulePanel panel;` then once per frame between NewFrame and Render
// `editor::DrawSchedulePanel(panel, schedule);` with the schedule of the running world (null = nothing to show).
#pragma once

#include <array>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Entities/Schedule.h"
#include "Entities/ScheduleRows.h"

namespace editor
{
	constexpr u32 SCHEDULE_HISTORY_FRAMES = 120; // frames kept in the ring (two seconds at 60 frames per second)

	// One system as the panel lists it (static between rebuilds of the schedule).
	struct SchedulePanelSystemRow
	{
		u16 m_System = 0; // entities::SystemInfo::m_Id
		u16 m_Stage = 0;
		std::string m_Name; // short name (the text after the last "::")
		std::string m_Reads; // "Position, Velocity"
		std::string m_Writes;
	};

	// One column of the access matrix: a component or singleton that some system touches.
	struct SchedulePanelAccessColumn
	{
		bool m_IsSingleton = false;
		u16 m_TypeIndex = 0; // entities::AccessRow::m_TypeIndex
		std::string m_Label; // "Position", "singleton FrameTime"
	};

	// One cell of the access matrix: what a system does with the type of a column.
	enum class ScheduleAccess : u8
	{
		NONE,
		READ,
		WRITE,
		READ_WRITE,
	};

	struct SchedulePanel
	{
		// Rebuilt when the schedule was built again or is another one (entities::Schedule::BuildNumber), or has more systems.
		std::vector<SchedulePanelSystemRow> m_Systems;
		std::vector<entities::AccessRow> m_AccessRows;
		std::vector<entities::SystemDependency> m_Dependencies;
		std::vector<std::string> m_StageNames;
		// Derived from the rows above by BuildScheduleLookups.
		std::vector<SchedulePanelAccessColumn> m_AccessColumns; // in the order m_AccessRows first names the types
		// m_Systems.size() rows of m_AccessColumns.size() cells: row r belongs to m_Systems[r].
		std::vector<ScheduleAccess> m_AccessCells;
		std::vector<u32> m_RowOfSystem; // by entities::SystemInfo::m_Id: the index in m_Systems
		u64 m_BuiltNumber = 0; // entities::Schedule::BuildNumber() the rows were made from, 0 = no rows yet
		u32 m_BuiltSystemCount = 0; // systems can be registered after a refresh of a schedule that was never built

		// Frame history, a ring. m_SystemMs holds SCHEDULE_HISTORY_FRAMES rows of m_Systems.size() values.
		std::array<f32, SCHEDULE_HISTORY_FRAMES> m_FrameMs{};
		std::vector<f32> m_SystemMs;
		u32 m_HistoryCount = 0; // valid frames, at most SCHEDULE_HISTORY_FRAMES
		u32 m_HistoryNext = 0; // ring slot the next frame goes to
		u64 m_LastFrameIndex = ~0ull; // entities::Schedule::FrameIndex() of the newest sample

		i32 m_StartupTab =
			-1; // tab to select on the first drawn frame (0 Systems, 1 Access, 2 Timeline, 3 History), -1 = none
		bool m_IsVisible = false; // the window was drawn open last frame (span capture follows it)
	};

	// Draws the window. `schedule` null = the scene has no entity store world (the window says so).
	void DrawSchedulePanel(SchedulePanel& panel, entities::Schedule* schedule);

	// The history numbers of one series (pure functions over the ring, used by the panel and by tests).
	struct ScheduleSeriesSummary
	{
		f32 m_Min = 0.0f;
		f32 m_Avg = 0.0f;
		f32 m_Max = 0.0f;
	};
	ScheduleSeriesSummary FrameMsStats(const SchedulePanel& panel);
	ScheduleSeriesSummary SystemMsStats(const SchedulePanel& panel, u32 systemIndex);

	// Takes the schedule's numbers of the frame that just ran into the ring (call at most once per frame; the draw does it).
	void SampleSchedule(SchedulePanel& panel, const entities::Schedule& schedule);
	// Rebuilds the row tables, and starts a new history, when the schedule was built again or is another one.
	void RefreshScheduleRows(SchedulePanel& panel, const entities::Schedule& schedule);
	// Fills the access matrix and the row lookup from m_Systems and m_AccessRows (RefreshScheduleRows does it).
	void BuildScheduleLookups(SchedulePanel& panel);
	// The short name of the system with this id, "?" when the panel has no row for it.
	const char* ScheduleSystemName(const SchedulePanel& panel, u32 systemId);
} // namespace editor
