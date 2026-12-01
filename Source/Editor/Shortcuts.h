// Source/Editor/Shortcuts.h
// The "Keyboard shortcuts" window (F1) and its rows: the bindings that are no command (canvas, Outliner, viewer and
// popup keys and mouse gestures). The commands' own shortcuts come from the command table (Workspace.h).
// Paradigm: DOD (a constant table of rows and free functions).
//
// A new key or gesture gets its row in Shortcuts.cpp; a new command with a shortcut appears by itself.
#pragma once

#include <span>
#include <string_view>

namespace editor
{
	// One binding. The views point at constant text.
	struct ShortcutRow
	{
		std::string_view m_Area; // the heading the row stands under
		std::string_view m_Keys; // "" for a command without a shortcut
		std::string_view m_Action;
	};

	// The bindings that are no command's shortcut.
	std::span<const ShortcutRow> GestureShortcutRows();
	// The window; call it while `isOpen`, which turns false when it is closed (its button, or Escape while it has the
	// focus). Rows of one area must stand next to each other.
	void DrawShortcutsWindow(bool& isOpen, std::span<const ShortcutRow> rows);
} // namespace editor
