// source/editor/HistoryPanel.h
// The History panel: the document's undo tree drawn the way Vim's undotree plugin draws it. Newest state at the top, one
// column per branch with a line to the parent, a filled dot for the current state, "saved" on the saved one. A click on
// a row jumps to that state; the buttons are Undo, Redo, Earlier (Vim's g-) and Later (g+).
// Paradigm: DOD. The rows come from undo::BuildHistoryRows (a pure function over the history tables); this file only
// draws them with ImGui and reports what was clicked.
// Who calls it: Workspace.cpp (the "History" window).
#pragma once

#include <core/BasicTypes.h>

namespace undo
{
struct UndoHistory;
}  // namespace undo

namespace editor
{
enum class HistoryAction : u8
{
    NONE,
    JUMP,  // to HistoryPanelResult::m_Step
    UNDO,
    REDO,
    EARLIER,
    LATER,
};

struct HistoryPanelResult
{
    HistoryAction m_Action = HistoryAction::NONE;
    u32 m_Step = 0;
};

// Draws the panel's content inside the current ImGui window.
HistoryPanelResult DrawHistoryPanel(const undo::UndoHistory& history);
}  // namespace editor
