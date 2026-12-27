// Source/Editor/CommandPalette.cpp
// The table of the editor's commands (names, shortcuts, tooltips) and the command palette that searches it.

#include <algorithm>
#include <cctype>
#include <cstring>
#include <iterator>
#include <string_view>
#include <vector>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/MockNodeTypes.h"
#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/FingerScroll.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	constexpr f32 PALETTE_ROUNDING = 12.0f;
	constexpr f32 PALETTE_ROW_TEXT_X = 10.0f;
	constexpr f32 SHORTCUT_BOX_PADDING = 6.0f; // left and right of a palette row's shortcut inside its box
	constexpr f32 SHORTCUT_BOX_MARGIN = 4.0f; // right of the box
	constexpr f32 SHORTCUT_BOX_OVERHANG = 2.0f; // above and below the text line
	constexpr f32 SHORTCUT_BOX_ROUNDING = 5.0f;
	constexpr f32 PALETTE_WIDTH = 580.0f;
	constexpr const char* PALETTE_WINDOW_NAME = "##command_palette";
	constexpr u32 PALETTE_VISIBLE_ROWS = 12; // command palette rows shown at once; the list scrolls past them

	// ---------------------------------------------------------------------------------------------------------------------
	// Commands (menu items and the command palette share this table).

	struct CommandEntry
	{
		editor::Command m_Command;
		const char* m_Name;
		const char* m_Shortcut;
		const char* m_Tooltip;
	};

	const CommandEntry COMMANDS[] =
	{
		{
			.m_Command = editor::Command::UNDO,
			.m_Name = "Edit: Undo",
			.m_Shortcut = "Ctrl+Z",
			.m_Tooltip = "Take back the last edit of the open document (Ctrl+Z).",
		},
		{
			.m_Command = editor::Command::REDO,
			.m_Name = "Edit: Redo",
			.m_Shortcut = "Ctrl+Shift+Z",
			.m_Tooltip = "Apply the edit that was undone last again (Ctrl+Shift+Z or Ctrl+Y).",
		},
		{
			.m_Command = editor::Command::EARLIER,
			.m_Name = "Edit: Earlier state (any branch)",
			.m_Shortcut = "Ctrl+Alt+Z",
			.m_Tooltip =
			"Go to the state made before this one, on any undo branch (Ctrl+Alt+Z).",
		},
		{
			.m_Command = editor::Command::LATER,
			.m_Name = "Edit: Later state (any branch)",
			.m_Shortcut = "Ctrl+Alt+Shift+Z",
			.m_Tooltip =
			"Go to the state made after this one, on any undo branch (Ctrl+Alt+Shift+Z).",
		},
		{
			.m_Command = editor::Command::SHOW_HISTORY,
			.m_Name = "View: History (undo tree)",
			.m_Shortcut = "",
			.m_Tooltip = "Bring the History panel, which shows the undo tree, to the front.",
		},
		{
			.m_Command = editor::Command::START_TOUR,
			.m_Name = "Help: Tour - node editor basics",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start the guided tour that builds a graph step by step in a fresh document; asks first when yours "
						 "has unsaved changes.",
		},
		{
			.m_Command = editor::Command::SHOW_SHORTCUTS,
			.m_Name = "Help: Keyboard shortcuts",
			.m_Shortcut = "F1",
			.m_Tooltip = "List every key and mouse gesture of the editor (F1).",
		},
		{
			.m_Command = editor::Command::ADD_NODE,
			.m_Name = "Node: Add node...",
			.m_Shortcut = "Shift+A",
			.m_Tooltip =
			"Search the node catalogue and add the chosen node to the graph (Shift+A).",
		},
		{
			.m_Command = editor::Command::DELETE_SELECTION,
			.m_Name = "Node: Delete selection",
			.m_Shortcut = "X",
			.m_Tooltip =
			"Remove the selected link, or the selected frames and nodes with their links (X or Delete).",
		},
		{
			.m_Command = editor::Command::DELETE_AND_RECONNECT,
			.m_Name = "Node: Delete and reconnect",
			.m_Shortcut = "Ctrl+Delete",
			.m_Tooltip =
			"Remove the selected nodes and link what fed them to what they fed, where the types fit (Ctrl+Delete "
						 "or Ctrl+Backspace).",
		},
		{
			.m_Command = editor::Command::CUT,
			.m_Name = "Edit: Cut nodes",
			.m_Shortcut = "Ctrl+X",
			.m_Tooltip =
			"Move the selected nodes, with the links among them, to the clipboard (Ctrl+X).",
		},
		{
			.m_Command = editor::Command::COPY,
			.m_Name = "Edit: Copy nodes",
			.m_Shortcut = "Ctrl+C",
			.m_Tooltip =
			"Copy the selected nodes, with the links among them, to the clipboard (Ctrl+C).",
		},
		{
			.m_Command = editor::Command::PASTE,
			.m_Name = "Edit: Paste nodes",
			.m_Shortcut = "Ctrl+V",
			.m_Tooltip =
			"Add the copied nodes: at the pointer when it is over the graph, beside the originals otherwise "
						 "(Ctrl+V).",
		},
		{
			.m_Command = editor::Command::DUPLICATE,
			.m_Name = "Node: Duplicate selection",
			.m_Shortcut = "Shift+D",
			.m_Tooltip =
			"Copy the selected nodes, with the links among them, beside themselves; the clipboard stays as it is "
						 "(Shift+D or Ctrl+D).",
		},
		{
			.m_Command = editor::Command::BYPASS,
			.m_Name = "Node: Bypass selection",
			.m_Shortcut = "M",
			.m_Tooltip =
			"Bypass the selected nodes: the cards are dimmed and the compiled material passes each matching input "
						 "through (M).",
		},
		{
			.m_Command = editor::Command::FRAME_SELECTION,
			.m_Name = "Node: Frame selection",
			.m_Shortcut = "Ctrl+J",
			.m_Tooltip = "Draw a new frame around the selected nodes (Ctrl+J).",
		},
		{
			.m_Command = editor::Command::SELECT_ALL,
			.m_Name = "Select: All",
			.m_Shortcut = "A",
			.m_Tooltip = "Select every node and frame of the graph (A or Ctrl+A).",
		},
		{
			.m_Command = editor::Command::FIT_ALL,
			.m_Name = "View: Fit all",
			.m_Shortcut = "Home",
			.m_Tooltip =
			"Move and zoom the graph view to show every node and frame, at 100 percent zoom at most (Home).",
		},
		{
			.m_Command = editor::Command::FIT_SELECTION,
			.m_Name = "View: Fit selection",
			.m_Shortcut = ".",
			.m_Tooltip =
			"Move and zoom the graph view to show the selected nodes, at 100 percent zoom at most (period "
						 "key).",
		},
		{
			.m_Command = editor::Command::TOGGLE_MINIMAP,
			.m_Name = "View: Toggle minimap",
			.m_Shortcut = "",
			.m_Tooltip = "Show or hide the small map of the whole graph on the canvas.",
		},
		{
			.m_Command = editor::Command::TOGGLE_GRID,
			.m_Name = "View: Toggle grid",
			.m_Shortcut = "",
			.m_Tooltip = "Show or hide the background grid of the canvas.",
		},
		{
			.m_Command = editor::Command::RESET_LAYOUT,
			.m_Name = "View: Reset Dock Layout",
			.m_Shortcut = "",
			.m_Tooltip = "Put the panels back into the default dock layout.",
		},
		{
			.m_Command = editor::Command::SCENE_MATERIAL,
			.m_Name = "Scene: Material (copper)",
			.m_Shortcut = "",
			.m_Tooltip =
			"Replace the open document with the copper material graph; asks first when there are unsaved "
						 "changes.",
		},
		{
			.m_Command = editor::Command::SCENE_STRESS,
			.m_Name = "Scene: Stress (200 nodes)",
			.m_Shortcut = "",
			.m_Tooltip =
			"Replace the open document with a 200-node test graph; asks first when there are unsaved changes.",
		},
		{
			.m_Command = editor::Command::SCENE_SHOWCASE,
			.m_Name = "Scene: Showcase (card states)",
			.m_Shortcut = "",
			.m_Tooltip =
			"Replace the open document with a graph that shows the node card states; asks first when there are "
						 "unsaved changes.",
		},
		{
			.m_Command = editor::Command::SCENE_EMPTY,
			.m_Name = "Scene: Empty",
			.m_Shortcut = "",
			.m_Tooltip =
			"Replace the open document with an empty graph; asks first when there are unsaved changes.",
		},
		{
			.m_Command = editor::Command::IMPORT_MATERIALX,
			.m_Name = "File: Import MaterialX...",
			.m_Shortcut = "",
			.m_Tooltip =
			"Open a MaterialX file (.mtlx) as a new material graph; what cannot be mapped is listed in the "
						 "Log.",
		},
		{
			.m_Command = editor::Command::EXPORT_MATERIALX,
			.m_Name = "File: Export MaterialX...",
			.m_Shortcut = "",
			.m_Tooltip = "Write the open material graph to a MaterialX file (.mtlx).",
		},
		{
			.m_Command = editor::Command::NEW_DOCUMENT,
			.m_Name = "File: New document",
			.m_Shortcut = "Ctrl+N",
			.m_Tooltip =
			"Replace the open document with a new material graph (a surface and the output); asks first when "
						 "there are unsaved changes (Ctrl+N).",
		},
		{
			.m_Command = editor::Command::OPEN_DOCUMENT,
			.m_Name = "File: Open document...",
			.m_Shortcut = "Ctrl+O",
			.m_Tooltip =
			"Open a saved material graph (.prismdoc); asks first when there are unsaved changes (Ctrl+O).",
		},
		{
			.m_Command = editor::Command::SAVE_DOCUMENT,
			.m_Name = "File: Save document",
			.m_Shortcut = "Ctrl+S",
			.m_Tooltip =
			"Save the open material graph to its file; the first save asks for a name. Other graphs cannot be "
						 "saved (Ctrl+S).",
		},
		{
			.m_Command = editor::Command::SAVE_DOCUMENT_AS,
			.m_Name = "File: Save document as...",
			.m_Shortcut = "Ctrl+Shift+S",
			.m_Tooltip =
			"Save the open material graph to another .prismdoc file, which Save then writes to (Ctrl+Shift+S).",
		},
		{
			.m_Command = editor::Command::PREFERENCES,
			.m_Name = "Edit: Preferences",
			.m_Shortcut = "",
			.m_Tooltip =
			"Open the preferences: idle power-save, Performance HUD, UI scale and autosave.",
		},
		{
			.m_Command = editor::Command::TOGGLE_IDLE_POWER_SAVE,
			.m_Name = "View: Toggle Idle Power-Save",
			.m_Shortcut = "",
			.m_Tooltip =
			"Draw fewer frames while nothing changes (15, then about 4 per second), or the full rate always.",
		},
		{
			.m_Command = editor::Command::TOGGLE_PERFORMANCE_HUD,
			.m_Name = "View: Toggle Performance HUD",
			.m_Shortcut = "",
			.m_Tooltip = "Show or hide the live frame numbers over the node canvas.",
		},
		{
			.m_Command = editor::Command::SHOW_PERFORMANCE,
			.m_Name = "View: Performance",
			.m_Shortcut = "",
			.m_Tooltip =
			"Bring the Performance tab to the front: frame times, CPU and GPU time, draws, memory.",
		},
		{
			.m_Command = editor::Command::UI_SCALE_INCREASE,
			.m_Name = "View: UI Scale Increase",
			.m_Shortcut = "",
			.m_Tooltip = "Make the interface 25 % larger (at most 400 %).",
		},
		{
			.m_Command = editor::Command::UI_SCALE_DECREASE,
			.m_Name = "View: UI Scale Decrease",
			.m_Shortcut = "",
			.m_Tooltip = "Make the interface 25 % smaller (at least 50 %).",
		},
		{
			.m_Command = editor::Command::UI_SCALE_RESET,
			.m_Name = "View: UI Scale Reset",
			.m_Shortcut = "",
			.m_Tooltip = "Let the interface follow the scale of the display again.",
		},
		{
			.m_Command = editor::Command::START_TOUR_2,
			.m_Name = "Help: Tour - brushed copper PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = editor::Command::START_TOUR_3,
			.m_Name = "Help: Tour - glossy car paint PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = editor::Command::START_TOUR_4,
			.m_Name = "Help: Tour - emissive energy core PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = editor::Command::START_TOUR_5,
			.m_Name = "Help: Tour - matte ceramic PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = editor::Command::START_TOUR_6,
			.m_Name = "Help: Tour - procedural anodized metal PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = editor::Command::START_TOUR_7,
			.m_Name = "Help: Tour - model viewer, outliner and lights",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = editor::Command::START_TOUR_8,
			.m_Name = "Help: Tour - renderer stress and Frame Graph",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = editor::Command::START_TOUR_9,
			.m_Name = "Help: Tour - complete feature showcase",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = editor::Command::START_TOUR_10,
			.m_Name = "Help: Tour - editor graph features",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
	};
	static_assert(std::size(COMMANDS) == static_cast<std::size_t>(editor::Command::COUNT));
	// every bundled tour after the first has its command
	static_assert(
		static_cast<std::size_t>(editor::Command::COUNT) - static_cast<std::size_t>(editor::Command::START_TOUR_2) + 1 ==
		std::size(editor::BUNDLED_TOURS)
	);

	// A palette row at the UI scale.
	f32 RowHeight()
	{
		return ui::Scaled(editor::ROW_HEIGHT);
	}

	// between a command's group and its own name: "View: Performance"
	constexpr const char* COMMAND_GROUP_SEPARATOR = ": ";

	static void PushPaletteWindowStyle()
	{
		const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
		// On a low display it opens higher, so that the last frame's height fits below it; what is higher still scrolls.
		const ImGuiWindow* window = ImGui::FindWindowByName(PALETTE_WINDOW_NAME);
		const f32 height = window != nullptr ? window->Size.y : 0.0f;
		const f32 room = std::max(mainViewport->WorkSize.y - height, 0.0f);
		ImGui::SetNextWindowPos
		(
			ImVec2
			(
				mainViewport->WorkPos.x + mainViewport->WorkSize.x * 0.5f,
				mainViewport->WorkPos.y + std::min(mainViewport->WorkSize.y * 0.14f, room)
			),
			ImGuiCond_Always,
			ImVec2(0.5f, 0.0f)
		);

		ImGui::SetNextWindowSize(ImVec2(std::min(ui::Scaled(PALETTE_WIDTH), mainViewport->WorkSize.x), 0.0f));
		ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), mainViewport->WorkSize);
		editor::PushScaledWindowPadding(10.0f, 10.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ui::Scaled(PALETTE_ROUNDING));
		ImGui::PushStyleColor(ImGuiCol_Border, editor::ToImVec4(ui::ThemeColor(ui::ColorRole::ACCENT)));
	}

	static void CollectPaletteHits(editor::Workspace& workspace, std::vector<u32>& hits)
	{
		for (u32 i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); ++i)
		{
			if (editor::MatchesCommandQuery(COMMANDS[i].m_Name, workspace.m_PaletteQuery))
			{
				hits.push_back(i);
			}
		}

		// a command named exactly as typed runs on Enter, ahead of a longer one that only holds the words
		const auto isWholeName = [&workspace](u32 index)
		{
			return editor::IsWholeCommandName(COMMANDS[index].m_Name, workspace.m_PaletteQuery);
		};

		std::stable_partition(hits.begin(), hits.end(), isWholeName);

		workspace.m_PaletteIndex =
			hits.empty()
			? 0
			: std::clamp(workspace.m_PaletteIndex, 0, static_cast<i32>(hits.size()) - 1);
	}

	// True when the query changed, so the first result is selected again.
	static bool DrawPaletteQueryInput(editor::Workspace& workspace)
	{
		ImGui::PushFont(ui::GetFonts().m_Regular, 18.0f);
		ImGui::SetNextItemWidth(-1.0f);

		const bool isQueryChanged =
			editor::DrawQueryInput("##pq", "Type a command...", workspace.m_PaletteQuery, sizeof(workspace.m_PaletteQuery));

		if (isQueryChanged)
		{
			workspace.m_PaletteIndex = 0;
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/InputTextWithHint/##pq");
		ui::ItemTooltip
		(
			"Type words of a command name, in any order (\"perf hud\"). Up and Down choose, Enter runs, Escape closes."
		);

		ImGui::PopFont();

		return isQueryChanged;
	}

	static void DrawPaletteRow(editor::Workspace& workspace, const std::vector<u32>& hits, u32 row, i32& chosen)
	{
		const CommandEntry& command = COMMANDS[hits[row]];
		const bool isEnabled = IsCommandEnabled(workspace, command.m_Command);
		ImGui::PushID(static_cast<int>(row));
		const ImVec2 origin = ImGui::GetCursorScreenPos();

		const bool isClicked = ImGui::Selectable
		(
			"##cmd",
			static_cast<i32>(row) == workspace.m_PaletteIndex,
			ImGuiSelectableFlags_None,
			ImVec2(0.0f, RowHeight())
		);

		if (isClicked && isEnabled)
		{
			chosen = static_cast<i32>(row);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Selectable/##cmd");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Selectable/##cmd/%s", command.m_Name);
		ui::ItemTooltip(command.m_Tooltip);
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		const f32 centerY = origin.y + (RowHeight() - ImGui::GetFontSize()) * 0.5f;
		const u32 textColor =
			isEnabled
			? ui::ThemeColor(ui::ColorRole::TEXT)
			: ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 110);

		drawList->AddText(ImVec2(origin.x + ui::Scaled(PALETTE_ROW_TEXT_X), centerY), textColor, command.m_Name);

		if (command.m_Shortcut[0])
		{
			const f32 shortcutWidth = ImGui::CalcTextSize(command.m_Shortcut).x;
			const f32 padding = ui::Scaled(SHORTCUT_BOX_PADDING);
			const f32 overhang = ui::Scaled(SHORTCUT_BOX_OVERHANG);
			const f32 boxWidth = shortcutWidth + padding * 2.0f;
			const ImVec2 shortcutOrigin
			(
				origin.x + ImGui::GetContentRegionAvail().x - boxWidth - ui::Scaled(SHORTCUT_BOX_MARGIN),
				centerY - overhang
			);

			drawList->AddRectFilled
			(
				shortcutOrigin,
				ImVec2(shortcutOrigin.x + boxWidth, centerY + ImGui::GetFontSize() + overhang),
				ui::ThemeColor(ui::ColorRole::WIDGET_BACKGROUND),
				ui::Scaled(SHORTCUT_BOX_ROUNDING)
			);

			drawList->AddText
			(
				ImVec2(shortcutOrigin.x + padding, centerY),
				ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
				command.m_Shortcut
			);
		}

		ImGui::PopID();
	}

	static void DrawPaletteResults(
		editor::Workspace& workspace,
		const std::vector<u32>& hits,
		bool isSelectionMoved,
		i32& chosen
	)
	{
		if (hits.empty())
		{
			ImGui::TextDisabled("No matching command");

			return;
		}

		editor::BeginResultList("##palette_results", RowHeight(), hits.size(), PALETTE_VISIBLE_ROWS);

		for (u32 row = 0; row < hits.size(); ++row)
		{
			DrawPaletteRow(workspace, hits, row, chosen);

			if (isSelectionMoved && static_cast<i32>(row) == workspace.m_PaletteIndex)
			{
				ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
			}
		}

		if (ui::IsFingerSwipeOverWindow())
		{
			chosen = -1;
		}

		ImGui::EndChild();
	}

	// The first character at or after `cursor` that is not white space (or the end of the text).
	const char* SkipWhiteSpace(const char* cursor)
	{
		for (;;)
		{
			if (*cursor == '\0')
			{
				return cursor;
			}

			const bool isSpace = std::isspace(static_cast<u8>(*cursor)) != 0;

			if (!isSpace)
			{
				return cursor;
			}

			++cursor;
		}
	}

	// Copies the word at `cursor` into `token` (cut at `capacity` characters, ended with '\0') and sets its length; returns the
	// first character after the word.
	const char* ReadToken(const char* cursor, char* token, std::size_t capacity, std::size_t& length)
	{
		length = 0;

		for (;;)
		{
			if (*cursor == '\0')
			{
				break;
			}

			const bool isSpace = std::isspace(static_cast<u8>(*cursor)) != 0;

			if (isSpace)
			{
				break;
			}

			if (length < capacity)
			{
				token[length++] = *cursor;
			}

			++cursor;
		}

		token[length] = '\0';

		return cursor;
	}
} // namespace

namespace editor
{
	// The tooltip of a command: menus, the context menu and the command palette show the same text.
	const char* CommandTooltip(Command command)
	{
		for (const CommandEntry& entry : COMMANDS)
		{
			if (entry.m_Command == command)
			{
				return entry.m_Tooltip;
			}
		}

		return "";
	}

	// The palette with an empty query and its first row chosen.
	void OpenCommandPalette(editor::Workspace& workspace)
	{
		workspace.m_IsPaletteOpen = true;
		workspace.m_WasPaletteJustOpened = true;
		workspace.m_PaletteQuery[0] = '\0';
		workspace.m_PaletteIndex = 0;
	}

	void DrawCommandPalette(editor::Workspace& workspace)
	{
		if (!workspace.m_IsPaletteOpen)
		{
			return;
		}

		PushPaletteWindowStyle();
		const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
			ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking |
			ImGuiWindowFlags_NoMove;
		bool keepOpen = true;

		if (ImGui::Begin(PALETTE_WINDOW_NAME, &keepOpen, flags))
		{
			const bool isFieldLeft = IsQueryFieldLeft();

			if (workspace.m_WasPaletteJustOpened || isFieldLeft)
			{
				ImGui::SetKeyboardFocusHere();
			}

			const bool isQueryChanged = DrawPaletteQueryInput(workspace);
			// after the field: Enter may come in the frame of the last typed letters
			std::vector<u32>& hits = workspace.m_PaletteHits;
			hits.clear();
			CollectPaletteHits(workspace, hits);
			const bool isChoiceMoved = MoveChoiceWithArrowKeys(workspace.m_PaletteIndex, hits.size());
			const bool isSelectionMoved = isQueryChanged || isChoiceMoved || workspace.m_WasPaletteJustOpened;

			i32 chosen = -1;
			DrawPaletteResults(workspace, hits, isSelectionMoved, chosen);

			// see DrawSearchPopup: not the Enter that opened the palette
			const bool isEnterPressed = !workspace.m_WasPaletteJustOpened && IsEnterKeyPressed();
			const bool hasHits = !hits.empty();
			bool shouldRunSelected = isEnterPressed && hasHits;

			if (shouldRunSelected)
			{
				const Command selectedCommand = COMMANDS[hits[static_cast<u32>(workspace.m_PaletteIndex)]].m_Command;
				shouldRunSelected = IsCommandEnabled(workspace, selectedCommand);
			}

			if (shouldRunSelected)
			{
				chosen = workspace.m_PaletteIndex;
			}

			if (chosen >= 0)
			{
				RunPickedCommand(workspace, COMMANDS[hits[static_cast<u32>(chosen)]].m_Command);
				keepOpen = false;
			}

			bool shouldClosePalette = ImGui::IsKeyPressed(ImGuiKey_Escape);

			if (!shouldClosePalette && !workspace.m_WasPaletteJustOpened)
			{
				const bool isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

				shouldClosePalette = !isFocused;
			}

			if (shouldClosePalette)
			{
				keepOpen = false;
			}
		}

		ImGui::End();
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(2);
		workspace.m_WasPaletteJustOpened = false;
		workspace.m_IsPaletteOpen = keepOpen;
	}

	bool MatchesCommandQuery(const char* name, const char* query)
	{
		constexpr std::size_t MAX_TOKEN_LENGTH = 64; // longer than any word of a command name
		const char* cursor = query;

		while (*cursor != '\0')
		{
			cursor = SkipWhiteSpace(cursor);

			char token[MAX_TOKEN_LENGTH + 1];
			std::size_t length = 0;
			cursor = ReadToken(cursor, token, MAX_TOKEN_LENGTH, length);

			if (length == 0)
			{
				continue;
			}

			const bool isContained = ContainsIgnoreCase(name, token);

			if (!isContained)
			{
				return false;
			}
		}

		return true;
	}

	bool IsWholeCommandName(const char* name, const char* query)
	{
		const char* separator = std::strstr(name, COMMAND_GROUP_SEPARATOR);
		const char* shortName = separator != nullptr ? separator + std::strlen(COMMAND_GROUP_SEPARATOR) : name;
		const std::size_t length = std::strlen(query);
		const bool hasNameLength = std::strlen(name) == length;
		const bool hasShortNameLength = std::strlen(shortName) == length;

		if (hasNameLength)
		{
			return ContainsIgnoreCase(name, query);
		}

		if (hasShortNameLength)
		{
			return ContainsIgnoreCase(shortName, query);
		}

		return false;
	}

	std::vector<editor::ShortcutRow> CommandShortcutRows()
	{
		constexpr std::string_view AREA_SEPARATOR = ": "; // between the halves of a command's name
		std::vector<editor::ShortcutRow> rows;
		rows.reserve(std::size(COMMANDS));

		for (const CommandEntry& entry : COMMANDS)
		{
			const std::string_view name = entry.m_Name;
			const std::size_t separator = name.find(AREA_SEPARATOR);
			const bool hasArea = separator != std::string_view::npos;
			rows.push_back(
			{
				.m_Area = hasArea ? name.substr(0, separator) : std::string_view(),
				.m_Keys = entry.m_Shortcut,
				.m_Action = hasArea ? name.substr(separator + AREA_SEPARATOR.size()) : name,
			});
		}

		return rows;
	}
} // namespace editor
