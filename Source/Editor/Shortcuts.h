// Source/Editor/Shortcuts.h
// The "Keyboard shortcuts" window (F1): a table of the keys and mouse gestures the editor reacts to.
// Commands that have a shortcut are listed from the command table (CommandPalette.cpp). Gestures that are not commands, such as
// dragging in the graph or Escape in a popup, are listed by GestureShortcutRows(); add a row for one in Shortcuts.cpp.

#pragma once

#include <span>
#include <string_view>

#include "Platform/PlatformConfig.h"

namespace editor
{
	// One line of the table. The text views must stay valid for every call that receives the row.
	struct ShortcutRow
	{
		std::string_view m_Area; // heading the row is listed under, e.g. "Graph"
		std::string_view m_Keys; // key or gesture as shown, e.g. "Ctrl+P"
		std::string_view m_Action; // what it does, e.g. "Command palette"
	};

	// Desktop window systems close a window with this shortcut; phones have none.
	inline constexpr const char* QUIT_SHORTCUT = PLATFORM_IS_MOBILE ? "" : "Alt+F4";

	// The gestures that are not commands (mouse and panel keys). The text is static, so the rows are valid for the whole run.
	std::span<const ShortcutRow> GestureShortcutRows();

	inline constexpr const char* SHORTCUTS_WINDOW_NAME = "Keyboard shortcuts";

	// Draws the window and sets isOpen to false when the user closes it (close button, or Escape while it has focus).
	// Rows with the same m_Area must be next to each other: a new heading is drawn each time the area changes.
	// The row text only has to stay valid during the call.
	void DrawShortcutsWindow(bool& isOpen, std::span<const ShortcutRow> rows);
} // namespace editor
