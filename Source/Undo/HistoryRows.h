// Source/Undo/HistoryRows.h
// The rows a history panel draws (the layout of Vim's undotree plugin): newest state at the top, one column per branch,
// each row knowing the column of its parent so a line can join them.
// One pure function from the history tables to a row table; the panel only draws the rows.
//
//   column:  0   1
//            *   .     [4] Connect          (current)    <- second branch made from 2: a new column
//            |   *     [3] Edit Roughness
//            *---'     [2] Move
//            *         [1] Add node
//            *         [0] Original
//
// Rule: the oldest child of a step continues the step's column; every later branch opens the next free column.
// Who calls it: the editor's History panel (Source/Editor/HistoryPanel.cpp), the tests.

#pragma once

#include <vector>

#include "Undo/UndoHistory.h"

namespace undo
{
	struct HistoryRow
	{
		u32 m_Step = 0;
		u32 m_Column = 0;
		u32 m_ParentColumn = 0; // column of m_Steps[m_Step].m_Parent (the root has its own column)
		bool m_IsCurrent = false;
		bool m_IsSaved = false;
		// the step is the current state or one of its ancestors (applied)
		bool m_IsOnCurrentPath = false;
		// a child of the step (its oldest) is drawn in the same column
		bool m_IsColumnContinued = false;
	};

	// The rows of a history kept from call to call, with what they were built from (RefreshHistoryRows).
	struct HistoryLayout
	{
		std::vector<HistoryRow> m_Rows; // newest step first: step s is row m_Rows.size() - 1 - s
		// m_Parents[s]: UndoStep::m_Parent of step s when the rows were built
		std::vector<u32> m_Parents;
		u32 m_Current = NO_STEP;
		u32 m_Saved = NO_STEP;
		u32 m_ColumnCount = 0;
		// The rows moved in the frame after the mouse button that is down now went down (HasOnlyNewSteps, HistoryPanel.cpp).
		bool m_HaveRowsMovedUnderPress = false;
		// The highlighted row at that press.
		u32 m_CurrentAtPress = NO_STEP;
	};

	// Fills `rows` newest step first and returns the number of columns used. Reuses the storage of `rows`.
	u32 BuildHistoryRows(const UndoHistory& history, std::vector<HistoryRow>& rows);

	// Builds layout.m_Rows again when the parent of a step, the number of steps, the current state or the saved state is
	// not what they were built from: nothing else changes a row. True when it built them. Compares in place and reuses
	// the storage, so a call without a change allocates nothing.
	bool RefreshHistoryRows(const UndoHistory& history, HistoryLayout& layout);

	// True when `history` only got new steps since layout.m_Rows were built: every row still names its own step.
	bool HasOnlyNewSteps(const UndoHistory& history, const HistoryLayout& layout);
} // namespace undo
