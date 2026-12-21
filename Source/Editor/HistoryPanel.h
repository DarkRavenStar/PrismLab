// Source/Editor/HistoryPanel.h
// The History panel: the document's undo tree drawn the way Vim's undotree plugin draws it. Newest state at the top, one
// column per branch with a line to the parent, a filled dot for the current state, "saved" on the saved one. A click on
// a row jumps to that state; the buttons are Undo, Redo, Earlier (Vim's g-) and Later (g+).
// The rows come from undo::RefreshHistoryRows (a pure function over the history tables, kept until they
// change); this file only draws the visible ones with ImGui and reports what was clicked.
// Who calls it: Workspace.cpp (the "History" window).

#pragma once

#include "Core/BasicTypes.h"

namespace undo
{
	struct HistoryLayout;
	struct UndoHistory;
} // namespace undo

namespace ui
{
	struct WidgetTable;
} // namespace ui

namespace editor
{
	enum class HistoryAction : u8
	{
		NONE,
		JUMP, // to HistoryPanelResult::m_Step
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

	// Draws the panel's content inside the current ImGui window. `layout` keeps the rows between frames (it belongs to
	// this panel; it follows whatever history it is given). `widgets` (null: none) records the buttons and rows as
	// "HistoryPanel/<ImGui call>/<label>" (UI/WidgetTable.h).
	HistoryPanelResult DrawHistoryPanel
	(
		const undo::UndoHistory& history,
		undo::HistoryLayout& layout,
		ui::WidgetTable* widgets
	);
} // namespace editor
