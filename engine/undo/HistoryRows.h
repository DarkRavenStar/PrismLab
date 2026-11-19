// engine/undo/HistoryRows.h
// The rows a history panel draws (the layout of Vim's undotree plugin): newest state at the top, one column per branch,
// each row knowing the column of its parent so a line can join them.
// Paradigm: DOD. One pure function from the history tables to a row table; the panel only draws the rows.
//
//   column:  0   1
//            *   .     [4] Connect          (current)    <- second branch made from 2: a new column
//            |   *     [3] Edit Roughness
//            *---'     [2] Move
//            *         [1] Add node
//            *         [0] Original
//
// Rule: the oldest child of a step continues the step's column; every later branch opens the next free column.
// Who calls it: the editor's History panel (source/editor/HistoryPanel.cpp), the tests.
#pragma once

#include <vector>

#include <undo/UndoHistory.h>

namespace undo
{
struct HistoryRow
{
    u32 m_Step = 0;
    u32 m_Column = 0;
    u32 m_ParentColumn = 0;  // column of m_Steps[m_Step].m_Parent (the root has its own column)
    bool m_IsCurrent = false;
    bool m_IsSaved = false;
    bool m_IsOnCurrentPath = false;  // the step is the current state or one of its ancestors (applied)
};

// Fills `rows` newest step first and returns the number of columns used.
u32 BuildHistoryRows(const UndoHistory& history, std::vector<HistoryRow>& rows);
}  // namespace undo
