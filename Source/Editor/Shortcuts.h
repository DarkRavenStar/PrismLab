// Source/Editor/Shortcuts.h
// The "Keyboard shortcuts" window (F1) lists command shortcuts and input bindings handled outside the command table,
// such as mouse gestures and keys in the canvas, Outliner, viewer and popups.
//
// A new key or gesture gets its row in Shortcuts.cpp; a new command with a shortcut appears by itself.

#pragma once

#include <span>
#include <string_view>

namespace editor
{
	// One input binding. The caller must keep the text referenced by its views alive.
	struct ShortcutRow
	{
		std::string_view m_Area; // the heading the row stands under
		std::string_view m_Keys; // "" for a command without a shortcut
		std::string_view m_Action;
	};

	// Returns bindings handled outside the command table; their text has static lifetime.
	std::span<const ShortcutRow> GestureShortcutRows();

	// Draws the window; rows for each area must be adjacent, and their text must remain alive during the call.
	// Closing the window with its button or Escape while focused sets isOpen to false.
	void DrawShortcutsWindow(bool& isOpen, std::span<const ShortcutRow> rows);
} // namespace editor
