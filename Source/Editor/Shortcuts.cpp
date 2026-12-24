// Source/Editor/Shortcuts.cpp

#include "Editor/Shortcuts.h"

#include <algorithm>

#include "imgui.h"

#include "imgui_internal.h"

#include "UI/FingerScroll.h"
#include "UI/Theme.h"

namespace
{
	constexpr float WINDOW_WIDTH = 620.0f;
	constexpr float WINDOW_HEIGHT = 560.0f;
	constexpr float KEYS_COLUMN_WIDTH = 240.0f;

	constexpr editor::ShortcutRow GESTURE_ROWS[] =
	{
		{
			.m_Area = "General",
			.m_Keys = "Ctrl+P",
			.m_Action = "Command palette",
		},
		{
			.m_Area = "General",
			.m_Keys = "Ctrl+Y",
			.m_Action = "Redo",
		},
#if !PLATFORM_IS_MOBILE
		{
			.m_Area = "General",
			.m_Keys = editor::QUIT_SHORTCUT,
			.m_Action = "Quit",
		},
#endif
		{
			.m_Area = "General",
			.m_Keys = "Up, Down, Enter",
			.m_Action = "Choose and run in a search popup",
		},
		{
			.m_Area = "General",
			.m_Keys = "Escape",
			.m_Action = "Close a popup",
		},
		{
			.m_Area = "General",
			.m_Keys = "Shift+drag a number",
			.m_Action = "Change it in ten times finer steps",
		},
		{
			.m_Area = "General",
			.m_Keys = "Double-click a number",
			.m_Action = "Type its value",
		},
		{
			.m_Area = "General",
			.m_Keys = "Ctrl+click a slider",
			.m_Action = "Type its value",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Ctrl+A",
			.m_Action = "Select all",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Alt+A",
			.m_Action = "Clear the selection",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Delete",
			.m_Action = "Delete the selected link, frames or nodes",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Ctrl+Backspace",
			.m_Action = "Delete and reconnect, like Ctrl+Delete",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Ctrl+D",
			.m_Action = "Duplicate the selected nodes",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Middle drag, Space+drag, right drag",
			.m_Action = "Pan the view",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Wheel",
			.m_Action = "Zoom",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Two-finger scroll",
			.m_Action = "Pan the view",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Touchpad pinch",
			.m_Action = "Zoom around the pointer",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Click or drag the minimap",
			.m_Action = "Move the view",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Click",
			.m_Action = "Select a node, a frame or a link",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Shift+click",
			.m_Action = "Add a node to the selection",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Ctrl+click",
			.m_Action = "Add or remove a node",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Ctrl+Shift+click",
			.m_Action = "Preview a node",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Drag empty space",
			.m_Action = "Box select",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Shift, Ctrl or Alt+box",
			.m_Action = "Add to, invert or remove from the selection",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Drag a node",
			.m_Action = "Move; onto a link to put it in",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Ctrl while moving",
			.m_Action = "Snap to the grid",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Alt while moving",
			.m_Action = "Do not put the node into a link",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Drag a socket",
			.m_Action = "Make a link",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Alt+click a link or socket",
			.m_Action = "Remove its links",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Escape or right click",
			.m_Action = "Cancel a left drag",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Right click",
			.m_Action = "Context menu; on a value field, reset it",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Double-click empty space",
			.m_Action = "Add a node",
		},
		{
			.m_Area = "Graph",
			.m_Keys = "Click a switch or colour",
			.m_Action = "Switch it, or open the colour picker",
		},
		{
			.m_Area = "Outliner",
			.m_Keys = "Ctrl+click",
			.m_Action = "Add or remove a node",
		},
		{
			.m_Area = "Outliner",
			.m_Keys = "Double-click, F2",
			.m_Action = "Rename",
		},
		{
			.m_Area = "Outliner",
			.m_Keys = "Drag onto a node",
			.m_Action = "Make it a child",
		},
		{
			.m_Area = "Outliner",
			.m_Keys = "Right click",
			.m_Action = "Context menu",
		},
		{
			.m_Area = "Outliner",
			.m_Keys = "Delete",
			.m_Action = "Delete the selected nodes",
		},
		{
			.m_Area = "Outliner",
			.m_Keys = "Ctrl+Z",
			.m_Action = "Undo a scene edit",
		},
		{
			.m_Area = "Outliner",
			.m_Keys = "Ctrl+Shift+Z, Ctrl+Y",
			.m_Action = "Redo a scene edit",
		},
		{
			.m_Area = "Viewer",
			.m_Keys = "Left drag",
			.m_Action = "Orbit the model",
		},
		{
			.m_Area = "Viewer",
			.m_Keys = "Wheel",
			.m_Action = "Zoom",
		},
		{
			.m_Area = "Viewer",
			.m_Keys = "Double-click",
			.m_Action = "Return to the first view",
		},
	};

	void DrawShortcutText(std::string_view text)
	{
		ImGui::TextUnformatted(text.data(), text.data() + text.size());
	}

	void DrawShortcutTable(std::span<const editor::ShortcutRow> rows)
	{
		if (!ImGui::BeginTable("##shortcuts", 2, ImGuiTableFlags_RowBg))
		{
			return;
		}

		ImGui::TableSetupColumn("Keys", ImGuiTableColumnFlags_WidthFixed, ui::Scaled(KEYS_COLUMN_WIDTH));
		ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch);
		std::string_view area;

		for (const editor::ShortcutRow& row : rows)
		{
			if (row.m_Area != area)
			{
				area = row.m_Area;
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::PushStyleColor(ImGuiCol_Text, ui::ThemeColor(ui::ColorRole::ACCENT));
				DrawShortcutText(area);
				ImGui::PopStyleColor();
			}

			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			DrawShortcutText(row.m_Keys);
			ImGui::TableNextColumn();
			ImGui::PushTextWrapPos(0.0f);
			DrawShortcutText(row.m_Action);
			ImGui::PopTextWrapPos();
		}

		ImGui::EndTable();
	}
} // namespace

namespace editor
{
	std::span<const ShortcutRow> GestureShortcutRows()
	{
		return GESTURE_ROWS;
	}

	void DrawShortcutsWindow(bool& isOpen, std::span<const ShortcutRow> rows)
	{
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const ImVec2 centre
		(
			viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
			viewport->WorkPos.y + viewport->WorkSize.y * 0.5f
		);

		ImGui::SetNextWindowPos(centre, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
		ImGui::SetNextWindowSize
		(
			ImVec2
			(
				std::min(ui::Scaled(WINDOW_WIDTH), viewport->WorkSize.x),
				std::min(ui::Scaled(WINDOW_HEIGHT), viewport->WorkSize.y)
			),
			ImGuiCond_Appearing
		);

		ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse;

		// A finger drag over the list scrolls it, so under a touch screen the same drag must not move the window. The title
		// bar still moves it.
		const ImGuiWindow* const window = ImGui::FindWindowByName(SHORTCUTS_WINDOW_NAME);
		const bool isBelowTitle = window != nullptr && ImGui::GetIO().MousePos.y >= window->Pos.y + window->TitleBarHeight;

		const bool isTouch = ImGui::GetIO().MouseSource == ImGuiMouseSource_TouchScreen;

		if (isTouch && isBelowTitle)
		{
			flags |= ImGuiWindowFlags_NoMove;
		}

		if (ImGui::Begin(SHORTCUTS_WINDOW_NAME, &isOpen, flags))
		{
			DrawShortcutTable(rows);
			MARK_UNUSED(ui::ScrollWindowByFingerDrag()); // the table has nothing to click

			const bool isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
			const bool isClosedByEscape = isFocused && ImGui::IsKeyPressed(ImGuiKey_Escape, false);

			if (isClosedByEscape)
			{
				isOpen = false;
			}
		}

		ImGui::End();
	}
} // namespace editor
