// Source/Editor/Workspace.cpp
// PrismLab editor workspace: dock layout, panels, popups and the glue between the canvas events and the document.

#include "Editor/Workspace.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "imgui.h"

#include "imgui_internal.h"

#include "App/Version.h"
#include "Core/Log.h"
#include "Core/MemoryContext.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/HistoryPanel.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MaterialXFile.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NavigationSelection.h"
#include "Editor/NodeClipboard.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/UIScale.h"
#include "Profile/Profile.h"
#include "Render/ModelAsset.h"
#include "UI/ColorSwatch.h"
#include "UI/FingerScroll.h"
#include "UI/Inspector.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/ValueDrag.h"
#include "Undo/UndoHistory.h"

namespace
{

	constexpr f32 DOCK_LEFT_FRACTION = 0.19f;
	// Library above, Outliner below, in the left dock
	constexpr f32 DOCK_LEFT_TOP_FRACTION = 0.5f;
	constexpr f32 DOCK_RIGHT_FRACTION = 0.25f;
	constexpr f32 DOCK_BOTTOM_FRACTION = 0.28f;
	constexpr f32 DOCK_BOTTOM_FRACTION_WIDE = 0.58f;
	constexpr f32 DOCK_PREVIEW_FRACTION = 0.38f;
	constexpr f32 STATUS_BAR_HEIGHT = 28.0f;
	constexpr f32 STATUS_BAR_PADDING_X = 14.0f; // also kept right of the text at the bar's right edge
	constexpr f32 INSPECTOR_SOCKET_DOT_X = 5.0f; // centre of an inspector row's socket dot, from the row's left edge
	constexpr f32 INSPECTOR_SOCKET_DOT_RADIUS = 4.5f;
	constexpr f32 VIEWPORT_ROUNDING = 6.0f; // the Viewport's background
	constexpr f32 PLACEHOLDER_FOOTER_X = 12.0f; // the placeholder's footer text, from the Viewport's left edge
	constexpr f32 PLACEHOLDER_FOOTER_Y = 24.0f; // and its top, from the Viewport's bottom edge
	constexpr f32 PLACEHOLDER_TEXT_GAP = 4.0f; // between the placeholder's sphere and the texts above and below it
	constexpr f32 PLACEHOLDER_MIN_RADIUS = 16.0f; // a smaller sphere is only a dot: it overlaps the texts instead
	constexpr f32 PLACEHOLDER_RADIUS_SHARE = 0.36f; // of the Viewport's smaller side, where the texts leave the room
	constexpr f32 VIEWPORT_TITLE_Y = 10.0f; // the title's top, from the Viewport's top edge
	constexpr f32 SEARCH_MOUSE_OFFSET = 8.0f; // the add-node search opens this far right of and below the pointer
	constexpr f32 SEARCH_CATEGORY_MARGIN = 6.0f; // right of a search row's category name
	constexpr f32 PALETTE_ROUNDING = 12.0f;
	constexpr f32 PALETTE_ROW_TEXT_X = 10.0f;
	constexpr f32 SHORTCUT_BOX_PADDING = 6.0f; // left and right of a palette row's shortcut inside its box
	constexpr f32 SHORTCUT_BOX_MARGIN = 4.0f; // right of the box
	constexpr f32 SHORTCUT_BOX_OVERHANG = 2.0f; // above and below the text line
	constexpr f32 SHORTCUT_BOX_ROUNDING = 5.0f;
	constexpr f32 PALETTE_WIDTH = 580.0f;
	constexpr f32 SEARCH_WIDTH = 340.0f; // the add-node search popup, pixels at UI scale 1
	constexpr const char* PALETTE_WINDOW_NAME = "##command_palette";
	constexpr u32 SEARCH_VISIBLE_ROWS = 10;
	constexpr u32 PALETTE_VISIBLE_ROWS = 12; // command palette rows shown at once; the list scrolls past them
	constexpr std::size_t LIBRARY_TOOLTIP_CAPACITY = 512;
	// room for every ui::NodeCategory value in the library's per-category counts
	constexpr u32 LIBRARY_CATEGORY_SLOTS = static_cast<u32>(ui::NodeCategory::COUNT);
	constexpr const char* PREVIEW_NODE_TOOLTIP = "Make this the preview node, one at a time (Ctrl+Shift+click on the canvas). "
												 "The viewport of a material graph keeps showing the material.";
	constexpr f32 HEADING_FONT_SIZE = 15.0f;
	constexpr f32 ROW_HEIGHT = 26.0f;
	// Pixel sizes of the drawn decorations at UI scale 1; every use goes through ui::Scaled, like the fonts.
	constexpr f32 STATUS_CHIP_PADDING = 28.0f; // width added to the compile chip text (dot and gap)
	constexpr f32 STATUS_CHIP_MARGIN = 12.0f; // chip distance from the right window edge
	constexpr f32 STATUS_CHIP_DOT_X = 6.0f;
	constexpr f32 STATUS_CHIP_DOT_RADIUS = 3.5f;
	constexpr f32 STATUS_CHIP_TEXT_INDENT = 18.0f;
	constexpr f32 READY_DOT_X = 4.0f;
	constexpr f32 READY_DOT_RADIUS = 4.0f;
	constexpr f32 READY_TEXT_INDENT = 16.0f;
	constexpr f32 CATEGORY_SWATCH_SIDE = 12.0f; // the library's category header colour square
	constexpr f32 CATEGORY_SWATCH_GAP = 7.0f; // between the arrow and the square, and between the square and the name
	constexpr f32 SWATCH_ROUNDING = 3.0f;
	constexpr f32 LIBRARY_ROW_TEXT_X = 12.0f;
	constexpr f32 LIBRARY_DOT_EDGE = 10.0f; // output socket dots: distance of the first from the row's right edge
	constexpr f32 LIBRARY_DOT_STEP = 11.0f;
	constexpr f32 LIBRARY_DOT_RADIUS = 3.5f;
	constexpr f32 LIBRARY_DOT_TEXT_GAP = 6.0f; // space kept between the end of a node name and its leftmost output dot
	constexpr f32 SEARCH_SWATCH_LEFT = 6.0f; // the add-node search row's colour square
	constexpr f32 SEARCH_SWATCH_SIDE = 10.0f;
	constexpr f32 SEARCH_ROW_TEXT_X = 26.0f;
	constexpr f32 TITLE_BAND_HEIGHT = 34.0f; // the node settings title band
	constexpr f32 TITLE_BAND_ROUNDING = 7.0f;
	constexpr f32 TITLE_BAND_PADDING_X = 12.0f;
	constexpr f32 TITLE_BAND_TITLE_Y = 8.0f;
	constexpr f32 TITLE_BAND_CATEGORY_Y = 9.0f;
	constexpr f32 TITLE_BAND_SPACE = 38.0f; // band plus gap
	constexpr const char* RESET_BUTTON_LABEL = "Reset";
	// small scenes open readable (cropped) instead of fitted at 35 percent
	constexpr f32 INITIAL_MIN_ZOOM = 0.62f;
	// Per component of a vector input: what its Inspector field shows and the menu item that resets it.
	constexpr std::array<const char*, ui::MAX_VECTOR_COMPONENTS> COMPONENT_FIELD_FORMATS =
	{
		"x %.3f",
		"y %.3f",
		"z %.3f",
	};
	// the same for a value that three decimals do not show, such as 0.0004
	constexpr std::array<const char*, ui::MAX_VECTOR_COMPONENTS> COMPONENT_FULL_FORMATS =
	{
		"x %.6g",
		"y %.6g",
		"z %.6g",
	};
	// where the controls of the Inspector's inputs start: a part of the panel's width plus a fixed length
	constexpr f32 INSPECTOR_NAME_FRACTION = 0.42f;
	constexpr f32 INSPECTOR_NAME_PADDING = 20.0f;
	constexpr std::array<const char*, ui::MAX_VECTOR_COMPONENTS> COMPONENT_RESET_LABELS =
	{
		"Reset x to default",
		"Reset y to default",
		"Reset z to default",
	};

	// What the context menu of an Inspector field asked to reset; no socket: nothing.
	struct InspectorReset
	{
		u32 m_Socket = ui::INVALID_INDEX;
		u32 m_Component = 0;
		bool m_IsWholeSocket = false; // every component, not only m_Component
	};

	ImVec4 ToImVec4(u32 packed)
	{
		return ImGui::ColorConvertU32ToFloat4(packed);
	}

	ui::Vec2 FromImVec2(ImVec2 value)
	{
		return ui::Vec2{ .x = value.x, .y = value.y };
	}

	// Small dot in front of the next item, in the given colour; advances nothing. Its centre goes to the middle of a pixel:
	// a dot of a few pixels between two of them has a flat side.
	void DrawDot(ImDrawList* drawList, ImVec2 center, f32 radius, u32 color)
	{
		const ImVec2 pixelMiddle(std::floor(center.x) + 0.5f, std::floor(center.y) + 0.5f);
		drawList->AddCircleFilled(pixelMiddle, radius, color, 14);
	}

	// The colour square of a node category, `side` pixels wide, around the height `centerY`. It starts and ends on whole pixels:
	// between two of them its edges and round corners would come out uneven.
	void DrawCategorySwatch(ImDrawList* drawList, f32 left, f32 centerY, f32 side, ui::NodeCategory category)
	{
		const f32 wholeSide = std::round(side);
		const ImVec2 topLeft(std::round(left), std::round(centerY - wholeSide * 0.5f));
		const ImVec2 bottomRight(topLeft.x + wholeSide, topLeft.y + wholeSide);
		drawList->AddRectFilled(topLeft, bottomRight, ui::NodeCategoryColor(category), ui::Scaled(SWATCH_ROUNDING));
	}

	const char* const LOG_LEVEL_NAMES[] = { "INFO", "OK", "WARN", "ERROR" };

	u32 LogLevelColor(editor::LogLevel level)
	{
		switch (level)
		{
			case editor::LogLevel::OK: return ui::ThemeColor(ui::ColorRole::STATUS_OK);
			case editor::LogLevel::WARN: return ui::ThemeColor(ui::ColorRole::STATUS_WARNING);
			case editor::LogLevel::ERR: return ui::ThemeColor(ui::ColorRole::STATUS_ERROR);
			case editor::LogLevel::INFO:
			default: return ui::ThemeColor(ui::ColorRole::TEXT_DIMMED);
		}
	}

	void CollectSelectedNodes(const ui::CanvasState& canvas, std::vector<u32>& nodes)
	{
		canvas.m_IsNodeSelected.CollectSetBits(nodes);
	}

	// Where a node of the document stands; the origin for a node it does not have.
	ui::Vec2 NodePosition(const editor::IDocument& document, u32 node)
	{
		const ui::GraphView view = document.View();

		return node < view.m_Nodes.size() ? view.m_Nodes[node].m_Position : ui::Vec2{};
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Commands (menu items and the command palette share this table).

	enum class Command : u8
	{
		UNDO,
		REDO,
		EARLIER,
		LATER,
		SHOW_HISTORY,
		START_TOUR,
		SHOW_SHORTCUTS,
		FIT_ALL,
		FIT_SELECTION,
		SELECT_ALL,
		DELETE_SELECTION,
		DELETE_AND_RECONNECT,
		CUT,
		COPY,
		PASTE,
		DUPLICATE,
		BYPASS,
		FRAME_SELECTION,
		ADD_NODE,
		TOGGLE_MINIMAP,
		TOGGLE_GRID,
		RESET_LAYOUT,
		SCENE_MATERIAL,
		SCENE_STRESS,
		SCENE_SHOWCASE,
		SCENE_EMPTY,
		IMPORT_MATERIALX,
		EXPORT_MATERIALX,
		NEW_DOCUMENT,
		OPEN_DOCUMENT,
		SAVE_DOCUMENT,
		SAVE_DOCUMENT_AS,
		PREFERENCES,
		TOGGLE_IDLE_POWER_SAVE,
		TOGGLE_PERFORMANCE_HUD,
		SHOW_PERFORMANCE,
		UI_SCALE_INCREASE,
		UI_SCALE_DECREASE,
		UI_SCALE_RESET,
		// BUNDLED_TOURS[1] .. BUNDLED_TOURS[9] (the first is START_TOUR): keep these in the tours' order
		START_TOUR_2,
		START_TOUR_3,
		START_TOUR_4,
		START_TOUR_5,
		START_TOUR_6,
		START_TOUR_7,
		START_TOUR_8,
		START_TOUR_9,
		START_TOUR_10,
		COUNT,
	};

	// The time a frame of a scripted run stands for in the stress scene.
	constexpr f32 SCRIPTED_FRAME_SECONDS = 1.0f / 60.0f;

	// One step of View: UI Scale Increase / Decrease, in scale units (1 = 100 %).
	constexpr f32 UI_SCALE_COMMAND_STEP = 0.25f;

	struct CommandEntry
	{
		Command m_Command;
		const char* m_Name;
		const char* m_Shortcut;
		const char* m_Tooltip;
	};

	const CommandEntry COMMANDS[] =
	{
		{
			.m_Command = Command::UNDO,
			.m_Name = "Edit: Undo",
			.m_Shortcut = "Ctrl+Z",
			.m_Tooltip = "Take back the last edit of the open document (Ctrl+Z).",
		},
		{
			.m_Command = Command::REDO,
			.m_Name = "Edit: Redo",
			.m_Shortcut = "Ctrl+Shift+Z",
			.m_Tooltip = "Apply the edit that was undone last again (Ctrl+Shift+Z or Ctrl+Y).",
		},
		{
			.m_Command = Command::EARLIER,
			.m_Name = "Edit: Earlier state (any branch)",
			.m_Shortcut = "Ctrl+Alt+Z",
			.m_Tooltip =
			"Go to the state made before this one, on any undo branch (Ctrl+Alt+Z).",
		},
		{
			.m_Command = Command::LATER,
			.m_Name = "Edit: Later state (any branch)",
			.m_Shortcut = "Ctrl+Alt+Shift+Z",
			.m_Tooltip =
			"Go to the state made after this one, on any undo branch (Ctrl+Alt+Shift+Z).",
		},
		{
			.m_Command = Command::SHOW_HISTORY,
			.m_Name = "View: History (undo tree)",
			.m_Shortcut = "",
			.m_Tooltip = "Bring the History panel, which shows the undo tree, to the front.",
		},
		{
			.m_Command = Command::START_TOUR,
			.m_Name = "Help: Tour - node editor basics",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start the guided tour that builds a graph step by step in a fresh document; asks first when yours "
						 "has unsaved changes.",
		},
		{
			.m_Command = Command::SHOW_SHORTCUTS,
			.m_Name = "Help: Keyboard shortcuts",
			.m_Shortcut = "F1",
			.m_Tooltip = "List every key and mouse gesture of the editor (F1).",
		},
		{
			.m_Command = Command::ADD_NODE,
			.m_Name = "Node: Add node...",
			.m_Shortcut = "Shift+A",
			.m_Tooltip =
			"Search the node catalogue and add the chosen node to the graph (Shift+A).",
		},
		{
			.m_Command = Command::DELETE_SELECTION,
			.m_Name = "Node: Delete selection",
			.m_Shortcut = "X",
			.m_Tooltip =
			"Remove the selected link, or the selected frames and nodes with their links (X or Delete).",
		},
		{
			.m_Command = Command::DELETE_AND_RECONNECT,
			.m_Name = "Node: Delete and reconnect",
			.m_Shortcut = "Ctrl+Delete",
			.m_Tooltip =
			"Remove the selected nodes and link what fed them to what they fed, where the types fit (Ctrl+Delete "
						 "or Ctrl+Backspace).",
		},
		{
			.m_Command = Command::CUT,
			.m_Name = "Edit: Cut nodes",
			.m_Shortcut = "Ctrl+X",
			.m_Tooltip =
			"Move the selected nodes, with the links among them, to the clipboard (Ctrl+X).",
		},
		{
			.m_Command = Command::COPY,
			.m_Name = "Edit: Copy nodes",
			.m_Shortcut = "Ctrl+C",
			.m_Tooltip =
			"Copy the selected nodes, with the links among them, to the clipboard (Ctrl+C).",
		},
		{
			.m_Command = Command::PASTE,
			.m_Name = "Edit: Paste nodes",
			.m_Shortcut = "Ctrl+V",
			.m_Tooltip =
			"Add the copied nodes: at the pointer when it is over the graph, beside the originals otherwise "
						 "(Ctrl+V).",
		},
		{
			.m_Command = Command::DUPLICATE,
			.m_Name = "Node: Duplicate selection",
			.m_Shortcut = "Shift+D",
			.m_Tooltip =
			"Copy the selected nodes, with the links among them, beside themselves; the clipboard stays as it is "
						 "(Shift+D or Ctrl+D).",
		},
		{
			.m_Command = Command::BYPASS,
			.m_Name = "Node: Bypass selection",
			.m_Shortcut = "M",
			.m_Tooltip =
			"Bypass the selected nodes: the cards are dimmed and the compiled material passes each matching input "
						 "through (M).",
		},
		{
			.m_Command = Command::FRAME_SELECTION,
			.m_Name = "Node: Frame selection",
			.m_Shortcut = "Ctrl+J",
			.m_Tooltip = "Draw a new frame around the selected nodes (Ctrl+J).",
		},
		{
			.m_Command = Command::SELECT_ALL,
			.m_Name = "Select: All",
			.m_Shortcut = "A",
			.m_Tooltip = "Select every node and frame of the graph (A or Ctrl+A).",
		},
		{
			.m_Command = Command::FIT_ALL,
			.m_Name = "View: Fit all",
			.m_Shortcut = "Home",
			.m_Tooltip =
			"Move and zoom the graph view to show every node and frame, at 100 percent zoom at most (Home).",
		},
		{
			.m_Command = Command::FIT_SELECTION,
			.m_Name = "View: Fit selection",
			.m_Shortcut = ".",
			.m_Tooltip =
			"Move and zoom the graph view to show the selected nodes, at 100 percent zoom at most (period "
						 "key).",
		},
		{
			.m_Command = Command::TOGGLE_MINIMAP,
			.m_Name = "View: Toggle minimap",
			.m_Shortcut = "",
			.m_Tooltip = "Show or hide the small map of the whole graph on the canvas.",
		},
		{
			.m_Command = Command::TOGGLE_GRID,
			.m_Name = "View: Toggle grid",
			.m_Shortcut = "",
			.m_Tooltip = "Show or hide the background grid of the canvas.",
		},
		{
			.m_Command = Command::RESET_LAYOUT,
			.m_Name = "View: Reset Dock Layout",
			.m_Shortcut = "",
			.m_Tooltip = "Put the panels back into the default dock layout.",
		},
		{
			.m_Command = Command::SCENE_MATERIAL,
			.m_Name = "Scene: Material (copper)",
			.m_Shortcut = "",
			.m_Tooltip =
			"Replace the open document with the copper material graph; asks first when there are unsaved "
						 "changes.",
		},
		{
			.m_Command = Command::SCENE_STRESS,
			.m_Name = "Scene: Stress (200 nodes)",
			.m_Shortcut = "",
			.m_Tooltip =
			"Replace the open document with a 200-node test graph; asks first when there are unsaved changes.",
		},
		{
			.m_Command = Command::SCENE_SHOWCASE,
			.m_Name = "Scene: Showcase (card states)",
			.m_Shortcut = "",
			.m_Tooltip =
			"Replace the open document with a graph that shows the node card states; asks first when there are "
						 "unsaved changes.",
		},
		{
			.m_Command = Command::SCENE_EMPTY,
			.m_Name = "Scene: Empty",
			.m_Shortcut = "",
			.m_Tooltip =
			"Replace the open document with an empty graph; asks first when there are unsaved changes.",
		},
		{
			.m_Command = Command::IMPORT_MATERIALX,
			.m_Name = "File: Import MaterialX...",
			.m_Shortcut = "",
			.m_Tooltip =
			"Open a MaterialX file (.mtlx) as a new material graph; what cannot be mapped is listed in the "
						 "Log.",
		},
		{
			.m_Command = Command::EXPORT_MATERIALX,
			.m_Name = "File: Export MaterialX...",
			.m_Shortcut = "",
			.m_Tooltip = "Write the open material graph to a MaterialX file (.mtlx).",
		},
		{
			.m_Command = Command::NEW_DOCUMENT,
			.m_Name = "File: New document",
			.m_Shortcut = "Ctrl+N",
			.m_Tooltip =
			"Replace the open document with a new material graph (a surface and the output); asks first when "
						 "there are unsaved changes (Ctrl+N).",
		},
		{
			.m_Command = Command::OPEN_DOCUMENT,
			.m_Name = "File: Open document...",
			.m_Shortcut = "Ctrl+O",
			.m_Tooltip =
			"Open a saved material graph (.prismdoc); asks first when there are unsaved changes (Ctrl+O).",
		},
		{
			.m_Command = Command::SAVE_DOCUMENT,
			.m_Name = "File: Save document",
			.m_Shortcut = "Ctrl+S",
			.m_Tooltip =
			"Save the open material graph to its file; the first save asks for a name. Other graphs cannot be "
						 "saved (Ctrl+S).",
		},
		{
			.m_Command = Command::SAVE_DOCUMENT_AS,
			.m_Name = "File: Save document as...",
			.m_Shortcut = "Ctrl+Shift+S",
			.m_Tooltip =
			"Save the open material graph to another .prismdoc file, which Save then writes to (Ctrl+Shift+S).",
		},
		{
			.m_Command = Command::PREFERENCES,
			.m_Name = "Edit: Preferences",
			.m_Shortcut = "",
			.m_Tooltip =
			"Open the preferences: idle power-save, Performance HUD, UI scale and autosave.",
		},
		{
			.m_Command = Command::TOGGLE_IDLE_POWER_SAVE,
			.m_Name = "View: Toggle Idle Power-Save",
			.m_Shortcut = "",
			.m_Tooltip =
			"Draw fewer frames while nothing changes (15, then about 4 per second), or the full rate always.",
		},
		{
			.m_Command = Command::TOGGLE_PERFORMANCE_HUD,
			.m_Name = "View: Toggle Performance HUD",
			.m_Shortcut = "",
			.m_Tooltip = "Show or hide the live frame numbers over the node canvas.",
		},
		{
			.m_Command = Command::SHOW_PERFORMANCE,
			.m_Name = "View: Performance",
			.m_Shortcut = "",
			.m_Tooltip =
			"Bring the Performance tab to the front: frame times, CPU and GPU time, draws, memory.",
		},
		{
			.m_Command = Command::UI_SCALE_INCREASE,
			.m_Name = "View: UI Scale Increase",
			.m_Shortcut = "",
			.m_Tooltip = "Make the interface 25 % larger (at most 400 %).",
		},
		{
			.m_Command = Command::UI_SCALE_DECREASE,
			.m_Name = "View: UI Scale Decrease",
			.m_Shortcut = "",
			.m_Tooltip = "Make the interface 25 % smaller (at least 50 %).",
		},
		{
			.m_Command = Command::UI_SCALE_RESET,
			.m_Name = "View: UI Scale Reset",
			.m_Shortcut = "",
			.m_Tooltip = "Let the interface follow the scale of the display again.",
		},
		{
			.m_Command = Command::START_TOUR_2,
			.m_Name = "Help: Tour - brushed copper PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = Command::START_TOUR_3,
			.m_Name = "Help: Tour - glossy car paint PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = Command::START_TOUR_4,
			.m_Name = "Help: Tour - emissive energy core PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = Command::START_TOUR_5,
			.m_Name = "Help: Tour - matte ceramic PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = Command::START_TOUR_6,
			.m_Name = "Help: Tour - procedural anodized metal PBR material",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = Command::START_TOUR_7,
			.m_Name = "Help: Tour - model viewer, outliner and lights",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = Command::START_TOUR_8,
			.m_Name = "Help: Tour - renderer stress and Frame Graph",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = Command::START_TOUR_9,
			.m_Name = "Help: Tour - complete feature showcase",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
		{
			.m_Command = Command::START_TOUR_10,
			.m_Name = "Help: Tour - editor graph features",
			.m_Shortcut = "",
			.m_Tooltip =
			"Start this guided tour in a fresh document; asks first when yours has unsaved changes.",
		},
	};
	static_assert(std::size(COMMANDS) == static_cast<std::size_t>(Command::COUNT));
	// every bundled tour after the first has its command
	static_assert(
		static_cast<std::size_t>(Command::COUNT) - static_cast<std::size_t>(Command::START_TOUR_2) + 1 ==
		std::size(editor::BUNDLED_TOURS)
	);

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

	void OpenSearch(editor::Workspace& workspace, ui::Vec2 worldPosition, u32 fromSocket)
	{
		workspace.m_IsSearchOpen = true;
		workspace.m_WasSearchJustOpened = true;
		workspace.m_SearchQuery[0] = '\0';
		workspace.m_SearchIndex = 0;
		workspace.m_SearchWorldPosition = worldPosition;
		workspace.m_SearchFromSocket = fromSocket;
		workspace.m_SearchRevision = workspace.m_Document->Revision();
	}

	// The palette with an empty query and its first row chosen.
	void OpenCommandPalette(editor::Workspace& workspace)
	{
		workspace.m_IsPaletteOpen = true;
		workspace.m_WasPaletteJustOpened = true;
		workspace.m_PaletteQuery[0] = '\0';
		workspace.m_PaletteIndex = 0;
	}

	void SelectOnly(editor::Workspace& workspace, u32 node)
	{
		ui::ClearSelection(workspace.m_Canvas);
		workspace.m_Canvas.m_IsNodeSelected.Resize(static_cast<u32>(workspace.m_Document->View().m_Nodes.size()));

		workspace.m_Canvas.m_IsNodeSelected.Set(node);
	}

	// Stores the scale the user chose; the host applies it in the next frame. `scale` NO_UI_SCALE follows the display.
	void ChooseUIScale(editor::Workspace& workspace, f32 scale)
	{
		workspace.m_UIScaleSetting = scale;
		++workspace.m_UIScaleChoiceCount;
	}

	// One step from the scale in use, which is not the saved one when --ui-scale is given.
	void StepUIScale(editor::Workspace& workspace, f32 delta)
	{
		ChooseUIScale(workspace, std::clamp(ui::UIScale() + delta, editor::MIN_UI_SCALE, editor::MAX_UI_SCALE));
	}

	// Earlier / Later state: one step along the undo history, logged, with the selection following what changed.
	void StepHistory(editor::Workspace& workspace, bool isEarlier)
	{
		editor::IDocument& document = *workspace.m_Document;
		ui::CanvasState& canvas = workspace.m_Canvas;
		const undo::UndoHistory* history = document.History();

		if (history != nullptr)
		{
			const u32 current = history->m_Current;

			if (isEarlier ? current > 0 : current + 1 < history->m_Steps.size())
			{
				const u32 target = isEarlier ? current - 1 : current + 1;
				editor::LogToWorkspace
				(
					workspace,
					editor::LogLevel::INFO,
					"%s: state %u (%s)",
					isEarlier ? "Earlier" : "Later",
					target,
					history->m_Steps[target].m_Label
				);

				editor::NavigationSnapshot before;
				CaptureNavigationSnapshot(before, document.View(), canvas);
				document.JumpToStep(target);
				SelectNavigationChanges(before, document.View(), canvas);
			}
		}
	}

	// Shows a window that may be collapsed, or behind others or another tab; one that is not drawn yet comes up in front.
	void BringWindowToFront(const char* name)
	{
		ImGui::SetWindowCollapsed(name, false);
		ImGui::SetWindowFocus(name);
	}

	// The commands of Edit > Preferences, the View settings and the bundled tours after the first.
	void RunSettingsCommand(editor::Workspace& workspace, Command command)
	{
		switch (command)
		{
			case Command::PREFERENCES:
				workspace.m_IsPreferencesOpen = true;
				BringWindowToFront("Preferences");
				break;
			case Command::TOGGLE_IDLE_POWER_SAVE:
				workspace.m_IsIdlePowerSaveEnabled = !workspace.m_IsIdlePowerSaveEnabled;
				break;
			case Command::TOGGLE_PERFORMANCE_HUD:
				workspace.m_PerformancePanel.m_IsHUDVisible = !workspace.m_PerformancePanel.m_IsHUDVisible;
				break;
			case Command::SHOW_PERFORMANCE: BringWindowToFront("Performance"); break;
			case Command::UI_SCALE_INCREASE: StepUIScale(workspace, UI_SCALE_COMMAND_STEP); break;
			case Command::UI_SCALE_DECREASE: StepUIScale(workspace, -UI_SCALE_COMMAND_STEP); break;
			case Command::UI_SCALE_RESET: ChooseUIScale(workspace, editor::NO_UI_SCALE); break;
			case Command::START_TOUR_2:
			case Command::START_TOUR_3:
			case Command::START_TOUR_4:
			case Command::START_TOUR_5:
			case Command::START_TOUR_6:
			case Command::START_TOUR_7:
			case Command::START_TOUR_8:
			case Command::START_TOUR_9:
			case Command::START_TOUR_10:
			{
				const u32 tour = static_cast<u32>(command) - static_cast<u32>(Command::START_TOUR_2) + 1;
				editor::StartBundledTour(workspace, editor::BUNDLED_TOURS[tour].m_FileStem);
				break;
			}
			default: break;
		}
	}

	static void RunUndo(editor::Workspace& workspace)
	{
		editor::IDocument& document = *workspace.m_Document;
		ui::CanvasState& canvas = workspace.m_Canvas;

		if (document.CanUndo())
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Undo: %s", document.UndoLabel());
			editor::NavigationSnapshot before;
			CaptureNavigationSnapshot(before, document.View(), canvas);
			document.Undo();
			SelectNavigationChanges(before, document.View(), canvas);
		}
	}

	static void RunRedo(editor::Workspace& workspace)
	{
		editor::IDocument& document = *workspace.m_Document;
		ui::CanvasState& canvas = workspace.m_Canvas;

		if (document.CanRedo())
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Redo: %s", document.RedoLabel());
			editor::NavigationSnapshot before;
			CaptureNavigationSnapshot(before, document.View(), canvas);
			document.Redo();
			SelectNavigationChanges(before, document.View(), canvas);
		}
	}

	static void DeleteSelectedItems(editor::Workspace& workspace)
	{
		editor::IDocument& document = *workspace.m_Document;
		ui::CanvasState& canvas = workspace.m_Canvas;

		const u32 selectedLink = ui::SelectedLink(canvas, document.View());

		if (selectedLink != ui::INVALID_INDEX)
		{
			document.Disconnect(selectedLink);
		}
		else
		{
			if (ui::SelectedNodeCount(canvas) > 0)
			{
				editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Deleted %u node(s)", ui::SelectedNodeCount(canvas));
			}

			document.DeleteSelection(canvas.m_IsNodeSelected, canvas.m_IsFrameSelected);
		}

		ui::ClearSelection(canvas);
	}

	static void DeleteSelectedNodesAndReconnect(editor::Workspace& workspace)
	{
		editor::IDocument& document = *workspace.m_Document;
		ui::CanvasState& canvas = workspace.m_Canvas;

		// With no node selected there is nothing to do, and a selected link or frame stays selected.
		if (ui::SelectedNodeCount(canvas) > 0)
		{
			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::INFO,
				"Deleted %u node(s) and reconnected around them",
				ui::SelectedNodeCount(canvas)
			);

			document.DeleteAndReconnect(canvas.m_IsNodeSelected);
			ui::ClearSelection(canvas);
		}
	}

	// The commands that change the graph; the search of ADD_NODE changes it once a node is chosen.
	bool IsGraphEdit(Command command)
	{
		const bool isRemoving =
			command == Command::DELETE_SELECTION || command == Command::DELETE_AND_RECONNECT || command == Command::CUT;

		const bool isAdding = command == Command::ADD_NODE || command == Command::PASTE || command == Command::DUPLICATE;

		return isRemoving || isAdding || command == Command::BYPASS || command == Command::FRAME_SELECTION;
	}

	void RunCommand(editor::Workspace& workspace, Command command)
	{
		// The keyboard goes along with an edit, so that the next Ctrl+Z takes that edit back and not one of the Outliner. A
		// menu, or the palette when it closes, would give the keyboard back to the panel that had it before.
		if (IsGraphEdit(command))
		{
			ImGui::SetWindowFocus("Graph");
		}

		editor::IDocument& document = *workspace.m_Document;
		ui::CanvasState& canvas = workspace.m_Canvas;

		switch (command)
		{
			case Command::UNDO: RunUndo(workspace); break;
			case Command::REDO: RunRedo(workspace); break;
			case Command::EARLIER:
			case Command::LATER: StepHistory(workspace, command == Command::EARLIER); break;
			case Command::SHOW_HISTORY: BringWindowToFront("History"); break;
			case Command::START_TOUR: StartDefaultTour(workspace); break;
			case Command::SHOW_SHORTCUTS:
				workspace.m_IsShortcutsWindowOpen = true;
				BringWindowToFront(editor::SHORTCUTS_WINDOW_NAME);
				break;
			case Command::FIT_ALL: ui::FitView(canvas, document.View(), false); break;
			case Command::FIT_SELECTION: ui::FitView(canvas, document.View(), true); break;
			case Command::SELECT_ALL: ui::SelectAll(canvas, document.View()); break;
			case Command::DELETE_SELECTION: DeleteSelectedItems(workspace); break;
			case Command::DELETE_AND_RECONNECT: DeleteSelectedNodesAndReconnect(workspace); break;
			case Command::CUT: CutSelectedNodes(workspace); break;
			case Command::COPY: CopySelectedNodes(workspace); break;
			case Command::PASTE: PasteClipboardNodes(workspace, nullptr); break;
			case Command::DUPLICATE: DuplicateSelectedNodes(workspace); break;
			case Command::BYPASS: document.ToggleFlag(canvas.m_IsNodeSelected, ui::NODE_BYPASSED); break;
			case Command::FRAME_SELECTION: document.WrapInFrame(canvas.m_IsNodeSelected, "Frame"); break;
			case Command::ADD_NODE: OpenSearch(workspace, workspace.m_GraphCenterWorld, ui::INVALID_INDEX); break;
			case Command::TOGGLE_MINIMAP:
				workspace.m_CanvasOptions.m_ShowMinimap = !workspace.m_CanvasOptions.m_ShowMinimap;
				break;
			case Command::TOGGLE_GRID: workspace.m_CanvasOptions.m_ShowGrid = !workspace.m_CanvasOptions.m_ShowGrid; break;
			case Command::RESET_LAYOUT: workspace.m_ShouldResetLayout = true; break;
			case Command::SCENE_MATERIAL:
				// a material graph, which can be saved; without the material compiler the demo graph stands in
				editor::RequestDiscard
				(
					workspace,
					editor::DiscardAction::NEW_SCENE,
					editor::IsMaterialSceneAvailable() ? "pbr" : "material"
				);

				break;
			case Command::SCENE_STRESS: editor::RequestDiscard(workspace, editor::DiscardAction::NEW_SCENE, "stress"); break;
			case Command::SCENE_SHOWCASE:
				editor::RequestDiscard(workspace, editor::DiscardAction::NEW_SCENE, "showcase");
				break;
			case Command::SCENE_EMPTY:
				editor::RequestDiscard(workspace, editor::DiscardAction::NEW_SCENE, "material_empty");
				break;
			case Command::IMPORT_MATERIALX:
				editor::RequestDiscard(workspace, editor::DiscardAction::IMPORT_MATERIALX, "");
				break;
			case Command::EXPORT_MATERIALX: workspace.m_FileRequest = editor::FileRequest::EXPORT_MATERIALX; break;
			case Command::NEW_DOCUMENT:
				editor::RequestDiscard(workspace, editor::DiscardAction::NEW_SCENE, editor::NEW_DOCUMENT_SCENE);
				break;
			case Command::OPEN_DOCUMENT: editor::RequestDiscard(workspace, editor::DiscardAction::OPEN_DOCUMENT, ""); break;
			case Command::SAVE_DOCUMENT: editor::SaveOpenDocument(workspace); break;
			case Command::SAVE_DOCUMENT_AS: workspace.m_FileRequest = editor::FileRequest::SAVE_DOCUMENT; break;
			default: RunSettingsCommand(workspace, command); break;
		}
	}

	// A command picked in a menu or the palette, which give the keyboard back to the panel that had it: one that steps
	// the graph's history or selects its nodes takes the keyboard to the graph, as an edit does, so that Ctrl+Z or
	// Delete next acts there and not on the Outliner.
	void RunPickedCommand(editor::Workspace& workspace, Command command)
	{
		const bool isStepBack = command == Command::UNDO || command == Command::EARLIER;
		const bool isStepForth = command == Command::REDO || command == Command::LATER;

		if (isStepBack || isStepForth || command == Command::SELECT_ALL)
		{
			ImGui::SetWindowFocus("Graph");
		}

		RunCommand(workspace, command);
	}

	bool IsCommandEnabled(const editor::Workspace& workspace, Command command)
	{
		switch (command)
		{
			case Command::UNDO: return workspace.m_Document->CanUndo();
			case Command::REDO: return workspace.m_Document->CanRedo();
			case Command::DELETE_SELECTION: return editor::CanDeleteSelection(workspace);
			case Command::DELETE_AND_RECONNECT:
			case Command::CUT:
			case Command::COPY:
			case Command::DUPLICATE:
			case Command::BYPASS:
			case Command::FRAME_SELECTION:
			case Command::FIT_SELECTION: return ui::SelectedNodeCount(workspace.m_Canvas) > 0;
			case Command::EXPORT_MATERIALX: return editor::CanExportMaterialX(workspace);
			case Command::SAVE_DOCUMENT:
			case Command::SAVE_DOCUMENT_AS: return editor::CanSaveDocument(workspace);
			case Command::OPEN_DOCUMENT: return workspace.m_Engine.m_Registry != nullptr;
			default: return true;
		}
	}

	// View menu: the tooltips switch and the panels it brings forward or shows (History, Performance, the HUD).
	template <typename MenuItem>
	void DrawViewMenuPanelItems(editor::Workspace& workspace, const MenuItem& menuItem)
	{
		ImGui::MenuItem("Tooltips", nullptr, &workspace.m_ShowTooltips);
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Tooltips");

		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ViewTooltipsRect =
			{
				.min = FromImVec2(ImGui::GetItemRectMin()),
				.max = FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		ui::ItemTooltip("Show or hide these explanations everywhere in the editor. Turn them on again here.");

		menuItem("History (undo tree)", Command::SHOW_HISTORY, "");

		menuItem("Performance", Command::SHOW_PERFORMANCE, "");

		ImGui::MenuItem("Performance HUD", nullptr, &workspace.m_PerformancePanel.m_IsHUDVisible);
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Performance HUD");

		ui::ItemTooltip("Show or hide the live frame numbers in the top-right corner (--perf-hud at start).");
	}

	// View menu: opens or closes the system console; greyed out where there is none to open. The host does it.
	void DrawSystemConsoleMenuItem(editor::Workspace& workspace)
	{
		const platform::SystemConsole& console = workspace.m_SystemConsole;

		if (ImGui::MenuItem("Toggle system console", nullptr, console.m_IsShown, console.m_IsAvailable))
		{
			workspace.m_IsSystemConsoleToggleRequested = true;
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Toggle system console");
		ui::ItemTooltip("Open or close a console window that shows what the editor prints from then on.\n"
						"Close it here: closing the window itself can end the editor.");
	}

	// Writes a new compile result (or a new error count) of the document's material to the Log once.
	void LogMaterialCompile(editor::Workspace& workspace)
	{
		const editor::MaterialResult* material = workspace.m_Document->Material();

		if (material == nullptr ||
			(material->m_Version == workspace.m_LastCompileVersion &&
				material->m_ErrorCount == workspace.m_LastErrorCount))
		{
			return;
		}

		if (material->m_IsOk)
		{
			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::OK,
				"Compiled material: %u instructions, %.2f ms",
				material->m_InstructionCount,
				static_cast<double>(material->m_CompileMs)
			);
		}
		else if (material->m_IsEmptyGraph)
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "%s", editor::EMPTY_GRAPH_HINT);
		}
		else if (material->m_ErrorCount > 0)
		{
			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::ERR,
				"Material does not compile: %u diagnostic(s)%s",
				material->m_ErrorCount,
				editor::HasGoodCompile(*material) ? ", showing the last good result" : ""
			);
		}

		workspace.m_LastCompileVersion = material->m_Version;
		workspace.m_LastErrorCount = material->m_ErrorCount;
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Dock layout

	void BuildDefaultLayout(ImGuiID dockspace, const ImGuiViewport* viewport, f32 bottomFraction)
	{
		ImGui::DockBuilderRemoveNode(dockspace);
		ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
		ImGui::DockBuilderSetNodeSize(dockspace, viewport->WorkSize);
		ImGuiID center = dockspace;
		const ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, DOCK_LEFT_FRACTION, nullptr, &center);

		const ImGuiID right = ImGui::DockBuilderSplitNode
		(
			center,
			ImGuiDir_Right,
			DOCK_RIGHT_FRACTION / (1.0f - DOCK_LEFT_FRACTION),
			nullptr,
			&center
		);

		ImGuiID bottom = ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, bottomFraction, nullptr, &center);

		const ImGuiID bottomLeft = ImGui::DockBuilderSplitNode(bottom, ImGuiDir_Left, DOCK_PREVIEW_FRACTION, nullptr, &bottom);

		ImGuiID leftBottom = left;
		const ImGuiID leftTop = ImGui::DockBuilderSplitNode(left, ImGuiDir_Up, DOCK_LEFT_TOP_FRACTION, nullptr, &leftBottom);

		ImGui::DockBuilderDockWindow("Library", leftTop);
		ImGui::DockBuilderDockWindow("Outliner", leftBottom);
		ImGui::DockBuilderDockWindow("Inspector", right);
		ImGui::DockBuilderDockWindow("Viewport", bottomLeft);
		ImGui::DockBuilderDockWindow("Log", bottom);
		// a tab beside the Log (not the Outliner: it stays visible)
		ImGui::DockBuilderDockWindow("History", bottom);
		ImGui::DockBuilderDockWindow("Renderer Stress", bottom);
		ImGui::DockBuilderDockWindow("Model Viewer", bottom);
		ImGui::DockBuilderDockWindow("Frame Graph", bottom); // a tab beside the log
		ImGui::DockBuilderDockWindow("Performance", bottom);
		ImGui::DockBuilderDockWindow("Graph", center);

		if (ImGuiDockNode* node = ImGui::DockBuilderGetNode(center))
		{
			node->SetLocalFlags(static_cast<ImGuiDockNodeFlags>(ImGuiDockNodeFlags_HiddenTabBar));
		}

		ImGui::DockBuilderFinish(dockspace);
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Menu bar and status bar

	struct AutosaveChoice
	{
		const char* m_Label;
		u32 m_Seconds;
	};

	constexpr u32 SECONDS_PER_MINUTE = 60;

	// The intervals of File > Autosave. The settings file takes any number of seconds.
	constexpr AutosaveChoice AUTOSAVE_CHOICES[] =
	{
		{ .m_Label = "Off", .m_Seconds = editor::AUTOSAVE_OFF },
		{ .m_Label = "Every minute", .m_Seconds = SECONDS_PER_MINUTE },
		{ .m_Label = "Every 2 minutes", .m_Seconds = editor::DEFAULT_AUTOSAVE_INTERVAL_SECONDS },
		{ .m_Label = "Every 5 minutes", .m_Seconds = 5 * SECONDS_PER_MINUTE },
		{ .m_Label = "Every 10 minutes", .m_Seconds = 10 * SECONDS_PER_MINUTE },
	};
	constexpr const char* AUTOSAVE_TOOLTIP =
		"How often unsaved changes of a material graph are copied to an autosave file; the Log names the file. "
		"With Off a copy is still written when the run may end without a question. Your own file is only written by Save.";

	void DrawAutosaveMenu(editor::Workspace& workspace)
	{
		const bool isMenuOpen = ImGui::BeginMenu("Autosave");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/Autosave");

		if (!isMenuOpen)
		{
			ui::ItemTooltip(AUTOSAVE_TOOLTIP);

			return;
		}

		for (const AutosaveChoice& choice : AUTOSAVE_CHOICES)
		{
			const bool isChosen = workspace.m_AutosaveIntervalSeconds == choice.m_Seconds;

			if (ImGui::MenuItem(choice.m_Label, nullptr, isChosen))
			{
				workspace.m_AutosaveIntervalSeconds = choice.m_Seconds;
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/##autosave");
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/##autosave/%s", choice.m_Label);
			ui::ItemTooltip(AUTOSAVE_TOOLTIP);
		}

		ImGui::EndMenu();
	}

	// When the test probe waits for the menu item `label`, records the rectangle of the item drawn last.
	void NoteProbedMenuItem(editor::Workspace& workspace, const char* label)
	{
		if (workspace.m_Probe == nullptr)
		{
			return;
		}

		const char* const probedLabel = workspace.m_Probe->m_CommandMenuItemLabel;

		if (probedLabel == nullptr)
		{
			return;
		}

		const bool isProbed = std::strcmp(label, probedLabel) == 0;

		if (!isProbed)
		{
			return;
		}

		workspace.m_Probe->m_CommandMenuItemRect =
		{
			.min = FromImVec2(ImGui::GetItemRectMin()),
			.max = FromImVec2(ImGui::GetItemRectMax()),
		};
	}

	// File > Open recent: one item per file, newest first.
	void DrawRecentFilesMenu(editor::Workspace& workspace)
	{
		const bool hasRecentFiles = !workspace.m_RecentFiles.empty();
		bool isEnabled = false;

		if (hasRecentFiles)
		{
			isEnabled = IsCommandEnabled(workspace, Command::OPEN_DOCUMENT);
		}

		const bool isMenuOpen = ImGui::BeginMenu("Open recent", isEnabled);
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/Open recent");

		if (!isMenuOpen)
		{
			ui::ItemTooltip("The material graphs opened or saved last, newest first.");

			return;
		}

		// The request comes after the loop: it may change the list.
		std::string chosenPath;

		for (std::size_t i = 0; i < workspace.m_RecentFiles.size(); ++i)
		{
			ImGui::PushID(static_cast<int>(i));

			if (editor::DrawPathMenuItem(workspace.m_RecentFiles[i].c_str()))
			{
				chosenPath = workspace.m_RecentFiles[i];
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Selectable/##path");
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Selectable/##path/%s", workspace.m_RecentFiles[i].c_str());
			ui::ItemTooltip("Open this file; asks first when there are unsaved changes.");
			ImGui::PopID();
		}

		ImGui::EndMenu();

		if (!chosenPath.empty())
		{
			RequestOpenRecentDocument(workspace, chosenPath.c_str());
		}
	}

	// A palette row at the UI scale.
	f32 RowHeight()
	{
		return ui::Scaled(ROW_HEIGHT);
	}

	// ImGuiStyleVar_WindowPadding of x, y pixels at UI scale 1 (ui::Scaled); pop it with ImGui::PopStyleVar.
	void PushScaledWindowPadding(f32 x, f32 y)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(ui::Scaled(x), ui::Scaled(y)));
	}

	// Help > Tours after the first entry (its command): every other bundled tour (Tour.h BUNDLED_TOURS), then the menu's end.
	void EndToursMenu(editor::Workspace& workspace)
	{
		for (u32 i = 1; i < std::size(editor::BUNDLED_TOURS); ++i)
		{
			if (ImGui::MenuItem(editor::BUNDLED_TOURS[i].m_MenuName))
			{
				editor::StartBundledTour(workspace, editor::BUNDLED_TOURS[i].m_FileStem);
			}

			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/%s", editor::BUNDLED_TOURS[i].m_MenuName);
			ui::ItemTooltip("Start this guided tour in a fresh document; asks first when yours has unsaved changes.");
		}

		ImGui::EndMenu();
	}

	// Edit menu after the undo items: the node clipboard, selection and deletion, then the preferences.
	template <typename MenuItem>
	void DrawEditNodeItems(const MenuItem& menuItem)
	{
		menuItem("Cut", Command::CUT, "Ctrl+X");
		menuItem("Copy", Command::COPY, "Ctrl+C");
		menuItem("Paste", Command::PASTE, "Ctrl+V");
		menuItem("Duplicate", Command::DUPLICATE, "Shift+D");
		ImGui::Separator();
		menuItem("Select all", Command::SELECT_ALL, "A");
		menuItem("Delete", Command::DELETE_SELECTION, "X");
		menuItem("Delete and reconnect", Command::DELETE_AND_RECONNECT, "Ctrl+Delete");
		ImGui::Separator();
		menuItem("Preferences...", Command::PREFERENCES, "");
	}

	// File > Bundled Examples: the five MaterialX examples of Examples/ (assets/Examples on Android), opened without a file dialog.
	void DrawBundledExamplesMenu(editor::Workspace& workspace)
	{
		static constexpr const char* BUNDLED_EXAMPLES[] =
		{
			"01_BrushedCopper.mtlx",
			"02_GlossyCarPaint.mtlx",
			"03_EmissiveEnergyCore.mtlx",
			"04_MatteCeramic.mtlx",
			"05_ProceduralAnodizedMetal.mtlx",
		};

		const bool isMenuOpen = ImGui::BeginMenu("Bundled Examples");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/Bundled Examples");

		if (!isMenuOpen)
		{
			return;
		}

		for (const char* example : BUNDLED_EXAMPLES)
		{
			if (ImGui::MenuItem(example))
			{
				// it replaces the document: unsaved changes are asked about first, as for Import MaterialX
				const std::string path = editor::BundledExamplePath(workspace, example);
				editor::RequestDiscard(workspace, editor::DiscardAction::IMPORT_MATERIALX_FILE, path.c_str());
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/##example");
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/##example/%s", example);
			ui::ItemTooltip("Open this MaterialX example in place of the open graph.");
		}

		ImGui::EndMenu();
	}

	template <typename MenuItem>
	static void DrawFileMenu(editor::Workspace& workspace, const MenuItem& menuItem)
	{
		const bool isFileMenuOpen = ImGui::BeginMenu("File");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/File");

		if (isFileMenuOpen)
		{
			menuItem("New document", Command::NEW_DOCUMENT, "Ctrl+N");
			menuItem("New: Material scene", Command::SCENE_MATERIAL, "");
			menuItem("New: Stress scene (200 nodes)", Command::SCENE_STRESS, "");
			menuItem("New: Showcase scene", Command::SCENE_SHOWCASE, "");
			menuItem("New: Empty", Command::SCENE_EMPTY, "");
			ImGui::Separator();
			menuItem("Open document...", Command::OPEN_DOCUMENT, "Ctrl+O");
			DrawRecentFilesMenu(workspace);
			menuItem("Save document", Command::SAVE_DOCUMENT, "Ctrl+S");
			menuItem("Save document as...", Command::SAVE_DOCUMENT_AS, "Ctrl+Shift+S");
			DrawAutosaveMenu(workspace);
			ImGui::Separator();
			menuItem("Import MaterialX...", Command::IMPORT_MATERIALX, "");
			DrawBundledExamplesMenu(workspace);
			menuItem("Export MaterialX...", Command::EXPORT_MATERIALX, "");
			ImGui::Separator();

			if (ImGui::MenuItem("Quit", editor::QUIT_SHORTCUT))
			{
				editor::RequestDiscard(workspace, editor::DiscardAction::QUIT, "");
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Quit");

			ui::ItemTooltip("Close the editor; asks first when the document or the Outliner scene has unsaved changes.");

			ImGui::EndMenu();
		}
		else
		{
			ui::ItemTooltip("New, open and save a material graph, MaterialX import and export, quit.");
		}
	}

	template <typename MenuItem>
	static void DrawEditMenu(editor::Workspace& workspace, const MenuItem& menuItem)
	{
		const bool isEditMenuOpen = ImGui::BeginMenu("Edit");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/Edit");

		if (!isEditMenuOpen && workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_EditMenuRect =
			{
				.min = FromImVec2(ImGui::GetItemRectMin()),
				.max = FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		if (isEditMenuOpen)
		{
			char label[96];
			std::snprintf
			(
				label,
				sizeof(label),
				workspace.m_Document->CanUndo() ? "Undo %s" : "Undo",
				workspace.m_Document->UndoLabel()
			);

			if (ImGui::MenuItem(label, "Ctrl+Z", false, workspace.m_Document->CanUndo()))
			{
				RunPickedCommand(workspace, Command::UNDO);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Undo");
			NoteProbedMenuItem(workspace, "UNDO");

			ui::ItemTooltip(CommandTooltip(Command::UNDO));
			std::snprintf
			(
				label,
				sizeof(label),
				workspace.m_Document->CanRedo() ? "Redo %s" : "Redo",
				workspace.m_Document->RedoLabel()
			);

			if (ImGui::MenuItem(label, "Ctrl+Shift+Z", false, workspace.m_Document->CanRedo()))
			{
				RunPickedCommand(workspace, Command::REDO);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Redo");
			NoteProbedMenuItem(workspace, "REDO");

			ui::ItemTooltip(CommandTooltip(Command::REDO));
			menuItem("Earlier state", Command::EARLIER, "Ctrl+Alt+Z");
			menuItem("Later state", Command::LATER, "Ctrl+Alt+Shift+Z");
			ImGui::Separator();
			DrawEditNodeItems(menuItem);
			ImGui::EndMenu();
		}
		else
		{
			ui::ItemTooltip("Undo, redo, move through the undo tree, copy and paste nodes, select and delete.");
		}
	}

	template <typename MenuItem>
	static void DrawViewMenu(editor::Workspace& workspace, const MenuItem& menuItem)
	{
		const bool isViewMenuOpen = ImGui::BeginMenu("View");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/View");

		if (!isViewMenuOpen && workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ViewMenuRect =
			{
				.min = FromImVec2(ImGui::GetItemRectMin()),
				.max = FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		if (isViewMenuOpen)
		{
			menuItem("Fit all", Command::FIT_ALL, "Home");
			menuItem("Fit selection", Command::FIT_SELECTION, ".");
			ImGui::Separator();
			ImGui::MenuItem("Minimap", nullptr, &workspace.m_CanvasOptions.m_ShowMinimap);
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Minimap");

			if (workspace.m_Probe != nullptr)
			{
				workspace.m_Probe->m_ViewMinimapRect =
				{
					.min = FromImVec2(ImGui::GetItemRectMin()),
					.max = FromImVec2(ImGui::GetItemRectMax()),
				};
			}

			ui::ItemTooltip(CommandTooltip(Command::TOGGLE_MINIMAP));
			ImGui::MenuItem("Grid", nullptr, &workspace.m_CanvasOptions.m_ShowGrid);
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Grid");

			if (workspace.m_Probe != nullptr)
			{
				workspace.m_Probe->m_ViewGridRect =
				{
					.min = FromImVec2(ImGui::GetItemRectMin()),
					.max = FromImVec2(ImGui::GetItemRectMax()),
				};
			}

			ui::ItemTooltip(CommandTooltip(Command::TOGGLE_GRID));
			ImGui::MenuItem("Zoom controls and status", nullptr, &workspace.m_CanvasOptions.m_ShowOverlays);
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Zoom controls and status");

			if (workspace.m_Probe != nullptr)
			{
				workspace.m_Probe->m_ViewOverlaysRect =
				{
					.min = FromImVec2(ImGui::GetItemRectMin()),
					.max = FromImVec2(ImGui::GetItemRectMax()),
				};
			}

			ui::ItemTooltip("Show or hide the zoom buttons and the status text on the canvas.");
			DrawViewMenuPanelItems(workspace, menuItem);
			DrawSystemConsoleMenuItem(workspace);

			ImGui::Separator();
			menuItem("Reset panel layout", Command::RESET_LAYOUT, "");
			ImGui::EndMenu();
		}
		else
		{
			ui::ItemTooltip("Fit the graph view, show or hide the canvas helpers, reset the panel layout.");
		}
	}

	template <typename MenuItem>
	static void DrawNodeMenu(editor::Workspace& workspace, const MenuItem& menuItem)
	{
		const bool isNodeMenuOpen = ImGui::BeginMenu("Node");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/Node");

		if (!isNodeMenuOpen && workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_NodeMenuRect =
			{
				.min = FromImVec2(ImGui::GetItemRectMin()),
				.max = FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		if (isNodeMenuOpen)
		{
			menuItem("Add node...", Command::ADD_NODE, "Shift+A");
			menuItem("Bypass", Command::BYPASS, "M");
			menuItem("Frame selection", Command::FRAME_SELECTION, "Ctrl+J");
			ImGui::EndMenu();
		}
		else
		{
			ui::ItemTooltip("Add a node, or bypass or frame the selected nodes.");
		}
	}

	template <typename MenuItem>
	static void DrawHelpMenu(editor::Workspace& workspace, const MenuItem& menuItem)
	{
		const bool isHelpMenuOpen = ImGui::BeginMenu("Help");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/Help");

		if (isHelpMenuOpen)
		{
			if (ImGui::MenuItem("Command palette...", "Ctrl+P"))
			{
				OpenCommandPalette(workspace);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Command palette...");
			ui::ItemTooltip("Search the commands by name and run one (Ctrl+P).");
			menuItem("Keyboard shortcuts", Command::SHOW_SHORTCUTS, "F1");

			const bool isToursMenuOpen = ImGui::BeginMenu("Tours");
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/Tours");

			if (isToursMenuOpen)
			{
				menuItem(editor::BUNDLED_TOURS[0].m_MenuName, Command::START_TOUR, "");
				EndToursMenu(workspace);
			}
			else
			{
				ui::ItemTooltip("Start a guided tour of the editor.");
			}

			ImGui::EndMenu();
		}
		else
		{
			ui::ItemTooltip("The command palette, the keyboard shortcuts and the guided tours.");
		}
	}

	static void DrawCompileStatusChip(editor::Workspace& workspace)
	{
		// right side: compile status chip
		char chipText[96] = "Compile: not a material graph";
		u32 chipColor = ui::ThemeColor(ui::ColorRole::TEXT_DIMMED);

		if (const editor::MaterialResult* material = workspace.m_Document->Material())
		{
			if (material->m_IsOk)
			{
				chipColor = ui::ThemeColor(ui::ColorRole::STATUS_OK);
				std::snprintf
				(
					chipText,
					sizeof(chipText),
					"Compile: OK %.2f ms, %u instr",
					static_cast<double>(material->m_CompileMs),
					material->m_InstructionCount
				);
			}
			else if (material->m_IsEmptyGraph)
			{
				std::snprintf(chipText, sizeof(chipText), "%s", editor::EMPTY_GRAPH_HINT);
			}
			else
			{
				std::snprintf(chipText, sizeof(chipText), "Compile: %u error(s)", material->m_ErrorCount);

				chipColor = ui::ThemeColor(ui::ColorRole::STATUS_ERROR);
			}
		}

		const char* chip = chipText;
		const f32 chipWidth = ImGui::CalcTextSize(chip).x + ui::Scaled(STATUS_CHIP_PADDING);
		// At the right edge, but never over the menus: in a narrow window the end of the text is cut instead.
		const f32 chipX = ImGui::GetWindowWidth() - chipWidth - ui::Scaled(STATUS_CHIP_MARGIN);
		ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), chipX));
		const f32 chipLeft = ImGui::GetCursorScreenPos().x;
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ui::Scaled(STATUS_CHIP_TEXT_INDENT));
		ImGui::TextDisabled("%s", chip);

		// The dot stands level with the text, wherever the menu bar put it.
		const f32 textCenterY = (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f;
		const ImVec2 chipDotCenter(chipLeft + ui::Scaled(STATUS_CHIP_DOT_X), textCenterY);
		DrawDot(ImGui::GetWindowDrawList(), chipDotCenter, ui::Scaled(STATUS_CHIP_DOT_RADIUS), chipColor);
	}

	void DrawMenuBar(editor::Workspace& workspace)
	{
		if (!ImGui::BeginMainMenuBar())
		{
			return;
		}

		const ui::Fonts& fonts = ui::GetFonts();
		ImGui::PushFont(fonts.m_Bold, HEADING_FONT_SIZE);
		ImGui::TextColored(ToImVec4(ui::ThemeColor(ui::ColorRole::ACCENT)), "PrismLab");
		ImGui::PopFont();
		ImGui::Dummy(ImVec2(ui::Scaled(6.0f), 0.0f));
		auto menuItem = [&](const char* label, Command command, const char* shortcut)
		{
			if (ImGui::MenuItem(label, shortcut, false, IsCommandEnabled(workspace, command)))
			{
				RunPickedCommand(workspace, command);
			}

			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/%s", label);
			NoteProbedMenuItem(workspace, label);

			ui::ItemTooltip(CommandTooltip(command));
		};

		DrawFileMenu(workspace, menuItem);

		DrawEditMenu(workspace, menuItem);

		DrawViewMenu(workspace, menuItem);

		DrawNodeMenu(workspace, menuItem);

		DrawHelpMenu(workspace, menuItem);

		DrawCompileStatusChip(workspace);
		ImGui::EndMainMenuBar();
	}

	void DrawStatusBar(editor::Workspace& workspace)
	{
		PushScaledWindowPadding(STATUS_BAR_PADDING_X, 5.0f);
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ToImVec4(ui::ThemeColor(ui::ColorRole::TITLE_BACKGROUND)));

		const ImGuiWindowFlags flags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings;
		const bool isOpen = ImGui::BeginViewportSideBar
		(
			"##statusbar",
			ImGui::GetMainViewport(),
			ImGuiDir_Down,
			ui::Scaled(STATUS_BAR_HEIGHT),
			flags
		);

		if (isOpen)
		{
			ImDrawList* drawList = ImGui::GetWindowDrawList();
			const ImVec2 origin = ImGui::GetCursorScreenPos();
			DrawDot
			(
				drawList,
				ImVec2(origin.x + ui::Scaled(READY_DOT_X), origin.y + ImGui::GetTextLineHeight() * 0.5f),
				ui::Scaled(READY_DOT_RADIUS),
				ui::ThemeColor(ui::ColorRole::STATUS_OK)
			);

			ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ui::Scaled(READY_TEXT_INDENT));
			ImGui::TextUnformatted("Ready");
			ImGui::SameLine();
			ImGui::TextDisabled("   %s%s", workspace.m_Document->Name(), workspace.m_Document->IsModified() ? " *" : "");

			const u32 selectedCount = ui::SelectedNodeCount(workspace.m_Canvas);

			if (selectedCount > 0)
			{
				ImGui::SameLine();
				ImGui::TextDisabled("   %u selected", selectedCount);
			}

			// the same numbers as the Performance panel and its HUD; the host's own estimate until the first frame is measured
			const editor::PerformancePanel& performance = workspace.m_PerformancePanel;
			const bool hasReadout = performance.m_SampleSerial > 0;
			const f32 canvasMs = hasReadout ? performance.m_Readout.m_CanvasMs : workspace.m_Canvas.m_Stats.m_CpuMilliseconds;
			const f32 framesPerSecond = hasReadout ? performance.m_Readout.m_FramesPerSecond : workspace.m_FramesPerSecond;

			char framesText[32] = "";

			if (workspace.m_ShouldShowFramesPerSecond)
			{
				std::snprintf(framesText, sizeof(framesText), "   %.0f fps", static_cast<double>(framesPerSecond));
			}

			char rightText[160];
			const ui::CanvasStats& stats = workspace.m_Canvas.m_Stats;
			char counts[64];
			ui::FormatGraphCounts(counts, sizeof(counts), stats);
			std::snprintf
			(
				rightText,
				sizeof(rightText),
				"%d%%   %s   canvas %.2f ms%s",
				static_cast<int>(std::lround(workspace.m_Canvas.m_View.m_Zoom * 100.0f)),
				counts,
				static_cast<double>(canvasMs),
				framesText
			);

			ImGui::SameLine();
			// At the right edge, but never over the text on the left: in a narrow window its end is cut instead.
			const f32 rightTextX =
				ImGui::GetWindowWidth() - ImGui::CalcTextSize(rightText).x - ui::Scaled(STATUS_BAR_PADDING_X);

			ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), rightTextX));

			ImGui::TextDisabled("%s", rightText);
		}

		ImGui::End();
		ImGui::PopStyleColor();
		ImGui::PopStyleVar();
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Panels

	const std::vector<editor::ShortcutRow>& CachedKeyboardShortcutRows()
	{
		// The COMMANDS table and the gestures never change at run time: built and sorted once, on first use.
		static const std::vector<editor::ShortcutRow> rows = editor::KeyboardShortcutRows();

		return rows;
	}

	// One filter pass over the types counts every category (`filter` null: no filter).
	void CountLibraryCategories(
		const std::vector<editor::NodeType>& nodeTypes,
		const char* filter,
		u32 (&counts)[LIBRARY_CATEGORY_SLOTS]
	)
	{
		for (const editor::NodeType& nodeType : nodeTypes)
		{
			const u32 slot = static_cast<u32>(nodeType.m_Category);

			if (slot >= LIBRARY_CATEGORY_SLOTS)
			{
				continue;
			}

			bool isListed = true;

			if (filter != nullptr)
			{
				isListed = editor::TypeMatches(nodeType, filter);
			}

			if (isListed)
			{
				++counts[slot];
			}
		}
	}

	// The tooltip of the library row just drawn; its 512-byte text is formatted only for the row under the pointer.
	void DrawLibraryTooltip(const editor::NodeType& nodeType)
	{
		if (!ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			return;
		}

		char tooltip[LIBRARY_TOOLTIP_CAPACITY];
		std::snprintf
		(
			tooltip,
			sizeof(tooltip),
			"%s\nClick to add it at the centre of the graph view, or drag it onto the graph.",
			nodeType.m_Description
		);

		ui::ItemTooltip(tooltip);
	}

	static bool DrawLibraryCategoryHeader(editor::Workspace& workspace, ui::NodeCategory category, u32 count, bool isFiltering)
	{
		// A search has its own headers, so that the ones the user closed are closed again after it. The header itself has no
		// text: the square and the name are drawn over it, one after the other.
		char header[16];
		std::snprintf(header, sizeof(header), "###%s%d", isFiltering ? "found" : "cat", static_cast<int>(category));

		if (isFiltering)
		{
			ImGui::SetNextItemOpen(true, ImGuiCond_Always);
		}

		const bool isOpen = ImGui::TreeNodeEx
		(
			header,
			ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_Framed | ImGuiTreeNodeFlags_SpanAvailWidth
		);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/TreeNodeEx/(dynamic)");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/TreeNodeEx/%s", ui::NodeCategoryName(category));

		const ImGuiStyle& style = ImGui::GetStyle();
		const ImVec2 itemMin = ImGui::GetItemRectMin();
		const ImVec2 itemMax = ImGui::GetItemRectMax();
		const f32 midY = (itemMin.y + itemMax.y) * 0.5f;
		const f32 arrowRight = itemMin.x + style.FramePadding.x + ImGui::GetFontSize(); // the arrow is one letter height wide
		const f32 swatchLeft = arrowRight + ui::Scaled(CATEGORY_SWATCH_GAP);
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		DrawCategorySwatch(drawList, swatchLeft, midY, ui::Scaled(CATEGORY_SWATCH_SIDE), category);

		char title[64];
		std::snprintf(title, sizeof(title), "%s  (%u)", ui::NodeCategoryName(category), count);
		const f32 titleLeft = swatchLeft + ui::Scaled(CATEGORY_SWATCH_SIDE + CATEGORY_SWATCH_GAP);
		const f32 titleRight = itemMax.x - style.FramePadding.x;
		const f32 halfFont = ImGui::GetFontSize() * 0.5f;
		ImGui::RenderTextEllipsis
		(
			drawList,
			ImVec2(titleLeft, midY - halfFont),
			ImVec2(titleRight, midY + halfFont),
			titleRight,
			title,
			nullptr,
			nullptr
		);

		ui::ItemTooltip("Show or hide the nodes of this category; while a search is typed, matching categories stay open.");

		return isOpen;
	}

	static void DrawLibraryRow(editor::Workspace& workspace, const editor::NodeType& nodeType, u32 i)
	{
		ImGui::PushID(static_cast<int>(i));
		const ImVec2 rowMin = ImGui::GetCursorScreenPos();
		const f32 rowWidth = ImGui::GetContentRegionAvail().x;

		if (ImGui::Selectable("##kind", false, ImGuiSelectableFlags_None, ImVec2(0.0f, ui::Scaled(ROW_HEIGHT - 2.0f))))
		{
			const ui::Vec2 position =
				editor::ChooseFreePosition(workspace.m_GraphCenterWorld, workspace.m_Document->View().m_Nodes);

			const u32 node = workspace.m_Document->AddNode(i, position);

			SelectOnly(workspace, node);
			editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Added %s", nodeType.m_Name);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Selectable/##kind");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Selectable/##kind/%s", nodeType.m_Name);

		if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceAllowNullID))
		{
			ImGui::SetDragDropPayload("NODE_TYPE", &i, sizeof(i));
			ImGui::TextUnformatted(nodeType.m_Name);
			ImGui::EndDragDropSource();
		}

		DrawLibraryTooltip(nodeType);
		ImDrawList* rowDrawList = ImGui::GetWindowDrawList();
		const f32 centerY = rowMin.y + ui::Scaled(ROW_HEIGHT - 2.0f) * 0.5f;
		const f32 firstDotX = rowMin.x + rowWidth - ui::Scaled(LIBRARY_DOT_EDGE);
		const std::size_t outputCount = nodeType.m_Outputs.size();
		const f32 dotsLeftX = outputCount == 0
			? firstDotX
			: firstDotX - static_cast<f32>(outputCount - 1) * ui::Scaled(LIBRARY_DOT_STEP) - ui::Scaled(LIBRARY_DOT_RADIUS);

		// The name ends with "..." before the leftmost output dot, so a long name never runs under the dots.
		const f32 nameMaxX = dotsLeftX - ui::Scaled(LIBRARY_DOT_TEXT_GAP);
		const f32 halfFont = ImGui::GetFontSize() * 0.5f;
		ImGui::PushStyleColor(ImGuiCol_Text, ui::ThemeColor(ui::ColorRole::TEXT));
		ImGui::RenderTextEllipsis
		(
			rowDrawList,
			ImVec2(rowMin.x + ui::Scaled(LIBRARY_ROW_TEXT_X), centerY - halfFont),
			ImVec2(nameMaxX, centerY + halfFont),
			nameMaxX,
			nodeType.m_Name,
			nullptr,
			nullptr
		);

		ImGui::PopStyleColor();

		f32 dotX = firstDotX;

		for (std::size_t o = nodeType.m_Outputs.size(); o-- > 0;)
		{
			DrawDot
			(
				rowDrawList,
				ImVec2(dotX, centerY),
				ui::Scaled(LIBRARY_DOT_RADIUS),
				ui::SocketColor(nodeType.m_Outputs[o].m_Type)
			);

			dotX -= ui::Scaled(LIBRARY_DOT_STEP);
		}

		ImGui::PopID();
	}

	// The rows of the node types of `category` that match the filter (when one is typed).
	void DrawLibraryCategoryRows(
		editor::Workspace& workspace,
		const std::vector<editor::NodeType>& nodeTypes,
		ui::NodeCategory category,
		bool isFiltering
	)
	{
		for (u32 i = 0; i < nodeTypes.size(); ++i)
		{
			const editor::NodeType& nodeType = nodeTypes[i];

			if (nodeType.m_Category != category)
			{
				continue;
			}

			bool isListed = true;

			if (isFiltering)
			{
				isListed = editor::TypeMatches(nodeType, workspace.m_LibraryFilter);
			}

			if (!isListed)
			{
				continue;
			}

			DrawLibraryRow(workspace, nodeType, i);
		}
	}

	void DrawLibrary(editor::Workspace& workspace)
	{
		if (!ImGui::Begin("Library"))
		{
			ImGui::End();

			return;
		}

		ImGui::SetNextItemWidth(-1.0f);
		ImGui::InputTextWithHint
		(
			"##library_filter",
			"Search nodes...",
			workspace.m_LibraryFilter,
			sizeof(workspace.m_LibraryFilter)
		);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/InputTextWithHint/##library_filter");
		ui::ItemTooltip("List only the nodes whose name, category or description contains this text; letter case is ignored.");

		ImGui::Spacing();
		const std::vector<editor::NodeType>& nodeTypes = workspace.m_Document->NodeTypes();
		const bool isFiltering = workspace.m_LibraryFilter[0] != '\0';
		// LAYOUT is left out on purpose: only the Reroute has it, and it is not offered in the Library.
		static constexpr ui::NodeCategory CATEGORY_ORDER[] =
		{
			ui::NodeCategory::INPUT,
			ui::NodeCategory::TEXTURE,
			ui::NodeCategory::COLOR,
			ui::NodeCategory::VECTOR,
			ui::NodeCategory::SHADER,
			ui::NodeCategory::UTILITY,
			ui::NodeCategory::OUTPUT,
		};

		static_assert(
			std::size(CATEGORY_ORDER) + 1 == static_cast<std::size_t>(ui::NodeCategory::COUNT),
			"a new node category must be added to CATEGORY_ORDER or be left out on purpose, like LAYOUT"
		);

		ImGui::BeginChild("##library_list", ImVec2(0, 0), ImGuiChildFlags_None);

		u32 categoryCounts[LIBRARY_CATEGORY_SLOTS] = {};
		CountLibraryCategories(nodeTypes, isFiltering ? workspace.m_LibraryFilter : nullptr, categoryCounts);

		for (ui::NodeCategory category : CATEGORY_ORDER)
		{
			const u32 slot = static_cast<u32>(category);
			const u32 count = slot < LIBRARY_CATEGORY_SLOTS ? categoryCounts[slot] : 0u;

			if (count == 0)
			{
				continue;
			}

			const bool isOpen = DrawLibraryCategoryHeader(workspace, category, count, isFiltering);

			if (!isOpen)
			{
				continue;
			}

			DrawLibraryCategoryRows(workspace, nodeTypes, category, isFiltering);
			ImGui::TreePop();
		}

		ImGui::EndChild();
		ImGui::End();
	}

	void RecordResetButton(editor::Workspace& workspace, u32 socket)
	{
		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ResetButtonRects.push_back(
			{
				.m_Socket = socket,
				.m_Rect = { .min = FromImVec2(ImGui::GetItemRectMin()),
					.max = FromImVec2(ImGui::GetItemRectMax()) },
			});
		}
	}

	// Records the Inspector field just drawn: in the widget table under its call and label (`widgetName`,
	// "Workspace/DragFloat/##f") and under the socket's name, "Workspace/Inspector/<socket name>" (a vector component after
	// the first as "Workspace/Inspector/<socket name>:<component>"), and for the probe of a test that asked for this socket.
	void RecordInspectorSocket(
		editor::Workspace& workspace,
		const char* widgetName,
		const char* socketName,
		u32 socket,
		u32 component
	)
	{
		ui::RecordWidget(&workspace.m_Widgets, widgetName);

		if (component == 0)
		{
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Inspector/%s", socketName);
		}
		else
		{
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Inspector/%s:%u", socketName, component);
		}

		if (workspace.m_Probe != nullptr && workspace.m_Probe->m_InspectorSocket == socket &&
			workspace.m_Probe->m_InspectorComponent == component)
		{
			workspace.m_Probe->m_InspectorSocketRect =
			{
				.min = FromImVec2(ImGui::GetItemRectMin()),
				.max = FromImVec2(ImGui::GetItemRectMax()),
			};
		}
	}

	// The context menu of one component field: reset the component, or the whole input; what it chooses goes into `reset`.
	void DrawComponentContextMenu(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		u32 socketIndex,
		u32 component,
		InspectorReset& reset
	)
	{
		// Recorded before the call: once the popup is open, Dear ImGui's last item is the popup's own window.
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginPopupContextItem/(dynamic)");

		if (!ImGui::BeginPopupContextItem())
		{
			return;
		}

		const editor::IDocument& document = *workspace.m_Document;
		const bool canResetComponent = CanResetSocketComponent(document, view, socketIndex, component);

		if (ImGui::MenuItem(COMPONENT_RESET_LABELS[component], nullptr, false, canResetComponent))
		{
			reset = { .m_Socket = socketIndex, .m_Component = component };
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/(dynamic)");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/%s", COMPONENT_RESET_LABELS[component]);
		ui::ItemTooltip("Put this one component back to the node type's default.");

		const bool canResetSocket = CanResetSocket(document, view, socketIndex);

		if (ImGui::MenuItem("Reset to default", nullptr, false, canResetSocket))
		{
			reset = { .m_Socket = socketIndex, .m_IsWholeSocket = true };
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Reset to default");
		ui::ItemTooltip("Put every component of this input back to the node type's default.");

		ImGui::EndPopup();
	}

	// The fields of an unlinked vector input, one per component under each other. Each has the context menu of a value
	// field on a card; what it chooses goes into `reset`, for after all rows are drawn. The fields are one group, so
	// that what the caller puts beside them stands beside all of them.
	void DrawInspectorVector(editor::Workspace& workspace, const ui::GraphView& view, u32 socketIndex, InspectorReset& reset)
	{
		const ui::SocketRow socket = view.m_Sockets[socketIndex];
		const f32 fieldWidth = ImGui::CalcItemWidth();
		ImGui::BeginGroup();

		for (u32 component = 0; component < ui::ComponentCountOf(socket); ++component)
		{
			ImGui::SetNextItemWidth(fieldWidth);
			ImGui::PushID(static_cast<int>(component));
			f32 value = socket.m_Vector[component];
			const char* format = ui::IsShownByThreeDecimals(static_cast<f64>(value)) ? COMPONENT_FIELD_FORMATS[component]
																					 : COMPONENT_FULL_FORMATS[component];
			const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
			const bool isDragged = ImGui::DragFloat("##v", &value, 0.005f, 0.0f, 0.0f, format);

			RecordInspectorSocket(workspace, "Workspace/DragFloat/##v", socket.m_Name, socketIndex, component);
			ui::EndValueDragWidget(dragInput);

			if (isDragged)
			{
				workspace.m_Document->SetSocketComponent(socketIndex, component, value);
			}

			ui::ValueDragTooltip("Component of this unlinked input; drag to change it in steps of 0.005, double-click to type, "
								 "right-click to reset. No range limit.");

			DrawComponentContextMenu(workspace, view, socketIndex, component, reset);
			ImGui::PopID();
		}

		ImGui::EndGroup();
	}

	static void DrawInspectorColorValue(editor::Workspace& workspace, const ui::SocketRow& socket, u32 socketIndex)
	{
		f32 channels[3] = { socket.m_Color.r, socket.m_Color.g, socket.m_Color.b };
		const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
		constexpr ImGuiColorEditFlags COLOR_FLAGS =
			ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_Float;
		const bool isAboveOne = ui::HasChannelAboveOne(socket.m_Color);
		const ImGuiColorEditFlags rangeFlag = isAboveOne ? ImGuiColorEditFlags_HDR : ImGuiColorEditFlags_None;
		const bool isPicked = ImGui::ColorEdit3("##c", channels, COLOR_FLAGS | rangeFlag);

		RecordInspectorSocket(workspace, "Workspace/ColorEdit3/##c", socket.m_Name, socketIndex, 0);
		ui::EndValueDragWidget(dragInput);

		if (isPicked)
		{
			workspace.m_Document->SetSocketColor(socketIndex, ui::PickedColor(channels, 1.0f));
		}

		ui::DrawDisplaySwatch(ui::PickedColor(channels, 1.0f), ui::ColorEditLayout::BUTTON_ONLY);
		ui::ItemTooltip("Colour of this unlinked input; click to open the colour picker.");
	}

	static void DrawInspectorBoolValue(editor::Workspace& workspace, const ui::SocketRow& socket, u32 socketIndex)
	{
		bool isOn = socket.m_Value > 0.5f;
		const bool isChanged = ImGui::Checkbox("##b", &isOn);
		RecordInspectorSocket(workspace, "Workspace/Checkbox/##b", socket.m_Name, socketIndex, 0);

		if (isChanged)
		{
			workspace.m_Document->SetSocketValue(socketIndex, isOn ? 1.0f : 0.0f);
		}

		ui::ItemTooltip("Value of this unlinked input: on or off.");
	}

	static void DrawInspectorIntValue(editor::Workspace& workspace, const ui::SocketRow& socket, u32 socketIndex)
	{
		int value = ui::SocketValueToInteger(socket.m_Value);
		const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
		const bool isDragged = ImGui::DragInt("##i", &value);
		RecordInspectorSocket(workspace, "Workspace/DragInt/##i", socket.m_Name, socketIndex, 0);
		ui::EndValueDragWidget(dragInput);

		if (isDragged)
		{
			workspace.m_Document->SetSocketValue(socketIndex, static_cast<f32>(value));
		}

		ui::ValueDragTooltip("Whole number of this unlinked input; drag to change it, double-click to type. No range limit.");
	}

	static void DrawInspectorFloatValue(editor::Workspace& workspace, const ui::SocketRow& socket, u32 socketIndex)
	{
		f32 value = socket.m_Value;
		const ui::ValueDragInput dragInput = ui::BeginValueDragWidget();
		const char* const format = ui::IsShownByThreeDecimals(static_cast<f64>(value)) ? "%.3f" : "%.6g";
		const bool isDragged = ImGui::DragFloat("##f", &value, 0.005f, 0.0f, 0.0f, format);

		RecordInspectorSocket(workspace, "Workspace/DragFloat/##f", socket.m_Name, socketIndex, 0);
		ui::EndValueDragWidget(dragInput);

		if (isDragged)
		{
			workspace.m_Document->SetSocketValue(socketIndex, value);
		}

		ui::ValueDragTooltip
		(
			"Value of this unlinked input; drag to change it in steps of 0.005, double-click to type. No range "
			"limit."
		);
	}

	void DrawInspectorSocket(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		u32 socketIndex,
		bool isInput,
		bool isLinked,
		InspectorReset& reset
	)
	{
		const ui::SocketRow& socket = view.m_Sockets[socketIndex];
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		DrawDot
		(
			ImGui::GetWindowDrawList(),
			ImVec2(origin.x + ui::Scaled(INSPECTOR_SOCKET_DOT_X), origin.y + ImGui::GetFrameHeight() * 0.5f),
			ui::Scaled(INSPECTOR_SOCKET_DOT_RADIUS),
			ui::SocketColor(socket.m_Type)
		);

		const f32 columnX = ImGui::GetContentRegionAvail().x * INSPECTOR_NAME_FRACTION + ui::Scaled(INSPECTOR_NAME_PADDING);
		ImGui::Dummy(ImVec2(ui::Scaled(14.0f), 0.0f));
		ImGui::SameLine();
		ui::DrawFieldName(socket.m_Name, columnX);
		// Inputs keep room for the reset button, so a widget does not change width when the button appears.
		const f32 resetWidth = ImGui::CalcTextSize(RESET_BUTTON_LABEL).x + ImGui::GetStyle().FramePadding.x * 2.0f;
		ImGui::SetNextItemWidth(isInput ? -(resetWidth + ImGui::GetStyle().ItemSpacing.x) : -1.0f);

		if (!isInput)
		{
			ImGui::TextDisabled("%s", ui::SocketTypeName(socket.m_Type));
		}
		else if (isLinked)
		{
			ImGui::TextDisabled("linked");
		}
		else if (!socket.m_HasValue)
		{
			ImGui::TextDisabled("%s", ui::SocketTypeName(socket.m_Type));
		}
		else if (socket.m_Type == ui::SocketType::COLOR)
		{
			DrawInspectorColorValue(workspace, socket, socketIndex);
		}
		else if (socket.m_Type == ui::SocketType::BOOL)
		{
			DrawInspectorBoolValue(workspace, socket, socketIndex);
		}
		else if (socket.m_Type == ui::SocketType::INT)
		{
			DrawInspectorIntValue(workspace, socket, socketIndex);
		}
		else if (socket.m_Type == ui::SocketType::VECTOR)
		{
			DrawInspectorVector(workspace, view, socketIndex, reset);
		}
		else
		{
			DrawInspectorFloatValue(workspace, socket, socketIndex);
		}
	}

	static void DrawInspectorEmptyState()
	{
		ImGui::Spacing();
		ImGui::TextDisabled("No node selected");
		ImGui::Spacing();
		ImGui::TextWrapped("Click a node to edit its inputs here. Drag from a socket onto empty canvas to create a connected "
						   "node.");
	}

	static void DrawInspectorTitleBand(const ui::NodeRow& row, const ui::Fonts& fonts)
	{
		const ImVec2 bandOrigin = ImGui::GetCursorScreenPos();
		const f32 w = ImGui::GetContentRegionAvail().x;
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled
		(
			bandOrigin,
			ImVec2(bandOrigin.x + w, bandOrigin.y + ui::Scaled(TITLE_BAND_HEIGHT)),
			ui::ScaleBrightness(ui::NodeCategoryColor(row.m_Category), 0.9f),
			ui::Scaled(TITLE_BAND_ROUNDING)
		);

		ImGui::PushFont(fonts.m_Bold, HEADING_FONT_SIZE);
		drawList->AddText
		(
			ImVec2(bandOrigin.x + ui::Scaled(TITLE_BAND_PADDING_X), bandOrigin.y + ui::Scaled(TITLE_BAND_TITLE_Y)),
			ui::ThemeColor(ui::ColorRole::TEXT),
			row.m_Title
		);

		ImGui::PopFont();
		const char* categoryName = ui::NodeCategoryName(row.m_Category);
		drawList->AddText
		(
			ImVec2
			(
				bandOrigin.x + w - ImGui::CalcTextSize(categoryName).x - ui::Scaled(TITLE_BAND_PADDING_X),
				bandOrigin.y + ui::Scaled(TITLE_BAND_CATEGORY_Y)
			),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT), 170),
			categoryName
		);

		ImGui::Dummy(ImVec2(w, ui::Scaled(TITLE_BAND_SPACE)));
	}

	static void DrawNodeSettingsSection(
		editor::Workspace& workspace,
		const ui::NodeRow& row,
		u32 node,
		editor::PanelScratch& scratch
	)
	{
		if (IsReflectionAvailable(workspace.m_NodeSettingsInspector))
		{
			// Generated from the NodeSettings type table (Source/Reflect): add a tagged field there and it shows up here.
			editor::NodeSettings settings = editor::ReadNodeSettings(row);
			ui::FieldEdits& edits = scratch.m_FieldEdits;
			ui::ClearFieldEdits(edits);
			const bool isNodeSectionOpen = ImGui::CollapsingHeader("Node", ImGuiTreeNodeFlags_DefaultOpen);

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/CollapsingHeader/Node");
			ui::ItemTooltip("Show or hide the settings of the node itself.");

			bool hasNodeEdit = false;

			if (isNodeSectionOpen)
			{
				hasNodeEdit = DrawNodeSettingsInspector(workspace.m_NodeSettingsInspector, settings, edits);
			}

			if (hasNodeEdit)
			{
				// Field-level undo: the document keeps the bytes of each changed field (flags reach the whole selection).
				workspace.m_Document->EditNodeFields(node, workspace.m_Canvas.m_IsNodeSelected, ui::EditsOf(edits));
			}
		}
		else
		{
			bool preview = (row.m_Flags & ui::NODE_SHOW_PREVIEW) != 0;
			bool bypass = (row.m_Flags & ui::NODE_BYPASSED) != 0;
			bool active = (row.m_Flags & ui::NODE_ACTIVE) != 0;

			if (ImGui::Checkbox("Thumbnail", &preview))
			{
				workspace.m_Document->ToggleFlag(workspace.m_Canvas.m_IsNodeSelected, ui::NODE_SHOW_PREVIEW);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Checkbox/Thumbnail");
			ui::ItemTooltip("Show a thumbnail inside the card of each selected node.");
			ImGui::SameLine();

			if (ImGui::Checkbox("Bypass", &bypass))
			{
				workspace.m_Document->ToggleFlag(workspace.m_Canvas.m_IsNodeSelected, ui::NODE_BYPASSED);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Checkbox/Bypass");
			ui::ItemTooltip(CommandTooltip(Command::BYPASS));
			ImGui::SameLine();

			if (ImGui::Checkbox("Preview this", &active))
			{
				workspace.m_Document->SetActiveNode(active ? node : ui::INVALID_INDEX);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Checkbox/Preview this");
			ui::ItemTooltip(PREVIEW_NODE_TOOLTIP);
		}
	}

	// The ids of one socket's widgets: the node's key and the socket's place in the node. An undo or redo that adds or removes
	// another node moves the sockets of the view, and a widget that is held must stay on its input.
	static void PushSocketID(const ui::NodeRow& row, u32 placeInNode)
	{
		ImGui::PushID(static_cast<int>(row.m_Key));
		ImGui::PushID(static_cast<int>(placeInNode));
	}

	static void PopSocketID()
	{
		ImGui::PopID();
		ImGui::PopID();
	}

	static void DrawInspectorInputs(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		const ui::NodeRow& row,
		editor::PanelScratch& scratch,
		InspectorReset& fieldReset
	)
	{
		const std::vector<u32>& changedInputs = scratch.m_ResettableInputs;

		if (row.m_InputCount == 0)
		{
			return;
		}

		const bool isOpen = ImGui::CollapsingHeader("Inputs", ImGuiTreeNodeFlags_DefaultOpen);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/CollapsingHeader/Inputs");
		ui::ItemTooltip("Show or hide the inputs; a linked input takes its value from the link.");

		for (u32 s = 0; isOpen && s < row.m_InputCount; ++s)
		{
			const u32 placeInNode = row.m_OutputCount + s;
			const u32 socket = row.m_FirstSocket + placeInNode;
			PushSocketID(row, placeInNode);
			DrawInspectorSocket(workspace, view, socket, true, scratch.m_LinkedInputs[s] != 0, fieldReset);
			PopSocketID();

			if (std::find(changedInputs.begin(), changedInputs.end(), socket) == changedInputs.end())
			{
				continue;
			}

			// As tall as the widget it resets: one row, or every row of a vector.
			const f32 widgetHeight = ImGui::GetItemRectSize().y;
			ImGui::SameLine();
			PushSocketID(row, placeInNode);

			if (ImGui::Button(RESET_BUTTON_LABEL, ImVec2(0.0f, widgetHeight)))
			{
				scratch.m_SocketsToReset.push_back(socket);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Reset");
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Button/Reset/%s", view.m_Sockets[socket].m_Name);
			RecordResetButton(workspace, socket);
			ui::ItemTooltip("Reset to default");
			PopSocketID();
		}

		if (isOpen)
		{
			ImGui::BeginDisabled(changedInputs.empty());

			if (ImGui::Button("Reset all inputs"))
			{
				scratch.m_SocketsToReset = changedInputs;
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Reset all inputs");
			RecordResetButton(workspace, ui::INVALID_INDEX);
			ImGui::EndDisabled();
			ui::ItemTooltip("Put every unlinked input of this node back to its default, as one undo step.");
		}
	}

	static void DrawInspectorOutputs(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		const ui::NodeRow& row,
		InspectorReset& fieldReset
	)
	{
		if (row.m_OutputCount > 0)
		{
			const bool isOpen = ImGui::CollapsingHeader("Outputs", ImGuiTreeNodeFlags_DefaultOpen);

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/CollapsingHeader/Outputs");
			ui::ItemTooltip("Show or hide the output sockets and their types.");

			for (u32 s = 0; isOpen && s < row.m_OutputCount; ++s)
			{
				PushSocketID(row, s);
				DrawInspectorSocket(workspace, view, row.m_FirstSocket + s, false, false, fieldReset);
				PopSocketID();
			}
		}
	}

	static void ApplyInspectorResets(editor::Workspace& workspace, editor::PanelScratch& scratch, InspectorReset& fieldReset)
	{
		if (!scratch.m_SocketsToReset.empty())
		{
			workspace.m_Document->ResetSocketsToDefault(scratch.m_SocketsToReset);
		}

		if (fieldReset.m_Socket != ui::INVALID_INDEX)
		{
			if (fieldReset.m_IsWholeSocket)
			{
				workspace.m_Document->ResetSocketsToDefault({ &fieldReset.m_Socket, 1 });
			}
			else
			{
				workspace.m_Document->ResetSocketComponent(fieldReset.m_Socket, fieldReset.m_Component);
			}
		}
	}

	// The node the Inspector shows: the first selected one, INVALID_INDEX for none. While a typed value waits for its widget
	// it stays the node of the last frame.
	u32 FindInspectedNode(editor::Workspace& workspace, const ui::GraphView& view)
	{
		editor::PanelScratch& scratch = workspace.m_Scratch;
		const bool isSameDocument = scratch.m_InspectedDocumentSerial == workspace.m_DocumentSerial;
		const bool isTextUnapplied = ui::HasUnappliedText();

		if (isSameDocument && isTextUnapplied && scratch.m_InspectedNodeKey != 0)
		{
			const auto inspected = std::ranges::find(view.m_Nodes, scratch.m_InspectedNodeKey, &ui::NodeRow::m_Key);

			if (inspected != view.m_Nodes.end())
			{
				return static_cast<u32>(inspected - view.m_Nodes.begin());
			}
		}

		// The selection is sized by the canvas: with the Graph panel hidden it can still name nodes that are gone.
		const u32 selected = scratch.m_SelectedNodes.empty() ? ui::INVALID_INDEX : scratch.m_SelectedNodes.front();
		const bool isSelectionValid = selected < view.m_Nodes.size();
		scratch.m_InspectedNodeKey = isSelectionValid ? view.m_Nodes[selected].m_Key : 0;
		scratch.m_InspectedDocumentSerial = workspace.m_DocumentSerial;

		return isSelectionValid ? selected : ui::INVALID_INDEX;
	}

	// FindInspectedNode, and lets go of a widget still held for the node shown before: an undo by key selects another node under
	// a drag, and the widget would go on editing that one. Called inside the Inspector window, whose popups (the colour picker)
	// count as part of it.
	static u32 FindShownNode(editor::Workspace& workspace, const ui::GraphView& view)
	{
		const editor::PanelScratch& scratch = workspace.m_Scratch;
		const u32 previousKey = scratch.m_InspectedNodeKey;
		const u32 previousSerial = scratch.m_InspectedDocumentSerial;
		const u32 node = FindInspectedNode(workspace, view);
		const bool isOtherNode =
			scratch.m_InspectedNodeKey != previousKey || scratch.m_InspectedDocumentSerial != previousSerial;
		const ImGuiWindow* const heldIn = ImGui::GetCurrentContext()->ActiveIdWindow;
		const ImGuiWindow* const heldRoot = heldIn == nullptr ? nullptr : heldIn->RootWindow->RootWindowPopupTree->RootWindow;
		const bool isHeldHere = heldRoot == ImGui::GetCurrentWindow()->RootWindow;

		if (isOtherNode && isHeldHere)
		{
			ImGui::ClearActiveID();
		}

		return node;
	}

	void DrawInspector(editor::Workspace& workspace)
	{
		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ResetButtonRects.clear();
		}

		if (!ImGui::Begin("Inspector"))
		{
			ImGui::End();

			return;
		}

		const ui::GraphView view = workspace.m_Document->View();
		std::vector<u32>& selectedNodes = workspace.m_Scratch.m_SelectedNodes;
		CollectSelectedNodes(workspace.m_Canvas, selectedNodes);

		const u32 node = FindShownNode(workspace, view);

		if (node == ui::INVALID_INDEX)
		{
			DrawInspectorEmptyState();

			ImGui::End();

			return;
		}

		const ui::NodeRow& row = view.m_Nodes[node];
		// Asked before any widget below can edit the document.
		editor::PanelScratch& scratch = workspace.m_Scratch;
		RefreshResettableInputs(*workspace.m_Document, workspace.m_DocumentSerial, view, node, scratch);
		InspectorReset fieldReset;
		const ui::Fonts& fonts = ui::GetFonts();
		// Title band in the category colour.
		DrawInspectorTitleBand(row, fonts);

		if (selectedNodes.size() > 1)
		{
			ImGui::TextDisabled("+ %u more selected", static_cast<u32>(selectedNodes.size() - 1));
		}

		if (const char* message = workspace.m_Document->NodeDiagnostic(node))
		{
			ImGui::PushStyleColor(ImGuiCol_Text, ui::ThemeColor(ui::ColorRole::STATUS_ERROR));
			ImGui::TextWrapped("%s", message);
			ImGui::PopStyleColor();
		}

		const u32 nodeType = workspace.m_Document->NodeTypeIndex(node);

		if (nodeType != ui::INVALID_INDEX)
		{
			ImGui::TextDisabled("%s", workspace.m_Document->NodeTypes()[nodeType].m_Description);
		}

		ImGui::Spacing();

		DrawNodeSettingsSection(workspace, row, node, scratch);

		ImGui::Spacing();

		DrawInspectorInputs(workspace, view, row, scratch, fieldReset);

		DrawInspectorOutputs(workspace, view, row, fieldReset);

		ApplyInspectorResets(workspace, scratch, fieldReset);

		ImGui::End();
	}

	static const char* DrawViewportImage(
		editor::Workspace& workspace,
		const editor::ViewportSlot& slot,
		ImDrawList* drawList,
		const ImVec2& origin,
		const ImVec2& available
	)
	{
		// letterbox: keep the aspect ratio, centre the image
		const f32 scale = std::min(available.x / static_cast<f32>(slot.m_Width), available.y / static_cast<f32>(slot.m_Height));

		const ImVec2 size(static_cast<f32>(slot.m_Width) * scale, static_cast<f32>(slot.m_Height) * scale);

		const ImVec2 imageOrigin(origin.x + (available.x - size.x) * 0.5f, origin.y + (available.y - size.y) * 0.5f);

		drawList->AddImage
		(
			ImTextureRef(static_cast<ImTextureID>(slot.m_TextureId)),
			imageOrigin,
			ImVec2(imageOrigin.x + size.x, imageOrigin.y + size.y)
		);

		return editor::ViewportPictureTitle
		(
			workspace.m_Document->Material(),
			slot.m_MaterialProgramState,
			slot.m_HasMaterialPipeline,
			slot.m_IsStressPicture
		);
	}

	static const char* ChoosePlaceholderBaseColor(
		editor::Workspace& workspace,
		const editor::ViewportSlot& slot,
		ui::ColorRGBA& baseColor
	)
	{
		const char* title = "no active node";

		const ui::GraphView view = workspace.m_Document->View();
		baseColor =
		{
			.r = 0.502f,
			.g = 0.502f,
			.b = 0.502f,
			.a = 1.0f,
		};

		for (const ui::NodeRow& node : view.m_Nodes)
		{
			if (node.m_Flags & ui::NODE_ACTIVE)
			{
				baseColor = node.m_PreviewColor;
				title = node.m_Title;
				break;
			}
		}

		if (const editor::MaterialResult* material = workspace.m_Document->Material())
		{
			// The material's own surface, evaluated by the CPU interpreter, until the renderer publishes a texture.
			auto encode = [](f32 discCenter)
			{
				return std::pow(std::clamp(discCenter, 0.0f, 1.0f), 1.0f / ui::DISPLAY_GAMMA);
			};

			baseColor =
			{
				.r = encode(material->m_BaseColor[0]),
				.g = encode(material->m_BaseColor[1]),
				.b = encode(material->m_BaseColor[2]),
				.a = 1.0f,
			};

			title = editor::MaterialGPUPreviewTitle(*material, slot.m_MaterialProgramState, slot.m_HasMaterialPipeline);
		}

		return title;
	}

	// The sphere keeps to the room between the title above it and the footer below it, which a low Viewport makes small.
	static void DrawPlaceholderSphere(
		const char* title,
		const char* footer,
		ImDrawList* drawList,
		const ImVec2& origin,
		const ImVec2& available,
		const ui::ColorRGBA& baseColor
	)
	{
		// In a narrow Viewport the footer takes more lines, upwards from the place of the first.
		const f32 textWidth = std::max(available.x - 2.0f * ui::Scaled(PLACEHOLDER_FOOTER_X), 1.0f);
		const f32 moreLinesHeight = ImGui::CalcTextSize(footer, nullptr, false, textWidth).y - ImGui::GetFontSize();
		const f32 footerTop = origin.y + available.y - ui::Scaled(PLACEHOLDER_FOOTER_Y) - moreLinesHeight;
		const f32 titleHeight = ImGui::CalcTextSize(title, nullptr, false, textWidth).y;
		const f32 roomTop = origin.y + ui::Scaled(VIEWPORT_TITLE_Y + PLACEHOLDER_TEXT_GAP) + titleHeight;
		const f32 roomBottom = footer[0] == '\0' ? origin.y + available.y : footerTop - ui::Scaled(PLACEHOLDER_TEXT_GAP);
		const f32 roomRadius = (roomBottom - roomTop) * 0.5f;
		const f32 smallestRadius = ui::Scaled(PLACEHOLDER_MIN_RADIUS);
		const f32 fullRadius = std::min(available.x, available.y) * PLACEHOLDER_RADIUS_SHARE;
		const f32 radius = std::max(std::min(fullRadius, std::max(roomRadius, smallestRadius)), 1.0f);
		const f32 middle = origin.y + available.y * 0.5f;
		// The middle of the Viewport, moved only as far as the texts ask for. Without room for a sphere that can be
		// recognised it stays in the middle, behind the texts.
		const bool hasRoom = roomRadius >= smallestRadius;
		const f32 centerY = hasRoom ? std::max(std::min(middle, roomBottom - radius), roomTop + radius) : middle;
		const ImVec2 center(origin.x + available.x * 0.5f, centerY);
		const u32 basePacked = ui::PackColor(baseColor);
		// Lit sphere from stacked discs: dark rim to bright core, drifting toward the light.
		constexpr int SPHERE_DISC_COUNT = 28;

		for (int i = 0; i < SPHERE_DISC_COUNT; ++i)
		{
			const f32 t = static_cast<f32>(i) / static_cast<f32>(SPHERE_DISC_COUNT - 1);
			const f32 discRadius = radius * (1.0f - t * 0.92f);
			const ImVec2 discCenter(center.x - radius * 0.28f * t, center.y - radius * 0.32f * t);

			const u32 color =
				ui::MixColors(ui::ScaleBrightness(basePacked, 0.35f), ui::MixColors(basePacked, ui::PACKED_WHITE, 0.55f), t);

			drawList->AddCircleFilled(discCenter, discRadius, color, 48);
		}

		drawList->AddCircle(center, radius, ui::WithAlpha(ui::PACKED_BLACK, 90), 64, 1.5f);
		drawList->AddText
		(
			ImGui::GetFont(),
			ImGui::GetFontSize(),
			ImVec2(origin.x + ui::Scaled(PLACEHOLDER_FOOTER_X), footerTop),
			ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), 150),
			footer,
			nullptr,
			textWidth
		);
	}

	static void DrawViewportOverlayText(const editor::ViewportSlot& slot, ImDrawList* drawList, const ImVec2& origin)
	{
		if (slot.m_OverlayText[0] != '\0')
		{
			const ImVec2 textSize = ImGui::CalcTextSize(slot.m_OverlayText);
			// below the title, whose text follows the UI scale as well
			const ImVec2 overlayOrigin(origin.x + ui::Scaled(10.0f), origin.y + ui::Scaled(30.0f));
			drawList->AddRectFilled
			(
				overlayOrigin,
				ImVec2(overlayOrigin.x + textSize.x + ui::Scaled(14.0f), overlayOrigin.y + textSize.y + ui::Scaled(10.0f)),
				ui::ThemeColor(ui::ColorRole::OVERLAY_BACKGROUND),
				ui::Scaled(4.0f)
			);

			drawList->AddText
			(
				ImVec2(overlayOrigin.x + ui::Scaled(7.0f), overlayOrigin.y + ui::Scaled(5.0f)),
				ui::ThemeColor(ui::ColorRole::TEXT),
				slot.m_OverlayText
			);
		}
	}

	static void UpdateViewportInput(editor::ViewportSlot& slot, const ImGuiIO& io, const ImVec2& origin)
	{
		editor::ViewportInput& inputs = slot.m_Input;
		const bool isHovered = ImGui::IsItemHovered();
		inputs.m_IsHovered = isHovered;
		inputs.m_IsFocused = ImGui::IsWindowFocused();
		inputs.m_MousePosition = ui::Vec2{ .x = io.MousePos.x - origin.x, .y = io.MousePos.y - origin.y };

		inputs.m_MouseDelta = ui::Vec2{ .x = io.MouseDelta.x, .y = io.MouseDelta.y };
		inputs.m_WheelNotches = isHovered ? io.MouseWheel : 0.0f;
		inputs.m_WasDoubleClicked = isHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

		constexpr int BUTTONS[3] = { ImGuiMouseButton_Left,
			ImGuiMouseButton_Right,
			ImGuiMouseButton_Middle };

		for (int b = 0; b < 3; ++b)
		{
			inputs.m_WasButtonPressed[b] = isHovered && ImGui::IsMouseClicked(BUTTONS[b]);
			inputs.m_WasButtonReleased[b] = ImGui::IsMouseReleased(BUTTONS[b]);

			if (inputs.m_WasButtonPressed[b])
			{
				inputs.m_IsButtonDown[b] = true;
			}

			if (!ImGui::IsMouseDown(BUTTONS[b]))
			{
				inputs.m_IsButtonDown[b] = false;
			}
		}
	}

	void DrawViewport(editor::Workspace& workspace)
	{
		if (!ImGui::Begin("Viewport"))
		{
			ImGui::End();

			return;
		}

		editor::ViewportSlot& slot = workspace.m_Viewport;
		ImGuiIO& io = ImGui::GetIO();
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const ImVec2 available = ImGui::GetContentRegionAvail();
		slot.m_PanelOrigin = ui::Vec2{ .x = origin.x, .y = origin.y };
		slot.m_PanelWidth = static_cast<u32>(std::max(available.x * io.DisplayFramebufferScale.x, 0.0f));

		slot.m_PanelHeight = static_cast<u32>(std::max(available.y * io.DisplayFramebufferScale.y, 0.0f));

		ImDrawList* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled
		(
			origin,
			ImVec2(origin.x + available.x, origin.y + available.y),
			ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND),
			ui::Scaled(VIEWPORT_ROUNDING)
		);

		const char* title = "no active node";

		if (slot.m_TextureId != 0 && slot.m_Width > 0 && slot.m_Height > 0)
		{
			title = DrawViewportImage(workspace, slot, drawList, origin, available);
		}
		else
		{
			ui::ColorRGBA baseColor = {};
			title = ChoosePlaceholderBaseColor(workspace, slot, baseColor);
			const char* footer =
				editor::MaterialPlaceholderFooter(workspace.m_Document->Material(), slot.m_MaterialProgramState);

			DrawPlaceholderSphere(title, footer, drawList, origin, available, baseColor);
		}

		// wraps: the hint for an empty graph is longer than a narrow Viewport
		drawList->AddText
		(
			ImGui::GetFont(),
			ImGui::GetFontSize(),
			ImVec2(origin.x + ui::Scaled(12.0f), origin.y + ui::Scaled(VIEWPORT_TITLE_Y)),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			title,
			nullptr,
			std::max(available.x - ui::Scaled(24.0f), 1.0f)
		);

		DrawViewportOverlayText(slot, drawList, origin);

		// Input forwarding: one invisible button over the whole panel; button state is kept while a drag leaves the panel.
		ImGui::InvisibleButton
		(
			"##viewport_input",
			ImVec2(std::max(available.x, 1.0f), std::max(available.y, 1.0f)),
			ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle
		);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/InvisibleButton/##viewport_input");
		UpdateViewportInput(slot, io, origin);

		ImGui::End();
	}

	constexpr f32 LOG_FONT_SIZE = 14.0f; // pixels of the log window's monospace text
	constexpr const char* LOG_MORE_LINES_HINT = "[more lines: hover]";

	// The first line of `text`. A text with more lines carries the whole text as a tooltip of its hint, and a line that the
	// right edge of the Log cuts off as its own.
	void DrawLogText(const char* text)
	{
		const char* firstLineEnd = std::strchr(text, '\n');
		const f32 rightEdge = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		ImGui::TextUnformatted(text, firstLineEnd);
		const bool hasMoreLines = firstLineEnd != nullptr && firstLineEnd[1] != '\0';
		const bool isCutOff = ImGui::GetItemRectMax().x > rightEdge;

		if (isCutOff)
		{
			ui::RestOfTextTooltip(text);
		}

		if (!hasMoreLines)
		{
			return;
		}

		ImGui::SameLine();
		ImGui::TextDisabled("%s", LOG_MORE_LINES_HINT);
		ui::RestOfTextTooltip(text);
	}

	void DrawLog(editor::Workspace& workspace)
	{
		if (!ImGui::Begin("Log"))
		{
			ImGui::End();

			return;
		}

		if (ImGui::SmallButton("Clear"))
		{
			workspace.m_Log.clear();
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/SmallButton/Clear");
		ui::ItemTooltip("Remove every line from the Log.");
		ImGui::Separator();
		ImGui::BeginChild("##log_lines", ImVec2(0, 0), ImGuiChildFlags_None);
		ImGui::PushFont(ui::GetFonts().m_Monospace, LOG_FONT_SIZE);

		// Every line is one text row of the same height, so only the rows in view cost anything (up to LOG_CAPACITY = 400).
		// A text with line breaks (a shader failure) shows its first line and the whole text as a tooltip: a taller row
		// would break the clipper's row height.
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(workspace.m_Log.size()), ImGui::GetTextLineHeightWithSpacing());

		while (clipper.Step())
		{
			for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
			{
				const editor::LogLine& line = workspace.m_Log[static_cast<size_t>(row)];
				ImGui::PushStyleColor(ImGuiCol_Text, LogLevelColor(line.m_Level));
				ImGui::Text("%-5s", LOG_LEVEL_NAMES[static_cast<u32>(line.m_Level)]);
				ImGui::PopStyleColor();
				ImGui::SameLine();
				DrawLogText(line.m_Text.c_str());
			}
		}

		ImGui::PopFont();

		// A new line pulls the view along only from the end: further up, the user is reading. The scroll range is still the
		// one of the frame before, without the new line.
		const bool wasAtEnd = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;

		if (workspace.m_ShouldScrollLogToEnd && wasAtEnd)
		{
			ImGui::SetScrollHereY(1.0f);
		}

		workspace.m_ShouldScrollLogToEnd = false;

		ImGui::EndChild();
		ImGui::End();
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Graph panel: canvas, drag and drop, context menu, event handling

	static void ApplyEditedValues(ui::CanvasEvents& events, editor::IDocument& document)
	{
		// Values edited on a card first: their socket indices belong to the view that was drawn.
		if (events.m_EditedValueSocket != ui::INVALID_INDEX)
		{
			document.SetSocketComponent(events.m_EditedValueSocket, events.m_EditedValueComponent, events.m_EditedValue);
		}

		if (events.m_EditedColorSocket != ui::INVALID_INDEX)
		{
			document.SetSocketColor(events.m_EditedColorSocket, events.m_EditedColor);
		}
	}

	static void ApplyMovedLinks(editor::Workspace& workspace, ui::CanvasEvents& events, editor::IDocument& document)
	{
		for (const ui::LinkMove& move : events.m_MovedLinks)
		{
			if (document.MoveLink(move.m_Link, move.m_FromSocket, move.m_ToSocket))
			{
				editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Moved link");
			}
			else
			{
				editor::LogToWorkspace
				(
					workspace,
					editor::LogLevel::WARN,
					"The link was not moved: the target refused it, the old link stays"
				);
			}
		}
	}

	static void ApplyRequestedCommands(editor::Workspace& workspace, ui::CanvasEvents& events)
	{
		if (events.m_IsDeleteRequested)
		{
			RunCommand(workspace, Command::DELETE_SELECTION);
		}

		if (events.m_IsDeleteAndReconnectRequested)
		{
			RunCommand(workspace, Command::DELETE_AND_RECONNECT);
		}

		if (events.m_IsBypassRequested)
		{
			RunCommand(workspace, Command::BYPASS);
		}

		if (events.m_IsFrameSelectionRequested)
		{
			RunCommand(workspace, Command::FRAME_SELECTION);
		}

		if (events.m_IsCopyRequested)
		{
			RunCommand(workspace, Command::COPY);
		}

		if (events.m_IsCutRequested)
		{
			RunCommand(workspace, Command::CUT);
		}

		if (events.m_IsPasteRequested)
		{
			PasteClipboardNodes(workspace, events.m_IsPointerOnCanvas ? &events.m_ClickWorldPosition : nullptr);
		}

		if (events.m_IsDuplicateRequested)
		{
			RunCommand(workspace, Command::DUPLICATE);
		}
	}

	void ApplyCanvasEvents(editor::Workspace& workspace)
	{
		ui::CanvasEvents& events = workspace.m_Events;
		editor::IDocument& document = *workspace.m_Document;
		ui::CanvasState& canvas = workspace.m_Canvas;

		ApplyEditedValues(events, document);

		ApplyNodeMove(workspace, events);
		// One call, so that the links one gesture removes are one undo step.
		document.DisconnectLinks(events.m_RemovedLinks);

		ApplyMovedLinks(workspace, events, document);

		editor::ApplyAddedLinks(workspace, events);

		if (events.m_WasLinkDroppedOnEmpty)
		{
			OpenSearch
			(
				workspace,
				ui::ScreenToWorld(canvas.m_View, canvas.m_ScreenOrigin, FromImVec2(ImGui::GetIO().MousePos)),
				events.m_DroppedLinkSocket
			);
		}

		if (events.m_WasEmptyDoubleClicked)
		{
			OpenSearch(workspace, events.m_ClickWorldPosition, ui::INVALID_INDEX);
		}

		if (events.m_IsAddNodeRequested)
		{
			OpenSearch(workspace, events.m_ClickWorldPosition, ui::INVALID_INDEX);
		}

		if (events.m_NewActiveNode != ui::INVALID_INDEX)
		{
			editor::ApplyNewActiveNode(workspace, events.m_NewActiveNode);
		}

		const u32 revisionBeforeCommands = document.Revision();
		ApplyRequestedCommands(workspace, events);
		// a command of the same frame, a Delete for example, may have given the clicked card's place to another one
		const bool isClickedCardCurrent = document.Revision() == revisionBeforeCommands;

		if (events.m_IsContextMenuRequested && isClickedCardCurrent)
		{
			workspace.m_IsContextMenuOpen = true;
			workspace.m_ContextMenuNode = events.m_ContextMenuNode;
			workspace.m_ContextMenuSocket = events.m_ContextMenuSocket;
			workspace.m_ContextMenuComponent = events.m_ContextMenuComponent;

			if (workspace.m_Probe != nullptr)
			{
				workspace.m_Probe->m_ContextResetRect = {};
			}

			workspace.m_ContextMenuWorldPosition = events.m_ClickWorldPosition;
			workspace.m_ContextMenuRevision = document.Revision();
			ImGui::OpenPopup("##graph_context");
		}
	}

	// The context menu of a value field on a card: the Inspector's reset actions. A field of a vector input also
	// offers to reset its own component.
	void RecordContextItem(editor::Workspace& workspace, const char* label);

	void DrawResetMenuItems(editor::Workspace& workspace, const ui::GraphView& view)
	{
		editor::IDocument& document = *workspace.m_Document;
		const u32 socket = workspace.m_ContextMenuSocket;
		const u32 component = workspace.m_ContextMenuComponent;
		const u32 node = workspace.m_ContextMenuNode;
		RefreshResettableInputs(document, workspace.m_DocumentSerial, view, node, workspace.m_Scratch);
		const std::vector<u32>& changedInputs = workspace.m_Scratch.m_ResettableInputs;

		const bool canReset = std::find(changedInputs.begin(), changedInputs.end(), socket) != changedInputs.end();

		bool isComponentResetChosen = false;

		const std::size_t viewSocketCount = view.m_Sockets.size();
		const bool isVectorSocket = socket < viewSocketCount && view.m_Sockets[socket].m_Type == ui::SocketType::VECTOR;

		if (isVectorSocket && component < ui::MAX_VECTOR_COMPONENTS)
		{
			const bool canResetComponent = CanResetSocketComponent(document, view, socket, component);

			isComponentResetChosen = ImGui::MenuItem(COMPONENT_RESET_LABELS[component], nullptr, false, canResetComponent);

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/(dynamic)");
			ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/%s", COMPONENT_RESET_LABELS[component]);
			ui::ItemTooltip("Put this component back to the default of its node type.");
		}

		const bool isResetChosen = ImGui::MenuItem("Reset to default", nullptr, false, canReset);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Reset to default");

		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ContextResetRect =
			{
				.min = FromImVec2(ImGui::GetItemRectMin()),
				.max = FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		ui::ItemTooltip("Put this value back to the default of its node type.");
		const bool isResetAllChosen = ImGui::MenuItem("Reset all inputs", nullptr, false, !changedInputs.empty());

		RecordContextItem(workspace, "Reset all inputs");
		ui::ItemTooltip("Put every unlinked input of this node back to its default, as one undo step.");

		ImGui::Separator();

		if (isComponentResetChosen)
		{
			document.ResetSocketComponent(socket, component);
		}

		if (isResetChosen)
		{
			document.ResetSocketsToDefault({ &socket, 1 });
		}

		if (isResetAllChosen)
		{
			document.ResetSocketsToDefault(changedInputs);
		}
	}

	// Records the menu item just drawn under "Workspace/MenuItem/<label>" and for the probe of a test that asked for it.
	void RecordContextItem(editor::Workspace& workspace, const char* label)
	{
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/MenuItem/%s", label);

		if (workspace.m_Probe == nullptr)
		{
			return;
		}

		const char* const probedLabel = workspace.m_Probe->m_ContextItemLabel;

		if (probedLabel == nullptr)
		{
			return;
		}

		const bool isProbed = std::strcmp(probedLabel, label) == 0;

		if (isProbed)
		{
			workspace.m_Probe->m_ContextItemRect =
			{
				.min = FromImVec2(ImGui::GetItemRectMin()),
				.max = FromImVec2(ImGui::GetItemRectMax()),
			};
		}
	}

	static void AcceptNodeTypeDrop(editor::Workspace& workspace)
	{
		if (ImGui::BeginDragDropTarget())
		{
			const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("NODE_TYPE");
			// the payload comes from the Library of the document that was open at the start of the drag
			const int payloadBytes = static_cast<int>(sizeof(u32));
			const bool isPayloadWhole = payload != nullptr && payload->DataSize == payloadBytes;
			u32 nodeType = ui::INVALID_INDEX;

			if (isPayloadWhole)
			{
				std::memcpy(&nodeType, payload->Data, sizeof(nodeType));
			}

			if (nodeType < workspace.m_Document->NodeTypes().size())
			{
				const ui::Vec2 world = ScreenToWorld
				(
					workspace.m_Canvas.m_View,
					workspace.m_Canvas.m_ScreenOrigin,
					FromImVec2(ImGui::GetIO().MousePos)
				);

				const u32 node = workspace.m_Document->AddNode(nodeType, world);
				SelectOnly(workspace, node);
				editor::LogToWorkspace
				(
					workspace,
					editor::LogLevel::INFO,
					"Added %s",
					workspace.m_Document->NodeTypes()[nodeType].m_Name
				);
			}

			ImGui::EndDragDropTarget();
		}
	}

	static void DrawContextNodeItems(editor::Workspace& workspace, bool isOnNode)
	{
		if (ImGui::MenuItem("Add node...", "Shift+A"))
		{
			OpenSearch(workspace, workspace.m_ContextMenuWorldPosition, ui::INVALID_INDEX);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Add node...");

		if (workspace.m_Probe != nullptr)
		{
			workspace.m_Probe->m_ContextAddRect =
			{
				.min = FromImVec2(ImGui::GetItemRectMin()),
				.max = FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		ui::ItemTooltip(CommandTooltip(Command::ADD_NODE));
		ImGui::Separator();

		if (ImGui::MenuItem("Bypass", "M", false, isOnNode))
		{
			RunCommand(workspace, Command::BYPASS);
		}

		RecordContextItem(workspace, "Bypass");
		ui::ItemTooltip(CommandTooltip(Command::BYPASS));

		if (ImGui::MenuItem("Frame selection", "Ctrl+J", false, isOnNode))
		{
			RunCommand(workspace, Command::FRAME_SELECTION);
		}

		RecordContextItem(workspace, "Frame selection");
		ui::ItemTooltip(CommandTooltip(Command::FRAME_SELECTION));

		if (ImGui::MenuItem("Preview this node", nullptr, false, isOnNode))
		{
			workspace.m_Document->SetActiveNode(workspace.m_ContextMenuNode);
		}

		RecordContextItem(workspace, "Preview this node");
		ui::ItemTooltip(PREVIEW_NODE_TOOLTIP);
		ImGui::Separator();
	}

	static void DrawContextEditItems(editor::Workspace& workspace, bool isOnNode)
	{
		if (ImGui::MenuItem("Cut", "Ctrl+X", false, isOnNode))
		{
			RunCommand(workspace, Command::CUT);
		}

		RecordContextItem(workspace, "Cut");
		ui::ItemTooltip(CommandTooltip(Command::CUT));

		if (ImGui::MenuItem("Copy", "Ctrl+C", false, isOnNode))
		{
			RunCommand(workspace, Command::COPY);
		}

		RecordContextItem(workspace, "Copy");
		ui::ItemTooltip(CommandTooltip(Command::COPY));

		if (ImGui::MenuItem("Paste", "Ctrl+V"))
		{
			PasteClipboardNodes(workspace, &workspace.m_ContextMenuWorldPosition);
		}

		RecordContextItem(workspace, "Paste");
		ui::ItemTooltip(CommandTooltip(Command::PASTE));

		if (ImGui::MenuItem("Duplicate", "Shift+D", false, isOnNode))
		{
			RunCommand(workspace, Command::DUPLICATE);
		}

		RecordContextItem(workspace, "Duplicate");
		ui::ItemTooltip(CommandTooltip(Command::DUPLICATE));

		if (ImGui::MenuItem("Delete", "X", false, isOnNode))
		{
			RunCommand(workspace, Command::DELETE_SELECTION);
		}

		RecordContextItem(workspace, "Delete");
		ui::ItemTooltip(CommandTooltip(Command::DELETE_SELECTION));

		if (ImGui::MenuItem("Delete and reconnect", "Ctrl+Delete", false, isOnNode))
		{
			RunCommand(workspace, Command::DELETE_AND_RECONNECT);
		}

		RecordContextItem(workspace, "Delete and reconnect");
		ui::ItemTooltip(CommandTooltip(Command::DELETE_AND_RECONNECT));
	}

	// Whether another panel is a tab of the Graph: a layout file can hold that.
	bool IsGraphShared()
	{
		const ImGuiWindow* graph = ImGui::FindWindowByName("Graph");

		return graph != nullptr && graph->DockNode != nullptr && graph->DockNode->Windows.Size > 1;
	}

	// True when a key of the canvas asked for a change of the graph, or for the search that makes one.
	bool HasKeyEdit(const ui::CanvasEvents& events)
	{
		const bool hasRemovedLink = !events.m_RemovedLinks.empty();
		const bool isRemoving =
			hasRemovedLink || events.m_IsDeleteRequested || events.m_IsDeleteAndReconnectRequested ||
			events.m_IsCutRequested;

		const bool isAdding = events.m_IsAddNodeRequested || events.m_IsPasteRequested || events.m_IsDuplicateRequested;

		return isRemoving || isAdding || events.m_IsBypassRequested || events.m_IsFrameSelectionRequested;
	}

	void DrawGraph(editor::Workspace& workspace)
	{
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ToImVec4(ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND)));

		// The canvas is the middle of the layout: dragging it does not take it out, and no panel becomes a second tab of it,
		// which could not be taken out either. Asked for in every frame, because the layout file does not keep these flags.
		// They hold for every tab of the place, so a Graph that already shares it goes without them until it is alone.
		ImGuiWindowClass windowClass;

		if (!IsGraphShared())
		{
			windowClass.DockNodeFlagsOverrideSet =
				static_cast<int>(ImGuiDockNodeFlags_NoUndocking) | static_cast<int>(ImGuiDockNodeFlags_NoDockingOverMe);
		}

		ImGui::SetNextWindowClass(&windowClass);

		const bool isOpen = ImGui::Begin
		(
			"Graph",
			nullptr,
			ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNavInputs
		);

		ImGui::PopStyleColor();
		ImGui::PopStyleVar();

		if (!isOpen)
		{
			// The canvas would not see the button go up and go on with the drag when it is shown again, and a number typed on a
			// card would never arrive.
			const bool isDragging = workspace.m_Canvas.m_DragType != ui::DragType::NONE;
			const bool isEditingValue = workspace.m_Canvas.m_ValueEdit.m_Type != ui::ValueEditType::NONE;

			if (isDragging || isEditingValue)
			{
				ui::EndHiddenCanvasEdit(workspace.m_Canvas, workspace.m_Document->View(), workspace.m_Events);
				ApplyEditedValues(workspace.m_Events, *workspace.m_Document);
			}

			ImGui::End();

			return;
		}

		const ui::GraphView view = workspace.m_Document->View();
		// the Outliner draws later, so this is what it saw in the last frame
		workspace.m_CanvasOptions.m_IsDeleteKeyTaken = workspace.m_OutlinerPanel.m_TakesDeleteKey;
		ui::DrawCanvas(workspace.m_Canvas, view, workspace.m_CanvasOptions, workspace.m_Events);
		workspace.m_GraphCenterWorld = ScreenToWorld
		(
			workspace.m_Canvas.m_View,
			workspace.m_Canvas.m_ScreenOrigin,
			workspace.m_Canvas.m_ScreenOrigin + workspace.m_Canvas.m_ScreenSize * 0.5f
		);

		// The keys of the graph follow the pointer. The keyboard goes along with an edit, so that the next Ctrl+Z takes that
		// edit back and not one of the Outliner, which takes the undo keys while it has the keyboard.
		if (HasKeyEdit(workspace.m_Events))
		{
			ImGui::SetWindowFocus();
		}

		AcceptNodeTypeDrop(workspace);

		if (ImGui::BeginPopup("##graph_context"))
		{
			// An undo by key under the open menu can put another node behind the same index.
			const bool isCurrent = IsContextMenuCurrent(workspace);

			if (!isCurrent)
			{
				ImGui::CloseCurrentPopup();
			}

			const bool isOnNode = isCurrent && workspace.m_ContextMenuNode != ui::INVALID_INDEX;

			if (isOnNode && workspace.m_ContextMenuSocket != ui::INVALID_INDEX)
			{
				DrawResetMenuItems(workspace, view);
			}

			DrawContextNodeItems(workspace, isOnNode);

			DrawContextEditItems(workspace, isOnNode);
			ImGui::EndPopup();
		}

		ApplyCanvasEvents(workspace);
		ImGui::End();
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Popups: add-node search and the command palette

	static void ResolveSearchLink(
		const editor::Workspace& workspace,
		const ui::GraphView& view,
		bool filterByLink,
		u32& linkType,
		ui::SocketType& linkDisplayType,
		bool& fromOutput
	)
	{
		if (!filterByLink)
		{
			return;
		}

		linkType = ui::SocketTypeIDOf(view.m_Sockets[workspace.m_SearchFromSocket]);
		linkDisplayType = view.m_Sockets[workspace.m_SearchFromSocket].m_Type;

		for (const ui::NodeRow& node : view.m_Nodes)
		{
			if (workspace.m_SearchFromSocket >= node.m_FirstSocket &&
				workspace.m_SearchFromSocket < node.m_FirstSocket + node.m_OutputCount + node.m_InputCount)
			{
				fromOutput = (workspace.m_SearchFromSocket - node.m_FirstSocket) < node.m_OutputCount;
			}
		}
	}

	static void CollectSearchHits(
		editor::Workspace& workspace,
		const ui::GraphView& view,
		bool filterByLink,
		u32 linkType,
		bool fromOutput,
		const std::vector<editor::NodeType>& nodeTypes,
		std::vector<u32>& hits
	)
	{
		for (u32 i = 0; i < nodeTypes.size(); ++i)
		{
			const bool matchesQuery = editor::TypeMatches(nodeTypes[i], workspace.m_SearchQuery);

			if (!matchesQuery)
			{
				continue;
			}

			bool acceptsLink = !filterByLink;

			if (!acceptsLink)
			{
				acceptsLink = TypeAcceptsLink(nodeTypes[i], linkType, fromOutput, view);
			}

			if (acceptsLink)
			{
				hits.push_back(i);
			}
		}

		workspace.m_SearchIndex = hits.empty()
			? 0
			: std::clamp(workspace.m_SearchIndex, 0, static_cast<i32>(hits.size()) - 1);
	}

	// Moves the current window back inside the display's usable area. Call right after Begin.
	static void KeepWindowInWorkArea()
	{
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const ImVec2 size = ImGui::GetWindowSize();
		const ImVec2 position = ImGui::GetWindowPos();
		const f32 lastX = viewport->WorkPos.x + std::max(viewport->WorkSize.x - size.x, 0.0f);
		const f32 lastY = viewport->WorkPos.y + std::max(viewport->WorkSize.y - size.y, 0.0f);
		const ImVec2 inside
		(
			std::clamp(position.x, viewport->WorkPos.x, lastX),
			std::clamp(position.y, viewport->WorkPos.y, lastY)
		);

		const bool isOutside = inside.x != position.x || inside.y != position.y;

		if (isOutside)
		{
			ImGui::SetWindowPos(inside);
		}
	}

	static void PlaceSearchWindow(const editor::Workspace& workspace, const ImVec2& mouse)
	{
		if (workspace.m_WasSearchJustOpened)
		{
			const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
			const bool mouseKnown = ImGui::IsMousePosValid(&mouse); // headless runs have no mouse position
			ImGui::SetNextWindowPos
			(
				mouseKnown ? ImVec2(mouse.x + ui::Scaled(SEARCH_MOUSE_OFFSET), mouse.y + ui::Scaled(SEARCH_MOUSE_OFFSET))
						   : ImVec2
							 (
								 mainViewport->WorkPos.x + mainViewport->WorkSize.x * 0.42f,
								 mainViewport->WorkPos.y + mainViewport->WorkSize.y * 0.25f
							 )
			);
		}
	}

	static void DrawSearchHeading(bool filterByLink, ui::SocketType linkDisplayType, bool fromOutput)
	{
		ImGui::PushFont(ui::GetFonts().m_Bold, HEADING_FONT_SIZE);

		if (filterByLink)
		{
			ImGui::TextColored
			(
				ToImVec4(ui::SocketColor(linkDisplayType)),
				"Add node  (%s %s)",
				ui::SocketTypeName(linkDisplayType),
				fromOutput ? "output" : "input"
			);
		}
		else
		{
			ImGui::TextUnformatted("Add node");
		}

		ImGui::PopFont();
	}

	static int KeepQueryText(ImGuiInputTextCallbackData*)
	{
		return 0;
	}

	// The text field above a list of results; true when the text changed. It keeps the keyboard after Enter, Tab and an arrow
	// key: an Enter that chooses nothing, or a Down that chooses a result, would otherwise leave the next letters to the
	// canvas under the pointer, where X deletes the selection.
	static bool DrawQueryInput(const char* label, const char* hint, char* query, std::size_t capacity)
	{
		ImGuiIO& io = ImGui::GetIO();
		const bool wasKeptActive = io.ConfigInputTextEnterKeepActive;
		io.ConfigInputTextEnterKeepActive = true;
		// a field with a history claims Up and Down, and one with a completion Tab, which would move the keyboard to the list;
		// the caller reads the arrows
		const ImGuiInputTextFlags claimedKeys = ImGuiInputTextFlags_CallbackHistory | ImGuiInputTextFlags_CallbackCompletion;
		const bool isChanged = ImGui::InputTextWithHint(label, hint, query, capacity, claimedKeys, KeepQueryText);

		// the completion claims Tab without Shift only
		if (ImGui::IsItemActive())
		{
			ImGui::Shortcut(ImGuiMod_Shift | ImGuiKey_Tab, ImGuiInputFlags_Repeat, ImGui::GetItemID());
		}

		io.ConfigInputTextEnterKeepActive = wasKeptActive;

		return isChanged;
	}

	// A click on another part of the popup lets go of its field, and the canvas under the pointer would take the next
	// letters: X would delete the selection.
	static bool IsQueryFieldLeft()
	{
		const bool isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
		const bool isItemActive = ImGui::IsAnyItemActive();
		const bool isMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);

		return isFocused && !isItemActive && !isMouseDown;
	}

	// The Enter of the main keys or of the number pad, without its repeats.
	static bool IsEnterKeyPressed()
	{
		const bool isMainPressed = ImGui::IsKeyPressed(ImGuiKey_Enter, false);
		const bool isKeypadPressed = ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);

		return isMainPressed || isKeypadPressed;
	}

	// Moves the chosen row of a result list with Up and Down; true when a key was pressed.
	static bool MoveChoiceWithArrowKeys(i32& choice, size_t hitCount)
	{
		const bool isDownPressed = ImGui::IsKeyPressed(ImGuiKey_DownArrow);
		const bool isUpPressed = ImGui::IsKeyPressed(ImGuiKey_UpArrow);

		if (isDownPressed)
		{
			choice = std::min(choice + 1, static_cast<i32>(hitCount) - 1);
		}

		if (isUpPressed)
		{
			choice = std::max(choice - 1, 0);
		}

		return isDownPressed || isUpPressed;
	}

	// True when the selected result may have moved out of the list: just opened or a new query.
	static bool DrawSearchInput(editor::Workspace& workspace)
	{
		bool isSelectionMoved = workspace.m_WasSearchJustOpened;

		const bool isFieldLeft = IsQueryFieldLeft();

		if (workspace.m_WasSearchJustOpened || isFieldLeft)
		{
			ImGui::SetKeyboardFocusHere();
		}

		ImGui::SetNextItemWidth(-1.0f);

		if (DrawQueryInput("##q", "Type to search...", workspace.m_SearchQuery, sizeof(workspace.m_SearchQuery)))
		{
			workspace.m_SearchIndex = 0;
			isSelectionMoved = true;
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/InputTextWithHint/##q");
		ui::ItemTooltip("Type part of a node's name, category or description. Up and Down choose, Enter adds, Escape "
						"closes.");

		return isSelectionMoved;
	}

	static void DrawSearchRow(
		editor::Workspace& workspace,
		const std::vector<editor::NodeType>& nodeTypes,
		const std::vector<u32>& hits,
		u32 row,
		i32& chosen
	)
	{
		const editor::NodeType& nodeType = nodeTypes[hits[row]];
		ImGui::PushID(static_cast<int>(row));
		const ImVec2 origin = ImGui::GetCursorScreenPos();

		if (ImGui::Selectable
			(
				"##hit",
				static_cast<i32>(row) == workspace.m_SearchIndex,
				ImGuiSelectableFlags_None,
				ImVec2(0.0f, ui::Scaled(ROW_HEIGHT - 2.0f))
			))
		{
			chosen = static_cast<i32>(row);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Selectable/##hit");
		ui::RecordWidgetFormat(&workspace.m_Widgets, "Workspace/Selectable/##hit/%s", nodeType.m_Name);
		ui::ItemTooltip(nodeType.m_Description);
		ImDrawList* drawList = ImGui::GetWindowDrawList();
		const f32 centerY = origin.y + ui::Scaled(ROW_HEIGHT - 2.0f) * 0.5f;
		const f32 swatchLeft = origin.x + ui::Scaled(SEARCH_SWATCH_LEFT);
		DrawCategorySwatch(drawList, swatchLeft, centerY, ui::Scaled(SEARCH_SWATCH_SIDE), nodeType.m_Category);

		drawList->AddText
		(
			ImVec2(origin.x + ui::Scaled(SEARCH_ROW_TEXT_X), centerY - ImGui::GetFontSize() * 0.5f),
			ui::ThemeColor(ui::ColorRole::TEXT),
			nodeType.m_Name
		);

		const char* cat = ui::NodeCategoryName(nodeType.m_Category);
		drawList->AddText
		(
			ImVec2
			(
				origin.x + ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(cat).x - ui::Scaled(SEARCH_CATEGORY_MARGIN),
				centerY - ImGui::GetFontSize() * 0.5f
			),
			ui::ThemeColor(ui::ColorRole::TEXT_DIMMED),
			cat
		);

		ImGui::PopID();
	}

	// Opens the scrolling result list of the node search and the command palette, at most `visibleRows` rows high.
	// End it with ImGui::EndChild.
	static void BeginResultList(const char* id, f32 rowHeight, size_t rowCount, u32 visibleRows)
	{
		const u32 shownRows = static_cast<u32>(std::min(rowCount, static_cast<size_t>(visibleRows)));
		const f32 spacing = ImGui::GetStyle().ItemSpacing.y;
		ImGui::BeginChild(id, ImVec2(0.0f, static_cast<f32>(shownRows) * (rowHeight + spacing) - spacing));
	}

	static void DrawSearchResults(
		editor::Workspace& workspace,
		const std::vector<editor::NodeType>& nodeTypes,
		const std::vector<u32>& hits,
		bool isSelectionMoved,
		i32& chosen
	)
	{
		if (hits.empty())
		{
			ImGui::TextDisabled("No matching node");

			return;
		}

		BeginResultList("##search_results", ui::Scaled(ROW_HEIGHT - 2.0f), hits.size(), SEARCH_VISIBLE_ROWS);

		for (u32 row = 0; row < hits.size(); ++row)
		{
			DrawSearchRow(workspace, nodeTypes, hits, row, chosen);

			if (isSelectionMoved && static_cast<i32>(row) == workspace.m_SearchIndex)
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

	static void AddSearchedNode(
		editor::Workspace& workspace,
		const std::vector<editor::NodeType>& nodeTypes,
		const std::vector<u32>& hits,
		i32 chosen,
		bool filterByLink,
		bool fromOutput
	)
	{
		const u32 nodeTypeIndex = hits[static_cast<u32>(chosen)];
		ui::Vec2 position = workspace.m_SearchWorldPosition;
		position.y -= 20.0f;

		if (filterByLink && !fromOutput)
		{
			position.x -= ui::NODE_WIDTH;
		}

		position = editor::ChooseFreePosition(position, workspace.m_Document->View().m_Nodes);

		const u32 node = workspace.m_Document->AddLinkedNode(nodeTypeIndex, position, workspace.m_SearchFromSocket);

		SelectOnly(workspace, node);
		editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Added %s", nodeTypes[nodeTypeIndex].m_Name);
	}

	void DrawSearchPopup(editor::Workspace& workspace)
	{
		if (!workspace.m_IsSearchOpen)
		{
			return;
		}

		// A socket is named by its place in the view: after another change it can be a different socket.
		const bool isSocketStale =
			workspace.m_SearchFromSocket != ui::INVALID_INDEX && workspace.m_SearchRevision != workspace.m_Document->Revision();

		if (isSocketStale)
		{
			workspace.m_IsSearchOpen = false;

			return;
		}

		const ui::GraphView view = workspace.m_Document->View();
		bool fromOutput = true;
		u32 linkType = static_cast<u32>(ui::SocketType::FLOAT); // the document's type id
		ui::SocketType linkDisplayType = ui::SocketType::FLOAT; // its colour and name
		const std::size_t viewSocketCount = view.m_Sockets.size();
		const bool filterByLink =
			workspace.m_SearchFromSocket != ui::INVALID_INDEX && workspace.m_SearchFromSocket < viewSocketCount;

		ResolveSearchLink(workspace, view, filterByLink, linkType, linkDisplayType, fromOutput);

		const std::vector<editor::NodeType>& nodeTypes = workspace.m_Document->NodeTypes();
		std::vector<u32>& hits = workspace.m_SearchHits;
		hits.clear();

		const ImVec2 mouse = ImGui::GetIO().MousePos;

		PlaceSearchWindow(workspace, mouse);

		ImGui::SetNextWindowSize(ImVec2(std::min(ui::Scaled(SEARCH_WIDTH), ImGui::GetMainViewport()->WorkSize.x), 0.0f));
		ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImGui::GetMainViewport()->WorkSize);
		PushScaledWindowPadding(8.0f, 8.0f);
		const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
			ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking;
		bool keepOpen = true;

		if (ImGui::Begin("##add_node_search", &keepOpen, flags))
		{
			KeepWindowInWorkArea();
			DrawSearchHeading(filterByLink, linkDisplayType, fromOutput);

			const bool isQueryNew = DrawSearchInput(workspace);
			// after the field: Enter may come in the frame of the last typed letters
			CollectSearchHits(workspace, view, filterByLink, linkType, fromOutput, nodeTypes, hits);
			const bool isChoiceMoved = MoveChoiceWithArrowKeys(workspace.m_SearchIndex, hits.size());
			const bool isSelectionMoved = isQueryNew || isChoiceMoved;

			i32 chosen = -1;
			DrawSearchResults(workspace, nodeTypes, hits, isSelectionMoved, chosen);

			// the Enter that chose the menu item which opened the popup is still down in this frame, and may repeat after it
			const bool isEnterPressed = !workspace.m_WasSearchJustOpened && IsEnterKeyPressed();
			const bool hasHits = !hits.empty();

			if (isEnterPressed && hasHits)
			{
				chosen = workspace.m_SearchIndex;
			}

			if (chosen >= 0)
			{
				AddSearchedNode(workspace, nodeTypes, hits, chosen, filterByLink, fromOutput);
				keepOpen = false;
			}

			if (ImGui::IsKeyPressed(ImGuiKey_Escape))
			{
				keepOpen = false;
			}

			const bool isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

			if (!workspace.m_WasSearchJustOpened && !isFocused)
			{
				keepOpen = false;
			}
		}

		ImGui::End();
		ImGui::PopStyleVar();
		workspace.m_WasSearchJustOpened = false;
		workspace.m_IsSearchOpen = keepOpen;
	}

	constexpr f32 PREFERENCES_WIDTH = 420.0f; // pixels at UI scale 1
	constexpr f32 PREFERENCES_SLIDER_WIDTH = 220.0f;
	constexpr i32 AUTOSAVE_STEP_SECONDS = 10;
	// between a command's group and its own name: "View: Performance"
	constexpr const char* COMMAND_GROUP_SEPARATOR = ": ";
	constexpr const char* AUTOSAVE_LABEL = "Autosave (seconds, 0 = off)";

	// `width` pixels, or less on a display that is too narrow for it (a phone at a large UI scale).
	static f32 WidthInWorkArea(f32 width)
	{
		return std::min(width, ImGui::GetMainViewport()->WorkSize.x);
	}

	// Width of a Preferences control that leaves `trailingWidth` pixels of its row for what follows it.
	static f32 PreferencesItemWidth(f32 trailingWidth)
	{
		const f32 room = ImGui::GetContentRegionAvail().x - trailingWidth;

		return std::max(std::min(ui::Scaled(PREFERENCES_SLIDER_WIDTH), room), 1.0f);
	}

	// Edit > Preferences: the settings that are saved in the settings file and act at once.
	void DrawPreferencesWindow(editor::Workspace& workspace)
	{
		if (!workspace.m_IsPreferencesOpen)
		{
			return;
		}

		// every frame, so that a new UI scale or a turned display resizes it; what does not fit scrolls
		ImGui::SetNextWindowSize(ImVec2(WidthInWorkArea(ui::Scaled(PREFERENCES_WIDTH)), 0.0f), ImGuiCond_Always);
		ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImGui::GetMainViewport()->WorkSize);

		if (!ImGui::Begin("Preferences", &workspace.m_IsPreferencesOpen, ImGuiWindowFlags_NoResize))
		{
			ImGui::End();

			return;
		}

		KeepWindowInWorkArea();
		ImGui::Checkbox("Idle power-save", &workspace.m_IsIdlePowerSaveEnabled);

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Checkbox/Idle power-save");
		ui::ItemTooltip
		(
			"Draw fewer frames while nothing changes: 15 per second at first, then about 4, to save power and heat. "
			"Any input ends the rest at once."
		);

		ImGui::Checkbox("Performance HUD", &workspace.m_PerformancePanel.m_IsHUDVisible);
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Checkbox/Performance HUD");
		ui::ItemTooltip("Show the live frame numbers over the node canvas; drag it where you want it.");

		// the slider keeps its value while it is dragged; the scale changes when it is let go (the layout is rebuilt)
		const ImGuiID scaleId = ImGui::GetID("##ui_scale");
		f32& draft = *ImGui::GetStateStorage()->GetFloatRef(scaleId, ui::UIScale());

		if (ImGui::GetActiveID() != scaleId)
		{
			draft = ui::UIScale(); // the one in use: --ui-scale goes before a saved one
		}

		const ImGuiStyle& style = ImGui::GetStyle();
		const f32 resetWidth = ImGui::CalcTextSize("Reset").x + style.FramePadding.x * 2.0f + style.ItemSpacing.x;
		ImGui::SetNextItemWidth(PreferencesItemWidth(resetWidth));
		ImGui::SliderFloat("##ui_scale", &draft, editor::MIN_UI_SCALE, editor::MAX_UI_SCALE, "UI scale %.2f");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/SliderFloat/##ui_scale");

		const bool isScaleEntered = ImGui::IsItemDeactivatedAfterEdit();
		const bool isNumber = !std::isnan(draft);

		if (isScaleEntered && isNumber) // a typed "nan" is no scale: the one in use stays
		{
			ChooseUIScale(workspace, std::clamp(draft, editor::MIN_UI_SCALE, editor::MAX_UI_SCALE));
		}

		ui::ItemTooltip("Size of the text and the controls (0.5 to 4). Applied when you let go of the slider.");

		ImGui::SameLine();

		if (ImGui::Button("Reset"))
		{
			ChooseUIScale(workspace, editor::NO_UI_SCALE); // the slider shows the display's scale from the next frame on
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Reset");
		ui::ItemTooltip("Follow the scale of the display again.");
		i32 seconds = static_cast<i32>(workspace.m_AutosaveIntervalSeconds);
		ImGui::SetNextItemWidth(PreferencesItemWidth(ImGui::CalcTextSize(AUTOSAVE_LABEL).x + style.ItemInnerSpacing.x));

		if (ImGui::InputInt
			(
				AUTOSAVE_LABEL,
				&seconds,
				AUTOSAVE_STEP_SECONDS,
				AUTOSAVE_STEP_SECONDS * 6,
				ImGuiInputTextFlags_EnterReturnsTrue
			))
		{
			workspace.m_AutosaveIntervalSeconds = editor::ValidAutosaveInterval(static_cast<u32>(std::max(seconds, 0)));
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/InputInt/Autosave (seconds, 0 = off)");
		ui::ItemTooltip
		(
			"Seconds between autosaves of unsaved changes (at least 10); 0 turns the timed autosave off. Press Enter to apply."
		);

		ImGui::Separator();
		ImGui::TextDisabled("PrismLab %s", app::Version());
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/TextDisabled/Version");
		ui::ItemTooltip("The version of this program.");

		ImGui::End();
	}

	// The Preferences window and the Performance HUD, which is first placed in the top-right corner of the Node Graph canvas (the
	// canvas of this frame, when it is shown).
	void DrawPreferencesAndHUD(editor::Workspace& workspace)
	{
		DrawPreferencesWindow(workspace);
		editor::PerformancePanel& performance = workspace.m_PerformancePanel;
		const ui::CanvasState& canvas = workspace.m_Canvas;
		performance.m_HasHUDAnchor = canvas.m_ScreenSize.x > 0.0f;
		performance.m_HUDAnchorX = canvas.m_ScreenOrigin.x + canvas.m_ScreenSize.x;
		performance.m_HUDAnchorY = canvas.m_ScreenOrigin.y;
		editor::DrawPerformanceHUD(performance);
	}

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
		PushScaledWindowPadding(10.0f, 10.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, ui::Scaled(PALETTE_ROUNDING));
		ImGui::PushStyleColor(ImGuiCol_Border, ToImVec4(ui::ThemeColor(ui::ColorRole::ACCENT)));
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
			DrawQueryInput("##pq", "Type a command...", workspace.m_PaletteQuery, sizeof(workspace.m_PaletteQuery));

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

		BeginResultList("##palette_results", RowHeight(), hits.size(), PALETTE_VISIBLE_ROWS);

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

	// `command` is one of the two save commands.
	void RunSaveShortcut(editor::Workspace& workspace, Command command)
	{
		if (IsCommandEnabled(workspace, command))
		{
			RunCommand(workspace, command);
		}
		else
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "Save: only a material graph can be saved");
		}
	}

	// Ctrl+S, Ctrl+O and Ctrl+N (ChooseFileShortcut) and Ctrl+Shift+S. Open and new ask about unsaved changes like the
	// menu items.
	void HandleFileShortcuts(editor::Workspace& workspace, bool isQuestionOpen)
	{
		const ImGuiIO& io = ImGui::GetIO();
		const editor::FileShortcutKeys keys
		{
			.m_IsControlDown = io.KeyCtrl,
			.m_IsShiftDown = io.KeyShift,
			.m_IsAltDown = io.KeyAlt,
			.m_WasNewPressed = ImGui::IsKeyPressed(ImGuiKey_N, false),
			.m_WasOpenPressed = ImGui::IsKeyPressed(ImGuiKey_O, false),
			.m_WasSavePressed = ImGui::IsKeyPressed(ImGuiKey_S, false),
			.m_IsTextInputActive = io.WantTextInput,
			.m_IsQuestionOpen = isQuestionOpen,
		};

		// ChooseFileShortcut takes chords of Ctrl alone.
		const bool isSaveAsChord = keys.m_IsControlDown && keys.m_IsShiftDown && !keys.m_IsAltDown && keys.m_WasSavePressed;

		if (isSaveAsChord && !keys.m_IsTextInputActive && !keys.m_IsQuestionOpen)
		{
			RunSaveShortcut(workspace, Command::SAVE_DOCUMENT_AS);

			return;
		}

		switch (editor::ChooseFileShortcut(keys))
		{
			case editor::FileShortcut::NEW_DOCUMENT: RunCommand(workspace, Command::NEW_DOCUMENT); break;
			case editor::FileShortcut::OPEN_DOCUMENT:
				if (IsCommandEnabled(workspace, Command::OPEN_DOCUMENT))
				{
					RunCommand(workspace, Command::OPEN_DOCUMENT);
				}

				break;
			case editor::FileShortcut::SAVE_DOCUMENT: RunSaveShortcut(workspace, Command::SAVE_DOCUMENT); break;
			case editor::FileShortcut::NONE: break;
		}
	}

	void HandleGlobalShortcuts(editor::Workspace& workspace)
	{
		ImGuiIO& io = ImGui::GetIO();
		const bool isTourQuestionOpen =
			workspace.m_Tour.m_Status == editor::TourStatus::NEEDS_SAVE_DECISION &&
			!workspace.m_IsTourWaitingForSave;
		const bool hasRecoveryOffers = !workspace.m_Autosave.m_RecoveryOffers.empty();
		const bool isQuestionOpen = workspace.m_PendingDiscard != editor::DiscardAction::NONE ||
			workspace.m_IsOverwriteQuestionOpen ||
			isTourQuestionOpen || hasRecoveryOffers;

		HandleFileShortcuts(workspace, isQuestionOpen);

		// Undo behind a popup that asks about unsaved changes would change the document the popup asks about.
		if (io.WantTextInput || isQuestionOpen)
		{
			workspace.m_OutlinerPanel.m_IsHistoryKeyConsumed = false;

			return;
		}

		if (ImGui::IsKeyPressed(ImGuiKey_F1, false))
		{
			RunCommand(workspace, Command::SHOW_SHORTCUTS);
		}

		// The Outliner runs before this and takes the history keys while it has focus: without this, one press would undo a
		// scene edit and, unseen, a material-graph edit too.
		const bool isHistoryKeyConsumed = workspace.m_OutlinerPanel.m_IsHistoryKeyConsumed;
		workspace.m_OutlinerPanel.m_IsHistoryKeyConsumed = false;

		const bool isZPressed = ImGui::IsKeyPressed(ImGuiKey_Z, false);
		const bool isYPressed = ImGui::IsKeyPressed(ImGuiKey_Y, false);
		const bool isPPressed = ImGui::IsKeyPressed(ImGuiKey_P, false);

		if (!isHistoryKeyConsumed && io.KeyCtrl && io.KeyAlt && isZPressed)
		{
			// g+ / g- steps the undo history
			RunCommand(workspace, io.KeyShift ? Command::LATER : Command::EARLIER);
		}
		else if (!isHistoryKeyConsumed && io.KeyCtrl && isZPressed)
		{
			RunCommand(workspace, io.KeyShift ? Command::REDO : Command::UNDO);
		}

		if (!isHistoryKeyConsumed && io.KeyCtrl && isYPressed)
		{
			RunCommand(workspace, Command::REDO);
		}

		if (io.KeyCtrl && isPPressed)
		{
			OpenCommandPalette(workspace);
		}
	}

	// Opens a panel in a mode and brings it to the front: a tour step's m_OpenPanel (TOUR_PANEL_SETUPS), and --app.open-panel,
	// which also takes "performance".
	void ApplyPanelSetup(editor::Workspace& workspace, std::string_view setup)
	{
		if (setup == "framegraph")
		{
			BringWindowToFront("Frame Graph");
		}
		else if (setup == "history")
		{
			BringWindowToFront("History");
		}
		else if (setup == "performance")
		{
			BringWindowToFront("Performance");
		}
		else if (setup.starts_with("model-viewer"))
		{
			workspace.m_ModelViewerPanel.m_Request.m_UsesGraphMaterial = setup == "model-viewer-graph";
			BringWindowToFront("Model Viewer");
		}
		else if (setup.starts_with("stress"))
		{
			workspace.m_StressPanel.m_DisplayMode = setup == "stress-3d" ? 1 : 0;
			workspace.m_StressPanel.m_ShowsInViewport = setup == "stress-viewport";
			BringWindowToFront("Renderer Stress");
		}
	}

	// The first name of a comma separated list; `rest` moves past it.
	std::string_view TakeListName(std::string_view& rest)
	{
		const std::size_t comma = rest.find(',');
		const std::string_view name = rest.substr(0, comma);
		rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);

		return name;
	}

	// Whether a name of the --open list starts with `prefix`.
	bool DoesPanelListName(std::string_view list, std::string_view prefix)
	{
		while (!list.empty())
		{
			if (TakeListName(list).starts_with(prefix))
			{
				return true;
			}
		}

		return false;
	}

	// The names ApplyStartupOptions acts on ("" asks for nothing). Checked before the first frame, so that a short
	// run cannot pass over a name nobody handles.
	bool IsStartupPanelName(std::string_view name)
	{
		static const char* const NAMES[] =
		{
			"",
			"framegraph",
			"history",
			"model-viewer",
			"model-viewer-graph",
			"palette",
			"performance",
			"search",
			"stress",
			"stress-3d",
			"stress-viewport",
		};

		for (const char* known : NAMES)
		{
			if (name == known)
			{
				return true;
			}
		}

		return false;
	}

	// The last frame of the shortest headless run (--smoke, three frames); the dock layout has its final size by then.
	constexpr u64 STARTUP_OPTIONS_FRAME = 2;
	constexpr u32 STARTUP_FILE_FRAME_COUNT = 2; // an --import is applied in the second frame
	constexpr u64 STARTUP_FILE_FRAME = 1; // the index of that frame; a --document is opened in it too
	// The options come after the panels of their frame: the next frame draws the view, a tab brought to the front takes it
	// and the popups open, and a popup takes one more to get its size.
	constexpr u32 STARTUP_VIEW_FRAME_COUNT = static_cast<u32>(STARTUP_OPTIONS_FRAME) + 3;

	bool HasViewOption(const editor::WorkspaceOptions& options)
	{
		return options.m_SelectNodes[0] != '\0' || options.m_HasZoom || options.m_FocusNode >= 0;
	}

	// The names of the --open list that open a popup; every other one brings a panel to the front.
	bool IsStartupPopupName(std::string_view name)
	{
		return name == "palette" || name == "search";
	}

	// The panels of the --open list, in its order. Its popups come after them (ApplyStartupPopups).
	void ApplyStartupPanels(editor::Workspace& workspace, std::string_view list)
	{
		while (!list.empty())
		{
			const std::string_view name = TakeListName(list);

			const bool isPopup = IsStartupPopupName(name);
			const bool isPanel = IsStartupPanelName(name);

			if (!isPopup && isPanel)
			{
				ApplyPanelSetup(workspace, name); // "" opens none
			}
		}
	}

	// The frame the popups of the --open list open in: the one the options are applied in, or the next one when the list
	// names a panel too.
	u64 StartupPopupFrame(std::string_view list)
	{
		while (!list.empty())
		{
			const std::string_view name = TakeListName(list);

			const bool isEmpty = name.empty();
			const bool isPopup = IsStartupPopupName(name);

			if (!isEmpty && !isPopup)
			{
				return STARTUP_OPTIONS_FRAME + 1;
			}
		}

		return STARTUP_OPTIONS_FRAME;
	}

	// The popups of the --open list. A docked panel takes its tab in the frame after it got the focus, and only while it
	// still has it: a popup opened in the panels' own frame would take the focus first.
	void ApplyStartupPopups(editor::Workspace& workspace, std::string_view list)
	{
		while (!list.empty())
		{
			const std::string_view name = TakeListName(list);

			if (name == "palette")
			{
				workspace.m_IsPaletteOpen = true;
				workspace.m_WasPaletteJustOpened = true;
			}
			else if (name == "search")
			{
				OpenSearch(workspace, workspace.m_GraphCenterWorld, ui::INVALID_INDEX);
				std::snprintf(workspace.m_SearchQuery, sizeof(workspace.m_SearchQuery), "%s", "tex");
			}
		}
	}

	// A name of the --open list that nothing handles fails a scripted run.
	void ReportUnknownPanels(editor::Workspace& workspace, std::string_view list)
	{
		while (!list.empty())
		{
			const std::string_view name = TakeListName(list);

			if (!IsStartupPanelName(name))
			{
				const int length = static_cast<int>(name.size());
				editor::LogToWorkspace(workspace, editor::LogLevel::ERR, "Unknown panel '%.*s'", length, name.data());
				workspace.m_StartupFailure = workspace.m_Log.back().m_Text;
			}
		}
	}

	// Selection and view requests from the command line, applied once the canvas knows its size (STARTUP_OPTIONS_FRAME).
	void ApplyStartupOptions(editor::Workspace& workspace)
	{
		const ui::GraphView view = workspace.m_Document->View();
		const bool isSelectionGiven = workspace.m_Options.m_SelectNodes[0] != '\0';

		// without --select the node a startup tour is about stays selected
		if (isSelectionGiven)
		{
			workspace.m_Canvas.m_IsNodeSelected.Assign(static_cast<u32>(view.m_Nodes.size()), false);
			workspace.m_Canvas.m_IsFrameSelected.Assign(static_cast<u32>(view.m_Frames.size()), false);
		}

		const std::size_t nodeCount = view.m_Nodes.size();
		const char* cursor = workspace.m_Options.m_SelectNodes;

		while (*cursor)
		{
			char* end = nullptr;
			const long index = std::strtol(cursor, &end, 10);

			if (end == cursor)
			{
				break;
			}

			if (index >= 0 && static_cast<std::size_t>(index) < nodeCount)
			{
				workspace.m_Canvas.m_IsNodeSelected.Set(static_cast<u32>(index));
			}

			cursor = (*end == ',') ? end + 1 : end;
		}

		const bool hasViewOption = workspace.m_Options.m_HasZoom || workspace.m_Options.m_FocusNode >= 0;

		if (hasViewOption && workspace.m_Canvas.m_ScreenSize.x > 1.0f)
		{
			ui::ComputeLayout(workspace.m_Canvas, view);
			ui::Vec2 target = ui::RectCenter(workspace.m_Canvas.m_Bounds);

			const i32 focusNode = workspace.m_Options.m_FocusNode;

			if (focusNode >= 0 && static_cast<std::size_t>(focusNode) < nodeCount)
			{
				target = ui::RectCenter(workspace.m_Canvas.m_NodeLayouts[static_cast<std::size_t>(focusNode)].m_Rect);
			}

			workspace.m_Canvas.m_View.m_Zoom = std::clamp(workspace.m_Options.m_Zoom, ui::MIN_ZOOM, ui::MAX_ZOOM);
			workspace.m_Canvas.m_View = ui::CenterViewOn(workspace.m_Canvas.m_View, workspace.m_Canvas.m_ScreenSize, target);

			workspace.m_Canvas.m_IsFitPending = false;
		}

		ApplyStartupPanels(workspace, workspace.m_Options.m_OpenPanel);
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// History panel and guided tour

	void DrawHistoryWindow(editor::Workspace& workspace)
	{
		if (!ImGui::Begin("History"))
		{
			ImGui::End();

			return;
		}

		editor::IDocument& document = *workspace.m_Document;
		const undo::UndoHistory* history = document.History();

		if (history == nullptr)
		{
			ImGui::TextDisabled("This document keeps no history.");
			ImGui::End();

			return;
		}

		const editor::HistoryPanelResult result =
			editor::DrawHistoryPanel(*history, workspace.m_HistoryLayout, &workspace.m_Widgets);

		ImGui::End();

		switch (result.m_Action)
		{
			case editor::HistoryAction::JUMP:
			{
				editor::LogToWorkspace
				(
					workspace,
					editor::LogLevel::INFO,
					"History: state %u (%s)",
					result.m_Step,
					history->m_Steps[result.m_Step].m_Label
				);

				editor::NavigationSnapshot before;
				CaptureNavigationSnapshot(before, document.View(), workspace.m_Canvas);
				document.JumpToStep(result.m_Step);
				SelectNavigationChanges(before, document.View(), workspace.m_Canvas);
				break;
			}
			case editor::HistoryAction::UNDO: RunCommand(workspace, Command::UNDO); break;
			case editor::HistoryAction::REDO: RunCommand(workspace, Command::REDO); break;
			case editor::HistoryAction::EARLIER: RunCommand(workspace, Command::EARLIER); break;
			case editor::HistoryAction::LATER: RunCommand(workspace, Command::LATER); break;
			case editor::HistoryAction::NONE: break;
		}
	}

	// The id of the undo-tree state the document is in; 0 for a document without history.
	u32 CurrentHistoryState(const editor::IDocument& document)
	{
		const undo::UndoHistory* history = document.History();

		return history != nullptr ? history->m_Steps[history->m_Current].m_Id : 0;
	}

	// Opens the tour's fresh document (the scene the tour names) and starts it on its first state.
	void BeginPendingTour(editor::Workspace& workspace)
	{
		workspace.m_IsTourStartPending = false;
		editor::TourRun& run = workspace.m_Tour;

		if (run.m_Status != editor::TourStatus::READY)
		{
			return;
		}

		if (!editor::LoadScene(workspace, run.m_File.m_Scene.c_str()))
		{
			editor::StopTour(run); // without its fresh document the tour would edit the open one

			return;
		}

		BeginTour(run, *workspace.m_Document);
		workspace.m_TourFocusedStep = editor::NO_TOUR_INDEX;
		editor::LogToWorkspace
		(
			workspace,
			editor::LogLevel::OK,
			"Tour '%s': %u steps",
			run.m_File.m_Name.c_str(),
			static_cast<u32>(run.m_File.m_Steps.size())
		);
	}

	// Screen rectangle of a highlight target ("library", "node:2", ...); false when it is not on screen.
	bool HighlightRect(const editor::Workspace& workspace, const std::string& target, ImVec2& min, ImVec2& max)
	{
		if (const editor::TourPanelTarget* panel = editor::FindTourPanelTarget(target))
		{
			const ImGuiWindow* window = ImGui::FindWindowByName(panel->m_WindowName);

			if (window == nullptr || !window->WasActive)
			{
				return false;
			}

			min = window->Pos;
			max = ImVec2(window->Pos.x + window->Size.x, window->Pos.y + window->Size.y);

			return true;
		}

		const ui::CanvasState& canvas = workspace.m_Canvas;
		const i32 tourNode = editor::HighlightedTourNode(target);
		const u32 viewIndex = TourNodeViewIndex(workspace.m_Tour, *workspace.m_Document, tourNode);
		const ImGuiWindow* const graphWindow = ImGui::FindWindowByName("Graph");
		const bool isGraphShown = graphWindow != nullptr && graphWindow->WasActive;

		const bool hasLayout = viewIndex < canvas.m_NodeLayouts.size();

		if (!isGraphShown || !hasLayout)
		{
			return false;
		}

		// only the part of the node inside the canvas: the rest lies under other panels
		const ui::Rect& rect = canvas.m_NodeLayouts[viewIndex].m_Rect;
		const ui::Vec2 a = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, rect.min);
		const ui::Vec2 b = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, rect.max);
		const ui::Vec2 end = canvas.m_ScreenOrigin + canvas.m_ScreenSize;
		min = ImVec2(std::max(a.x, canvas.m_ScreenOrigin.x), std::max(a.y, canvas.m_ScreenOrigin.y));
		max = ImVec2(std::min(b.x, end.x), std::min(b.y, end.y));

		return min.x < max.x && min.y < max.y;
	}

	// Once per shown step: the node a SET_ACTIVE step is about is selected, which shows it in the Inspector, and the graph
	// moves when a node of the step is out of view or too small to read. A pointer step leaves both to its pointer.
	void ShowStepNodes(editor::Workspace& workspace, const editor::TourStep& step)
	{
		std::vector<u32> nodes;
		editor::FindShownStepNodes(workspace.m_Tour, *workspace.m_Document, nodes);
		const bool hasNodes = !nodes.empty();
		const bool isPointerStep = editor::IsTourPointerCommand(step.m_Command);

		if (!hasNodes || isPointerStep)
		{
			return;
		}

		if (step.m_Command == editor::TourCommand::SET_ACTIVE)
		{
			SelectOnly(workspace, nodes.front());
		}

		ui::CanvasState& canvas = workspace.m_Canvas;

		if (canvas.m_ScreenSize.x <= 1.0f)
		{
			return; // not drawn yet: its first frame fits the view
		}

		const ui::GraphView view = workspace.m_Document->View();
		ui::ComputeLayout(canvas, view);
		ui::Rect bounds = canvas.m_NodeLayouts[nodes.front()].m_Rect;

		for (const u32 node : nodes)
		{
			bounds = ui::RectUnion(bounds, canvas.m_NodeLayouts[node].m_Rect);
		}

		const bool isInView = ui::ContainsRect(ui::VisibleWorldRect(canvas.m_View, canvas.m_ScreenSize), bounds);

		if (isInView && canvas.m_View.m_Zoom >= INITIAL_MIN_ZOOM)
		{
			return;
		}

		ui::FitView(canvas, view, false);

		if (canvas.m_View.m_Zoom < INITIAL_MIN_ZOOM)
		{
			canvas.m_View.m_Zoom = INITIAL_MIN_ZOOM;
			canvas.m_View = ui::CenterViewOn(canvas.m_View, canvas.m_ScreenSize, ui::RectCenter(bounds));
		}
	}

	// Once per shown step: its panel setup, then the panel its highlight names brought to the front (a docked tab may be
	// hidden behind another).
	void FocusHighlightedPanel(editor::Workspace& workspace, const editor::TourStep& step)
	{
		if (!step.m_OpenPanel.empty())
		{
			ApplyPanelSetup(workspace, step.m_OpenPanel);
		}

		const editor::TourPanelTarget* panel = editor::FindTourPanelTarget(step.m_Highlight);

		// The step of a startup tour is shown again in the frame that applies the options: the panel of --open stays in front.
		const bool isStartupFrame = workspace.m_FrameIndex == STARTUP_OPTIONS_FRAME;
		const bool isPanelGiven = isStartupFrame && workspace.m_Options.m_OpenPanel[0] != '\0';

		if (panel != nullptr && panel->m_IsFocused && !isPanelGiven)
		{
			BringWindowToFront(panel->m_WindowName);
		}
	}

	constexpr f32 TOUR_WINDOW_WIDTH = 440.0f;
	constexpr f32 TOUR_WINDOW_MARGIN = 24.0f;
	constexpr f32 HIGHLIGHT_PADDING = 6.0f;
	constexpr f32 HIGHLIGHT_THICKNESS = 3.0f;
	constexpr f32 HIGHLIGHT_ROUNDING = 6.0f;
	constexpr f64 HIGHLIGHT_PULSE_HZ = 1.2;
	constexpr f64 TWO_PI = 6.283185307179586;
	constexpr f32 HIGHLIGHT_MIN_ALPHA = 0.1f; // the outline fades between this and fully opaque

	// The gap between a tour highlight and the rectangle it marks, at the UI scale.
	f32 HighlightPadding()
	{
		return ui::Scaled(HIGHLIGHT_PADDING);
	}

	// The top-right corner of the Tour window: inside the graph canvas when it is wide enough, so the window covers only
	// the drawing and never part of a text panel (over the Inspector, its clipped lines showed at the window's edges);
	// else the top right of the main viewport.
	ImVec2 TourWindowCorner(const editor::Workspace& workspace)
	{
		const ui::CanvasState& canvas = workspace.m_Canvas;

		const f32 width = ui::Scaled(TOUR_WINDOW_WIDTH);
		const f32 margin = ui::Scaled(TOUR_WINDOW_MARGIN);

		if (canvas.m_ScreenSize.x >= width + margin * 2.0f && canvas.m_ScreenSize.y > margin * 2.0f)
		{
			return ImVec2(canvas.m_ScreenOrigin.x + canvas.m_ScreenSize.x - margin, canvas.m_ScreenOrigin.y + margin);
		}

		const ImGuiViewport* viewport = ImGui::GetMainViewport();

		return ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - margin, viewport->WorkPos.y + margin * 2.0f);
	}

	static void DrawTourStartQuestion(editor::Workspace& workspace)
	{
		editor::TourRun& run = workspace.m_Tour;

		if (workspace.m_ShouldOpenTourQuestion)
		{
			ImGui::OpenPopup("Start the tour?");
			workspace.m_ShouldOpenTourQuestion = false;
		}

		if (ImGui::BeginPopupModal("Start the tour?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			ImGui::TextUnformatted("The open document has unsaved changes.");
			ImGui::TextUnformatted("The tour opens a fresh document; save yours first?");
			ImGui::Spacing();
			ImGui::BeginDisabled(!editor::CanSaveDocument(workspace));

			if (ImGui::Button("Save first"))
			{
				SaveBeforeTour(workspace);
				ImGui::CloseCurrentPopup();
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Save first");
			ImGui::EndDisabled();
			ui::ItemTooltip("Save the open document (a document without a file asks for a name), then start the tour. Only a "
							"material graph can be saved.");

			ImGui::SameLine();

			if (ImGui::Button("Discard and start"))
			{
				AnswerSaveDecision(run, true);
				workspace.m_IsTourStartPending = true;
				ImGui::CloseCurrentPopup();
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Discard and start");
			ui::ItemTooltip("Start the tour in a fresh document and drop the unsaved changes.");
			ImGui::SameLine();

			bool isCancelled = ImGui::Button("Cancel");

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Cancel");

			if (!isCancelled)
			{
				isCancelled = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
			}

			if (isCancelled)
			{
				AnswerSaveDecision(run, false);
				ImGui::CloseCurrentPopup();
			}

			ui::ItemTooltip("Keep the open document and do not start the tour.");
			ImGui::EndPopup();
		}
	}

	static void DrawTourStepText(editor::TourRun& run)
	{
		const editor::TourStep* step = editor::ShownTourStep(run);
		const editor::TourFile& tourFile = run.m_File;
		const u32 stepCount = static_cast<u32>(tourFile.m_Steps.size());
		const ui::Fonts& fonts = ui::GetFonts();
		ImGui::TextDisabled("%s   %u / %u", tourFile.m_Name.c_str(), step == nullptr ? 0 : run.m_ShownStep + 1, stepCount);

		ImGui::PushFont(fonts.m_Bold, HEADING_FONT_SIZE);
		ImGui::TextUnformatted(step == nullptr ? tourFile.m_Name.c_str() : step->m_Title.c_str());

		ImGui::PopFont();
		ImGui::TextWrapped("%s", step == nullptr ? tourFile.m_Description.c_str() : step->m_Text.c_str());

		if (!run.m_Error.empty())
		{
			ImGui::TextColored
			(
				ToImVec4(ui::ThemeColor(ui::ColorRole::STATUS_ERROR)),
				"This step could not run: %s",
				run.m_Error.c_str()
			);
		}
	}

	static void DrawTourNavigation(
		editor::Workspace& workspace,
		editor::TourRun& run,
		editor::IDocument& document,
		bool isOffPath
	)
	{
		if (isOffPath)
		{
			ImGui::TextColored
			(
				ToImVec4(ui::ThemeColor(ui::ColorRole::STATUS_WARNING)),
				"You changed the graph. Your edits stay in the History as a branch."
			);

			if (ImGui::Button("Return to the tour"))
			{
				ReturnToTour(run, document);
				// the indices name nodes of the state just left; the step then selects and shows its own node again
				ui::ClearSelection(workspace.m_Canvas);
				workspace.m_TourFocusedStep = editor::NO_TOUR_INDEX;
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Return to the tour");
			ui::ItemTooltip("Go back to the state the shown step made; your edits stay in the History.");
		}
		else
		{
			ImGui::BeginDisabled(run.m_ShownStep == editor::NO_TOUR_INDEX);

			if (ImGui::Button("Back"))
			{
				TourBack(run, document);
				ui::ClearSelection(workspace.m_Canvas);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Back");
			ImGui::EndDisabled();
			ui::ItemTooltip("Return the graph to the state before the shown step and show the step before it.");

			ImGui::SameLine();
			ImGui::BeginDisabled(run.m_Status == editor::TourStatus::FINISHED);

			if (ImGui::Button(run.m_ShownStep == editor::NO_TOUR_INDEX ? "Start" : "Next"))
			{
				TourNext(run, document);
				ui::ClearSelection(workspace.m_Canvas);
			}

			// One call whose label switches: the page lists "Start", and the label it shows now is a row too.
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Start");

			if (run.m_ShownStep != editor::NO_TOUR_INDEX)
			{
				ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Next");
			}

			ImGui::EndDisabled();
			ui::ItemTooltip("Show the next step and make its change to the graph.");
		}
	}

	static void DrawTourHighlight(editor::Workspace& workspace, editor::TourRun& run)
	{
		// The buttons above may have moved the tour to another step or ended it, which frees its steps: read the shown
		// step again.
		const editor::TourStep* step = editor::ShownTourStep(run);

		if (step == nullptr)
		{
			workspace.m_TourFocusedStep = editor::NO_TOUR_INDEX; // Back to the start: the first step is shown anew
		}

		// The highlight: a pulsing outline over the panel or node the step talks about, drawn above every window.
		if (step != nullptr && workspace.m_TourFocusedStep != run.m_ShownStep)
		{
			FocusHighlightedPanel(workspace, *step);
			ShowStepNodes(workspace, *step);
			workspace.m_TourFocusedStep = run.m_ShownStep;
		}

		bool hasHighlight = false;

		if (step != nullptr)
		{
			hasHighlight = !step->m_Highlight.empty();
		}

		if (hasHighlight)
		{
			ImVec2 min;
			ImVec2 max;

			if (HighlightRect(workspace, step->m_Highlight, min, max))
			{
				const f32 wave = 0.5f +
					0.5f * static_cast<f32>(std::sin(ImGui::GetTime() * HIGHLIGHT_PULSE_HZ * TWO_PI));

				const f32 pulse = HIGHLIGHT_MIN_ALPHA + (1.0f - HIGHLIGHT_MIN_ALPHA) * wave;
				ImVec4 color = ToImVec4(ui::ThemeColor(ui::ColorRole::ACCENT));
				color.w = pulse;
				ImGui::GetForegroundDrawList()->AddRect
				(
					ImVec2(min.x - HighlightPadding(), min.y - HighlightPadding()),
					ImVec2(max.x + HighlightPadding(), max.y + HighlightPadding()),
					ImGui::ColorConvertFloat4ToU32(color),
					ui::Scaled(HIGHLIGHT_ROUNDING),
					0,
					ui::Scaled(HIGHLIGHT_THICKNESS)
				);
			}
		}
	}

	void DrawTourOverlay(editor::Workspace& workspace)
	{
		editor::TourRun& run = workspace.m_Tour;

		DrawTourStartQuestion(workspace);

		FinishTourAfterSave(workspace);

		if (run.m_Status != editor::TourStatus::RUNNING && run.m_Status != editor::TourStatus::FINISHED &&
			!workspace.m_IsTourWaitingForSave)
		{
			return;
		}

		// Only when it opens and when its corner moves: in a small window it can cover the card that the step is about, and the
		// user drags it away.
		const ImVec2 corner = TourWindowCorner(workspace);
		const bool isSameCorner = corner.x == workspace.m_TourWindowCorner.x && corner.y == workspace.m_TourWindowCorner.y;
		workspace.m_TourWindowCorner = { .x = corner.x, .y = corner.y };
		ImGui::SetNextWindowPos(corner, isSameCorner ? ImGuiCond_Appearing : ImGuiCond_Always, ImVec2(1.0f, 0.0f));

		const f32 tourRoom = ImGui::GetMainViewport()->WorkSize.x - ui::Scaled(TOUR_WINDOW_MARGIN);
		ImGui::SetNextWindowSize(ImVec2(std::min(ui::Scaled(TOUR_WINDOW_WIDTH), tourRoom), 0.0f), ImGuiCond_Always);
		const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings |
			ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize;
		bool isOpen = true;

		if (!ImGui::Begin("Tour", &isOpen, flags))
		{
			ImGui::End();

			return;
		}

		if (workspace.m_IsTourWaitingForSave)
		{
			ImGui::TextWrapped("The tour starts once the document is saved.");
			const bool isCancelPressed = ImGui::Button("Cancel the tour");
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Cancel the tour");
			ui::ItemTooltip("Do not start the tour; the open document stays.");

			if (isCancelPressed || !isOpen) // the title bar's close button means the same
			{
				workspace.m_IsTourWaitingForSave = false;
				AnswerSaveDecision(run, false);
			}
			ImGui::End();

			return;
		}

		DrawTourStepText(run);

		editor::IDocument& document = *workspace.m_Document;
		// What the tour's own pointer changes belongs to the step; it is taken over when the pointer is done.
		const bool isPointerIdle = editor::IsTourPointerIdle(workspace.m_TourPointer, run);
		const bool isGraphChanged = IsTourOffPath(run, document);
		const bool isOffPath = isPointerIdle && isGraphChanged;

		DrawTourNavigation(workspace, run, document, isOffPath);

		ImGui::SameLine();
		const bool isStopPressed = ImGui::Button(run.m_Status == editor::TourStatus::FINISHED ? "Close" : "Stop");

		// One call whose label switches: the page lists "Close", and the label it shows now is a row too.
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Close");

		if (run.m_Status != editor::TourStatus::FINISHED)
		{
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Stop");
		}

		ui::ItemTooltip("End the tour and close its window; the graph stays as it is.");

		if (isStopPressed || !isOpen)
		{
			editor::StopTour(run);
		}

		ImGui::End();

		DrawTourHighlight(workspace, run);

		// Stop or Close above may have ended the tour: then nothing of it is drawn.
		const bool isStillPlaying = run.m_Status == editor::TourStatus::RUNNING || run.m_Status == editor::TourStatus::FINISHED;

		if (isStillPlaying)
		{
			DrawTourPointer(workspace.m_TourPointer);
		}
	}

	constexpr const char* DISCARD_POPUP_TITLE = "Unsaved changes";
	constexpr const char* RECOVERY_POPUP_TITLE = "Recover last session";
	constexpr const char* OVERWRITE_POPUP_TITLE = "File changed";

	void ClearDiscardQuestion(editor::Workspace& workspace)
	{
		workspace.m_PendingDiscard = editor::DiscardAction::NONE;
		workspace.m_PendingDiscardTarget.clear();
		workspace.m_IsDiscardWaitingForSave = false;
	}

	// The Outliner scene is lost by a quit only: a new, opened or imported document leaves it alone.
	bool IsOutlinerSceneAtStake(const editor::Workspace& workspace, editor::DiscardAction action)
	{
		return action == editor::DiscardAction::QUIT && workspace.m_OutlinerPanel.m_HasUnsavedEdits;
	}

	bool HasUnsavedWork(const editor::Workspace& workspace, editor::DiscardAction action)
	{
		const bool isDocumentModified = workspace.m_Document->IsModified();

		if (isDocumentModified)
		{
			return true;
		}

		return IsOutlinerSceneAtStake(workspace, action);
	}

	// Runs a request that was allowed: nothing is unsaved, or the user answered.
	void PerformDiscard(editor::Workspace& workspace, editor::DiscardAction action, const std::string& target)
	{
		workspace.m_DiscardAllowedRevision = workspace.m_Document->Revision();
		workspace.m_DiscardAllowedSerial = workspace.m_DocumentSerial;

		switch (action)
		{
			case editor::DiscardAction::QUIT: workspace.m_IsQuitRequested = true; break;
			case editor::DiscardAction::NEW_SCENE: workspace.m_PendingScene = target; break;
			case editor::DiscardAction::OPEN_DOCUMENT: workspace.m_FileRequest = editor::FileRequest::OPEN_DOCUMENT; break;
			case editor::DiscardAction::OPEN_RECENT_DOCUMENT: workspace.m_PendingOpenPath = target; break;
			case editor::DiscardAction::IMPORT_MATERIALX:
				workspace.m_FileRequest = editor::FileRequest::IMPORT_MATERIALX;
				break;
			case editor::DiscardAction::IMPORT_MATERIALX_FILE: workspace.m_PendingImportPath = target; break;
			case editor::DiscardAction::NONE: break;
		}
	}

	void RunPendingDiscard(editor::Workspace& workspace)
	{
		const editor::DiscardAction action = workspace.m_PendingDiscard;
		const std::string target = workspace.m_PendingDiscardTarget;
		ClearDiscardQuestion(workspace);
		PerformDiscard(workspace, action, target);
	}

	// Where the lines of a question or a menu item that name a file break. The window grows with its text only up to the size
	// of the main window and cuts off the rest, the end of a long path.
	f32 PathWrapPosition()
	{
		constexpr f32 WIDTH_IN_FONT_HEIGHTS = 60.0f;
		constexpr f32 WORK_AREA_SHARE = 0.9f;

		return std::min(ImGui::GetFontSize() * WIDTH_IN_FONT_HEIGHTS, ImGui::GetMainViewport()->WorkSize.x * WORK_AREA_SHARE);
	}

	// The line of the discard question that names the file a Save writes the Outliner scene to, and the Outliner's last
	// save message (the Outliner is behind the popup).
	void DrawDiscardSceneTarget(const editor::OutlinerPanel& outliner)
	{
		if (outliner.m_ScenePath[0] == '\0')
		{
			ImGui::TextUnformatted("The scene has no file name: press Cancel and type one in the Outliner to save it.");

			return;
		}

		ImGui::PushTextWrapPos(PathWrapPosition());
		ImGui::Text
		(
			editor::OutlinerWouldReplaceForeignFile(outliner)
				? "Save replaces the file %s, whose content the Outliner did not load or write."
				: "Save writes the scene to %s",
			editor::OutlinerSceneFile(outliner).c_str()
		);

		if (outliner.m_Status.starts_with("save: "))
		{
			ImGui::TextUnformatted(outliner.m_Status.c_str());
		}

		ImGui::PopTextWrapPos();
	}

	// The modal that stands between a Save and a change another program made to the document's file.
	void DrawOverwriteQuestion(editor::Workspace& workspace)
	{
		if (!workspace.m_IsOverwriteQuestionOpen)
		{
			return;
		}

		if (!ImGui::IsPopupOpen(OVERWRITE_POPUP_TITLE))
		{
			ImGui::OpenPopup(OVERWRITE_POPUP_TITLE);
		}

		if (!ImGui::BeginPopupModal(OVERWRITE_POPUP_TITLE, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			return;
		}

		ImGui::TextUnformatted("Another program changed this file since you opened or saved it here:");
		ImGui::PushTextWrapPos(PathWrapPosition());
		ImGui::TextUnformatted(workspace.m_DocumentPath.c_str());
		ImGui::PopTextWrapPos();
		ImGui::TextUnformatted("Replace it with the open document?");
		ImGui::Spacing();

		if (ImGui::Button("Overwrite"))
		{
			editor::AnswerOverwriteQuestion(workspace, editor::OverwriteAnswer::OVERWRITE);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Overwrite");
		ui::ItemTooltip("Save the open document over the file. What the file holds now is kept beside it, with .bak added to "
						"the name (not for a document picked on Android).");

		ImGui::SameLine();

		if (ImGui::Button("Save as..."))
		{
			editor::AnswerOverwriteQuestion(workspace, editor::OverwriteAnswer::SAVE_AS);
		}

		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Save as...");
		ui::ItemTooltip("Save the open document to another file and leave this one as it is.");
		ImGui::SameLine();
		const bool isCancelPressed = ImGui::Button("Cancel");
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Cancel");
		ui::ItemTooltip("Write nothing; the open document keeps its unsaved changes (Escape).");

		const bool isEscapePressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);

		if (isCancelPressed || isEscapePressed)
		{
			editor::AnswerOverwriteQuestion(workspace, editor::OverwriteAnswer::CANCEL);
		}

		if (!workspace.m_IsOverwriteQuestionOpen)
		{
			ImGui::CloseCurrentPopup();
		}

		ImGui::EndPopup();
	}

	// The status of the Model Viewer has room for the first warnings of an import only: the Log gets every one.
	void LogModelWarnings(editor::Workspace& workspace)
	{
		for (const std::string& warning : workspace.m_ModelViewerPanel.m_NewWarnings)
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "Model: %s", warning.c_str());
		}

		workspace.m_ModelViewerPanel.m_NewWarnings.clear();
	}

	// What the user can do about the unsaved work.
	const char* DiscardQuestionText(const editor::Workspace& workspace, bool isDocumentUnsaved, bool isSaveOffered)
	{
		if (!isSaveOffered)
		{
			return "Only a material graph can be saved: Discard loses the changes of this one.";
		}

		if (workspace.m_IsDiscardWaitingForSave && isDocumentUnsaved)
		{
			return "Waiting for the save. Press Save to choose the file again.";
		}

		return workspace.m_PendingDiscard == editor::DiscardAction::QUIT ? "Save before the editor closes?"
																		 : "Save them before the document is closed?";
	}

	// The modal that stands between unsaved changes and a quit, new scene, open or import. It gives way to the question
	// about the file its Save would replace.
	void DrawDiscardQuestion(editor::Workspace& workspace)
	{
		if (workspace.m_PendingDiscard == editor::DiscardAction::NONE || workspace.m_IsOverwriteQuestionOpen)
		{
			return;
		}

		if (!ImGui::IsPopupOpen(DISCARD_POPUP_TITLE))
		{
			ImGui::OpenPopup(DISCARD_POPUP_TITLE);
		}

		if (!ImGui::BeginPopupModal(DISCARD_POPUP_TITLE, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			return;
		}

		FinishDiscardAfterSave(workspace);

		if (workspace.m_PendingDiscard != editor::DiscardAction::NONE)
		{
			const bool isDocumentUnsaved = workspace.m_Document->IsModified();
			const bool isSceneUnsaved = IsOutlinerSceneAtStake(workspace, workspace.m_PendingDiscard);

			const char* unsaved = "The open document has unsaved changes.";

			if (isSceneUnsaved)
			{
				unsaved = isDocumentUnsaved
					? "The open document and the Outliner scene have unsaved changes."
											: "The Outliner scene has unsaved changes.";
			}

			ImGui::TextUnformatted(unsaved);

			if (isSceneUnsaved)
			{
				DrawDiscardSceneTarget(workspace.m_OutlinerPanel);
			}

			const bool canSaveDocument = editor::CanSaveDocument(workspace);
			const bool isSaveOffered = isSceneUnsaved || canSaveDocument;
			ImGui::TextUnformatted(DiscardQuestionText(workspace, isDocumentUnsaved, isSaveOffered));
			ImGui::Spacing();
			ImGui::BeginDisabled(!isSaveOffered);

			if (ImGui::Button("Save"))
			{
				editor::AnswerDiscardQuestion(workspace, editor::DiscardAnswer::SAVE);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Save");
			ImGui::EndDisabled();
			ui::ItemTooltip("Save the unsaved work, then carry on with what you asked for.");
			ImGui::SameLine();

			if (ImGui::Button("Discard"))
			{
				editor::AnswerDiscardQuestion(workspace, editor::DiscardAnswer::DISCARD);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Discard");
			ui::ItemTooltip("Carry on and lose the unsaved changes.");
			ImGui::SameLine();
			const bool isCancelPressed = ImGui::Button("Cancel");
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Cancel");
			ui::ItemTooltip("Keep everything open and do nothing (Escape).");

			const bool isEscapePressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);

			if (isCancelPressed || isEscapePressed)
			{
				editor::AnswerDiscardQuestion(workspace, editor::DiscardAnswer::CANCEL);
			}
		}

		if (workspace.m_PendingDiscard == editor::DiscardAction::NONE)
		{
			ImGui::CloseCurrentPopup();
		}

		ImGui::EndPopup();
	}

	// What the changes of a recovery offer are of.
	void DrawRecoveryOfferName(const editor::RecoveryOffer& offer)
	{
		const char* path = offer.m_DocumentPath.c_str();

		if (offer.m_IsOutlinerScene)
		{
			ImGui::Text("the Outliner scene of %s", offer.m_DocumentPath.empty() ? "the built-in model" : path);

			return;
		}

		ImGui::TextUnformatted(offer.m_DocumentPath.empty() ? "a document that was never saved" : path);
	}

	// The modal that offers the unsaved changes an earlier run left, one autosave file at a time. The questions about
	// the open document come first.
	void DrawRecoveryQuestion(editor::Workspace& workspace)
	{
		const bool isTourQuestionOpen = workspace.m_Tour.m_Status == editor::TourStatus::NEEDS_SAVE_DECISION;

		const bool hasRecoveryOffers = !workspace.m_Autosave.m_RecoveryOffers.empty();

		const bool isDocumentQuestionOpen = workspace.m_PendingDiscard != editor::DiscardAction::NONE ||
			workspace.m_IsOverwriteQuestionOpen || isTourQuestionOpen;

		if (!hasRecoveryOffers || isDocumentQuestionOpen)
		{
			return;
		}

		// Escape counts only for an offer the user has seen: in the frame the offer opens, the same key press may have just
		// closed the question about the open document.
		const bool wasOfferShown = ImGui::IsPopupOpen(RECOVERY_POPUP_TITLE);

		if (!wasOfferShown)
		{
			ImGui::OpenPopup(RECOVERY_POPUP_TITLE);
		}

		if (!ImGui::BeginPopupModal(RECOVERY_POPUP_TITLE, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			return;
		}

		const editor::RecoveryOffer& offer = workspace.m_Autosave.m_RecoveryOffers.front();
		ImGui::TextUnformatted("The editor did not close cleanly. There are unsaved changes of:");

		ImGui::PushTextWrapPos(PathWrapPosition());
		DrawRecoveryOfferName(offer);
		ImGui::PopTextWrapPos();

		if (offer.m_IsDocumentSavedSince)
		{
			ImGui::TextUnformatted("That file was saved again since. Recover leaves it as it is.");
		}

		ImGui::Spacing();
		// The next offer opens in the place of this one: the second half of a double click does not answer it unread.
		const bool isDoubleClickEnding = ui::IsDoubleClickEnding();
		const bool isRecoverPressed = ImGui::Button("Recover") && !isDoubleClickEnding;
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Recover");
		ui::ItemTooltip
		(
			offer.m_IsOutlinerScene
				? "Show that model and open the scene in the Outliner as unsaved edits."
									: "Open the autosaved content as unsaved changes. The file changes only when you save."
		);

		ImGui::SameLine();
		const bool isDiscardPressed = ImGui::Button("Discard") && !isDoubleClickEnding;
		ui::RecordWidget(&workspace.m_Widgets, "Workspace/Button/Discard");
		ui::ItemTooltip("Do not ask about these changes again. The autosave file stays.");

		const bool isEscapeKeyPressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
		const bool isEscapePressed = wasOfferShown && isEscapeKeyPressed;
		const bool isModelNeeded = isRecoverPressed && offer.m_IsOutlinerScene;

		// Both answers change the list `offer` is in: nothing reads it from here on.
		if (isRecoverPressed)
		{
			RecoverAutosave(workspace);
			ImGui::CloseCurrentPopup();
		}
		else if (isDiscardPressed)
		{
			DiscardRecoveryOffer(workspace);
			ImGui::CloseCurrentPopup();
		}
		else if (isEscapePressed)
		{
			// Dismiss for this session; keep the recovery record for the next launch.
			workspace.m_Autosave.m_RecoveryOffers.erase(workspace.m_Autosave.m_RecoveryOffers.begin());

			ImGui::CloseCurrentPopup();
		}

		ImGui::EndPopup();

		if (isModelNeeded)
		{
			BringWindowToFront("Model Viewer"); // models load only while it is in view
		}
	}

	// Presses Next up to m_TourStepCount times; logs the step that fails and keeps a failure unless the tour just ended early.
	void RunStartupTourSteps(editor::Workspace& workspace)
	{
		for (i32 i = 0; i < workspace.m_Options.m_TourStepCount; ++i)
		{
			const bool isAdvanced = TourNext(workspace.m_Tour, *workspace.m_Document);

			if (isAdvanced)
			{
				continue;
			}

			// no reason: the tour has fewer steps than asked for, which is not an error
			if (workspace.m_Tour.m_Error.empty())
			{
				break;
			}

			// counted from 1, as in the tour window
			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::ERR,
				"Tour step %d: %s",
				i + 1,
				workspace.m_Tour.m_Error.c_str()
			);

			workspace.m_StartupFailure = workspace.m_Log.back().m_Text;
			break;
		}
	}

	// --app.tour-path: start the tour on the first frame and press Next m_TourStepCount times (screenshots).
	void ApplyStartupTour(editor::Workspace& workspace)
	{
		if (workspace.m_Options.m_TourPath[0] == '\0' || workspace.m_FrameIndex != 1)
		{
			return;
		}

		if (!StartTourFromPath(workspace, workspace.m_Options.m_TourPath))
		{
			workspace.m_StartupFailure = workspace.m_Log.back().m_Text;
		}
		else if (workspace.m_IsTourStartPending)
		{
			BeginPendingTour(workspace);

			if (workspace.m_Tour.m_Status == editor::TourStatus::IDLE)
			{
				// the tour's scene did not load
				workspace.m_StartupFailure = workspace.m_Log.back().m_Text;

				return;
			}

			RunStartupTourSteps(workspace);
		}
	}

	// --app.import-path: import the MaterialX file on the first frame; a file that does not import fails a scripted run.
	void ApplyStartupImport(editor::Workspace& workspace)
	{
		if (workspace.m_Options.m_ImportPath[0] == '\0' || workspace.m_FrameIndex != 1)
		{
			return;
		}

		if (ImportMaterialXFile(workspace, workspace.m_Options.m_ImportPath))
		{
			return;
		}

		// the import writes its reason to the log
		workspace.m_StartupFailure =
			workspace.m_Log.empty() ? std::string("MaterialX import failed") : workspace.m_Log.back().m_Text;
	}

	// The text of the first warning or error that the log got after `firstLine`, empty when there is none.
	std::string FirstProblemSince(const editor::Workspace& workspace, std::size_t firstLine)
	{
		for (std::size_t index = firstLine; index < workspace.m_Log.size(); ++index)
		{
			const editor::LogLine& line = workspace.m_Log[index];

			if (line.m_Level == editor::LogLevel::WARN || line.m_Level == editor::LogLevel::ERR)
			{
				return line.m_Text;
			}
		}

		return std::string();
	}

	// --app.document-path: open the saved document on the first frame; a document that does not open, or opens with a warning,
	// fails a scripted run. A failure that is already there (an unknown --open panel) stays.
	void ApplyStartupDocument(editor::Workspace& workspace)
	{
		if (workspace.m_Options.m_DocumentPath[0] == '\0' || workspace.m_FrameIndex != STARTUP_FILE_FRAME)
		{
			return;
		}

		const std::size_t previousLogSize = workspace.m_Log.size();
		// the recent files keep the path from any working folder
		const std::string documentPath = editor::MakeAbsolutePathText(workspace.m_Options.m_DocumentPath);

		if (!editor::OpenDocumentFromPath(workspace, documentPath.c_str()))
		{
			workspace.m_StartupFailure =
				workspace.m_Log.empty() ? std::string("Document open failed") : workspace.m_Log.back().m_Text;

			return;
		}

		const std::string problem = FirstProblemSince(workspace, previousLogSize);
		const bool hasProblem = !problem.empty();
		const bool hasFailure = !workspace.m_StartupFailure.empty();

		if (hasProblem && !hasFailure)
		{
			workspace.m_StartupFailure = problem;
		}
	}

	// A scripted --app.document-path run fails when the material of the document it opened does not compile. The compile is
	// the Update of the frame that opened the document, so this runs after that Update; a window run opens such a document as
	// usual (the Log and the status bar show the errors).
	void CheckStartupDocumentCompiles(editor::Workspace& workspace)
	{
		const bool isDocumentGiven = workspace.m_Options.m_DocumentPath[0] != '\0';
		const bool isOpenFrame = workspace.m_FrameIndex == STARTUP_FILE_FRAME;
		const bool hasFailure = !workspace.m_StartupFailure.empty();

		if (!isDocumentGiven || !isOpenFrame || !workspace.m_Options.m_IsScripted || hasFailure)
		{
			return;
		}

		const editor::MaterialResult* material = workspace.m_Document->Material();

		if (material == nullptr || material->m_ErrorCount == 0)
		{
			return;
		}

		workspace.m_StartupFailure = "Material does not compile: " + std::to_string(material->m_ErrorCount) + " diagnostic(s)";
	}

	// The files the command line names for the first frame: a document, a MaterialX import, then a tour.
	void ApplyStartupFiles(editor::Workspace& workspace)
	{
		ApplyStartupDocument(workspace);
		ApplyStartupImport(workspace);
		ApplyStartupTour(workspace);
	}
} // namespace

namespace
{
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

	bool StartTourFromPath(editor::Workspace& workspace, const char* path)
	{
		if (workspace.m_Engine.m_Registry == nullptr)
		{
			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::ERR,
				"Tour: this build has no reflection, tours cannot be read"
			);

			return false;
		}

		TourFile file;
		std::string error;

		if (!ReadTourFile(*workspace.m_Engine.m_Registry, path, file, &error))
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::ERR, "Tour: %s", error.c_str());

			return false;
		}

		// Whatever an earlier request still waited for belongs to that request.
		workspace.m_IsTourStartPending = false;
		workspace.m_IsTourWaitingForSave = false;
		workspace.m_ShouldOpenTourQuestion = false;

		if (StartTour(workspace.m_Tour, file, workspace.m_Document->IsModified()) == editor::TourStatus::NEEDS_SAVE_DECISION)
		{
			workspace.m_ShouldOpenTourQuestion = true;
		}
		else
		{
			workspace.m_IsTourStartPending = true;
		}

		return true;
	}

	std::string BundledExamplePath(const Workspace& workspace, const char* fileName)
	{
		return std::string(workspace.m_Options.m_ExampleFolder) + fileName;
	}

	bool StartBundledTour(editor::Workspace& workspace, const char* fileStem)
	{
		const std::string path = std::string(workspace.m_Options.m_TourFolder) + fileStem + TOUR_FILE_EXTENSION;

		return StartTourFromPath(workspace, path.c_str());
	}

	bool StartDefaultTour(editor::Workspace& workspace)
	{
		return editor::StartBundledTour(workspace, editor::BUNDLED_TOURS[0].m_FileStem);
	}

	void SaveBeforeTour(editor::Workspace& workspace)
	{
		workspace.m_IsTourWaitingForSave = true;
		workspace.m_ShouldOpenTourQuestion = false;
		workspace.m_TourSaveState = CurrentHistoryState(*workspace.m_Document);
		editor::SaveOpenDocument(workspace);
	}

	void FinishTourAfterSave(editor::Workspace& workspace)
	{
		if (!workspace.m_IsTourWaitingForSave ||
			workspace.m_Tour.m_Status != editor::TourStatus::NEEDS_SAVE_DECISION)
		{
			return;
		}

		const u32 state = CurrentHistoryState(*workspace.m_Document);

		if (workspace.m_Document->IsModified())
		{
			workspace.m_TourSaveState = state; // edits made while waiting are saved with the rest

			return;
		}

		// A save leaves the document in the state it was in; any other way to an unmodified document moves it.
		const bool isSaved = state == workspace.m_TourSaveState;
		workspace.m_IsTourWaitingForSave = false;
		AnswerSaveDecision(workspace.m_Tour, isSaved);

		if (isSaved)
		{
			workspace.m_IsTourStartPending = true;
		}
		else
		{
			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Tour not started: the history moved while it waited for the save"
			);
		}
	}

	void LogToWorkspace(editor::Workspace& workspace, editor::LogLevel level, const char* format, ...)
	{
		std::va_list args;
		va_start(args, format);
		std::va_list copy;
		va_copy(copy, args);
		const int length = std::vsnprintf(nullptr, 0, format, copy);
		va_end(copy);
		std::string text;

		if (length >= 0)
		{
			text.resize(static_cast<size_t>(length) + 1);
			std::vsnprintf(text.data(), text.size(), format, args);
			text.resize(static_cast<size_t>(length));
		}

		va_end(args);

		workspace.m_Log.push_back({ .m_Level = level, .m_Text = text });
		workspace.m_ShouldScrollLogToEnd = true;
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

	std::vector<editor::ShortcutRow> KeyboardShortcutRows()
	{
		std::vector<editor::ShortcutRow> rows = CommandShortcutRows();
		std::erase_if
		(
			rows,
			[](const editor::ShortcutRow& row) { return row.m_Keys.empty(); }
		);

		const std::span<const editor::ShortcutRow> gestures = GestureShortcutRows();
		rows.insert(rows.end(), gestures.begin(), gestures.end());
		std::ranges::stable_sort(rows, {}, &editor::ShortcutRow::m_Area);

		return rows;
	}

	bool DrawPathMenuItem(const char* path)
	{
		// ImGui::MenuItem takes "##" in its label as the start of a hidden id and cuts the path there. So the item is a
		// selectable with a fixed id and the flags of a menu item, and the path is drawn over it as plain text.
		const ImVec2 textPosition = ImGui::GetCursorScreenPos();
		const f32 wrapWidth = PathWrapPosition();
		const ImVec2 textSize = ImGui::CalcTextSize(path, nullptr, false, wrapWidth);
		const u32 textColor = ImGui::GetColorU32(ImGuiCol_Text);
		const ImGuiSelectableFlags flags =
			ImGuiSelectableFlags_SelectOnRelease | ImGuiSelectableFlags_SetNavIdOnHover | ImGuiSelectableFlags_SpanAvailWidth;
		const bool isChosen = ImGui::Selectable("##path", false, flags, textSize);
		ImDrawList* const drawList = ImGui::GetWindowDrawList();
		drawList->AddText(ImGui::GetFont(), ImGui::GetFontSize(), textPosition, textColor, path, nullptr, wrapWidth);

		return isChosen;
	}

	void ApplyAddedLinks(editor::Workspace& workspace, const ui::CanvasEvents& events)
	{
		editor::IDocument& document = *workspace.m_Document;

		for (const ui::LinkRow& connection : events.m_AddedLinks)
		{
			// A fresh view for every link: the edits before it (moves, removed links, earlier links) changed the document.
			const ui::GraphView view = document.View();
			const std::size_t socketCount = view.m_Sockets.size();

			if (connection.m_FromSocket >= socketCount || connection.m_ToSocket >= socketCount)
			{
				editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "Connection refused: a socket is gone");

				continue;
			}

			// The names are read before Connect, which rebuilds the view.
			const char* const fromName = ui::SocketTypeName(view.m_Sockets[connection.m_FromSocket].m_Type);
			const char* const toName = ui::SocketTypeName(view.m_Sockets[connection.m_ToSocket].m_Type);

			// Sockets that fit are refused for one reason only: the link would close a loop.
			const bool areSocketsFitting = ui::CanConnectSockets(view, connection.m_FromSocket, connection.m_ToSocket);

			if (!document.Connect(connection.m_FromSocket, connection.m_ToSocket))
			{
				const char* const reason = areSocketsFitting ? "it would close a loop" : "the sockets do not fit";
				editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "Connection refused: %s", reason);

				continue;
			}

			editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Connected %s -> %s", fromName, toName);
		}
	}

	void RefreshResettableInputs(
		const editor::IDocument& document,
		u32 documentSerial,
		const ui::GraphView& view,
		u32 node,
		editor::PanelScratch& scratch
	)
	{
		// Every edit, undo and redo moves the revision, and a replaced document moves the serial.
		// The address too: a document swapped in without a serial bump (a test helper) must not reuse the lists.
		const bool isSameDocument =
			scratch.m_ResettableDocumentSerial == documentSerial && scratch.m_ResettableDocument == &document;
		const bool isSameRevision = scratch.m_ResettableRevision == document.Revision();
		const bool isSameNode = scratch.m_ResettableNode == node;
		const bool isCached = scratch.m_HasResettableInputs && isSameDocument && isSameRevision && isSameNode;

		if (!isCached)
		{
			editor::FindLinkedInputs(view, node, scratch.m_LinkedInputs);
			editor::FindResettableInputs(document, view, node, scratch.m_LinkedInputs, scratch.m_ResettableInputs);
			scratch.m_HasResettableInputs = true;
			scratch.m_ResettableDocumentSerial = documentSerial;
			scratch.m_ResettableDocument = &document;
			scratch.m_ResettableRevision = document.Revision();
			scratch.m_ResettableNode = node;
		}

		scratch.m_SocketsToReset.clear();
	}

	void ApplyNewActiveNode(editor::Workspace& workspace, u32 node)
	{
		editor::IDocument& document = *workspace.m_Document;
		// A fresh view: the edits before it changed the document, so the view of the draw may be gone.
		// A node index that no longer exists is dropped before it reaches the document, where an
		// out-of-range index would only clear the active flag (and record an undo step for it).
		const ui::GraphView view = document.View();

		if (node >= view.m_Nodes.size())
		{
			return;
		}

		document.SetActiveNode(node);
		const char* const activeTitle = document.View().m_Nodes[node].m_Title;
		editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "Preview shows %s", activeTitle);
	}

	void ApplyNodeMove(editor::Workspace& workspace, const ui::CanvasEvents& events)
	{
		const bool hasMovedNodes = !events.m_MovedNodes.empty();
		const bool hasMovedFrames = !events.m_MovedFrames.empty();

		if (!hasMovedNodes && !hasMovedFrames)
		{
			return;
		}

		editor::IDocument& document = *workspace.m_Document;

		if (events.m_NodeInsert.m_Link != ui::INVALID_INDEX)
		{
			const ui::Vec2 positionBefore = NodePosition(document, events.m_NodeInsert.m_Node);

			if (document.InsertNodeInLink(events.m_NodeInsert, events.m_MoveDelta))
			{
				return;
			}

			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"The node was not put into the link: the document refused it"
			);

			if (NodePosition(document, events.m_NodeInsert.m_Node) != positionBefore)
			{
				return;
			}
		}

		document.MoveSelection(events.m_MovedNodes, events.m_MovedFrames, events.m_MoveDelta);
	}

	bool IsTourDriving(const editor::Workspace& workspace)
	{
		const editor::TourStatus status = workspace.m_Tour.m_Status;

		if (!workspace.m_Options.m_IsTourAutoPlayed)
		{
			return false;
		}

		if (status == editor::TourStatus::RUNNING)
		{
			return true;
		}

		// the last step is applied before its pointer command has played
		const bool isPointerIdle = editor::IsTourPointerIdle(workspace.m_TourPointer, workspace.m_Tour);

		return status == editor::TourStatus::FINISHED && !isPointerIdle;
	}

	bool IsUnattendedRun(const editor::Workspace& workspace)
	{
		const bool isDriving = IsTourDriving(workspace);

		return workspace.m_Options.m_IsScripted || isDriving;
	}

	// The tool windows are no popups of Dear ImGui. Closes the first open one; false when none is open.
	static bool CloseToolWindow(editor::Workspace& workspace)
	{
		bool* const openFlags[] =
		{
			&workspace.m_IsSearchOpen,
			&workspace.m_IsPaletteOpen,
			&workspace.m_IsShortcutsWindowOpen,
			&workspace.m_IsPreferencesOpen,
		};

		for (bool* const isOpen : openFlags)
		{
			if (*isOpen)
			{
				*isOpen = false;

				return true;
			}
		}

		return false;
	}

	void GoBack(editor::Workspace& workspace)
	{
		const ImGuiContext& context = *ImGui::GetCurrentContext();

		if (context.OpenPopupStack.empty())
		{
			if (!CloseToolWindow(workspace))
			{
				RequestDiscard(workspace, editor::DiscardAction::QUIT, "");
			}
		}
		else if (ImGui::GetTopMostPopupModal() != nullptr)
		{
			// Modal dialogs handle Escape as their cancel action on the next frame.
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
			ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
		}
		else
		{
			ImGui::ClosePopupToLevel(context.OpenPopupStack.Size - 1, true);
		}
	}

	bool IsQuitUnderWay(const editor::Workspace& workspace)
	{
		return workspace.m_IsQuitRequested || workspace.m_QuitRetryFrame != NO_QUIT_RETRY;
	}

	// Takes the keyboard from the text field or the typed card value that has it; the next frame hands its text over. False
	// when nothing is being typed.
	static bool EndTextEdit(const editor::Workspace& workspace)
	{
		const ImGuiContext* const context = ImGui::GetCurrentContext();

		if (context == nullptr)
		{
			return false;
		}

		const bool isCardValueTyped = workspace.m_Canvas.m_ValueEdit.m_Type == ui::ValueEditType::TEXT_INPUT;
		const bool isFieldActive = context->ActiveId != 0 && context->InputTextState.ID == context->ActiveId;

		if (!isCardValueTyped && !isFieldActive)
		{
			return false;
		}

		if (isCardValueTyped && context->OpenPopupStack.Size > 0)
		{
			ImGui::ClosePopupToLevel(context->OpenPopupStack.Size - 1, true);
		}

		ImGui::ClearActiveID();

		return true;
	}

	// RequestDiscard without the wait for typed text.
	static bool DecideDiscard(editor::Workspace& workspace, editor::DiscardAction action, const char* target);

	// Decides about a quit once the frame that took the typed text is drawn. It waits for one frame only, whatever has the
	// keyboard then.
	static void RetryQuitAfterTextEdit(editor::Workspace& workspace)
	{
		const bool isWaiting = workspace.m_QuitRetryFrame != NO_QUIT_RETRY;
		const bool isTextTaken = ImGui::GetFrameCount() >= workspace.m_QuitRetryFrame;

		if (isWaiting && isTextTaken)
		{
			workspace.m_QuitRetryFrame = NO_QUIT_RETRY;
			DecideDiscard(workspace, editor::DiscardAction::QUIT, "");
		}
	}

	bool RequestDiscard(editor::Workspace& workspace, editor::DiscardAction action, const char* target)
	{
		const bool isUnattended = editor::IsUnattendedRun(workspace);

		if (action == editor::DiscardAction::QUIT && !isUnattended)
		{
			// Asked for twice before the next frame: the typed text has left its field and is not in the document yet.
			if (workspace.m_QuitRetryFrame != NO_QUIT_RETRY)
			{
				return false;
			}

			const bool isTextEnded = EndTextEdit(workspace);

			if (isTextEnded)
			{
				workspace.m_QuitRetryFrame = ImGui::GetFrameCount() + 1;

				return false;
			}
		}

		return DecideDiscard(workspace, action, target);
	}

	static bool DecideDiscard(editor::Workspace& workspace, editor::DiscardAction action, const char* target)
	{
		bool shouldDiscardAtOnce = editor::IsUnattendedRun(workspace);

		if (!shouldDiscardAtOnce)
		{
			shouldDiscardAtOnce = !HasUnsavedWork(workspace, action);
		}

		if (shouldDiscardAtOnce)
		{
			ClearDiscardQuestion(workspace);
			PerformDiscard(workspace, action, target);

			return true;
		}

		// An unanswered tour question gives way: two popups cannot both be asked.
		if (workspace.m_Tour.m_Status == editor::TourStatus::NEEDS_SAVE_DECISION)
		{
			AnswerSaveDecision(workspace.m_Tour, false);
			workspace.m_IsTourWaitingForSave = false;
			workspace.m_ShouldOpenTourQuestion = false;
		}

		// A second request (the window is closed while another one waits) replaces the first;
		// a chosen save stays chosen.
		workspace.m_PendingDiscard = action;
		workspace.m_PendingDiscardTarget = target;

		if (workspace.m_IsOverwriteQuestionOpen)
		{
			workspace.m_IsDiscardWaitingForSave = true; // a save is under way: its question comes first
		}

		return false;
	}

	void AnswerDiscardQuestion(editor::Workspace& workspace, editor::DiscardAnswer answer)
	{
		if (workspace.m_PendingDiscard == editor::DiscardAction::NONE)
		{
			return;
		}

		switch (answer)
		{
			case editor::DiscardAnswer::SAVE:
			{
				// The scene has a path of its own and is written at once; so is a document with a file, any other document
				// needs the host's save dialog.
				const bool isSceneAtStake = IsOutlinerSceneAtStake(workspace, workspace.m_PendingDiscard);
				bool isSceneSaved = false;

				if (isSceneAtStake)
				{
					isSceneSaved = OutlinerSave(workspace.m_OutlinerPanel);
				}

				const bool isDocumentModified = workspace.m_Document->IsModified();

				const bool shouldSaveDocument = isDocumentModified && editor::CanSaveDocument(workspace);

				if (shouldSaveDocument)
				{
					workspace.m_IsDiscardWaitingForSave = true;
					editor::SaveOpenDocument(workspace);
				}
				else if (isSceneSaved && !isDocumentModified)
				{
					// nothing is left: the request runs in the next frame
					workspace.m_IsDiscardWaitingForSave = true;
				}

				break;
			}
			case editor::DiscardAnswer::DISCARD: RunPendingDiscard(workspace); break;
			case editor::DiscardAnswer::CANCEL: ClearDiscardQuestion(workspace); break;
		}
	}

	void FinishDiscardAfterSave(editor::Workspace& workspace)
	{
		if (!workspace.m_IsDiscardWaitingForSave)
		{
			return;
		}

		const bool hasUnsavedWork = HasUnsavedWork(workspace, workspace.m_PendingDiscard);

		if (!hasUnsavedWork)
		{
			RunPendingDiscard(workspace);
		}
	}

	// Whether replacing the document loses nothing the user was not asked about: it has not changed since the request was
	// allowed, or has nothing unsaved.
	static bool IsPermissionCurrent(const editor::Workspace& workspace)
	{
		bool isAllowedState = workspace.m_DocumentSerial == workspace.m_DiscardAllowedSerial;

		if (isAllowedState)
		{
			isAllowedState = workspace.m_Document->Revision() == workspace.m_DiscardAllowedRevision;
		}

		const bool isModified = workspace.m_Document->IsModified();
		const bool isUnattended = editor::IsUnattendedRun(workspace);

		return isUnattended || !isModified || isAllowedState;
	}

	bool IsReplacementStillAllowed(editor::Workspace& workspace, editor::DiscardAction action)
	{
		// A new document would drop the question, and with it the quit.
		if (workspace.m_PendingDiscard == editor::DiscardAction::QUIT)
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::WARN, "File not read: the editor is asking whether to quit");

			return false;
		}

		if (IsPermissionCurrent(workspace))
		{
			return true;
		}

		editor::LogToWorkspace
		(
			workspace,
			editor::LogLevel::WARN,
			"The document changed while the file dialog was open: answer again"
		);

		editor::RequestDiscard(workspace, action, "");

		return false;
	}

	editor::FileRequest TakeFileRequest(editor::Workspace& workspace, bool isDialogBusy)
	{
		if (workspace.m_Options.m_IsWithoutWindow && workspace.m_FileRequest != editor::FileRequest::NONE)
		{
			workspace.m_FileRequest = editor::FileRequest::NONE;
			editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "file dialog left out: this run has no window");

			return editor::FileRequest::NONE;
		}

		if (isDialogBusy)
		{
			const bool isSameDocument = workspace.m_DialogDocumentSerial == workspace.m_DocumentSerial;

			if (isSameDocument && workspace.m_FileRequest == workspace.m_DialogRequest)
			{
				workspace.m_FileRequest = editor::FileRequest::NONE; // the command was given twice
			}

			return editor::FileRequest::NONE;
		}

		workspace.m_DialogRequest = std::exchange(workspace.m_FileRequest, editor::FileRequest::NONE);
		workspace.m_DialogDocumentSerial = workspace.m_DocumentSerial;

		return workspace.m_DialogRequest;
	}

	bool IsSaveStillAllowed(editor::Workspace& workspace, u32 documentSerial)
	{
		if (documentSerial == workspace.m_DocumentSerial)
		{
			return true;
		}

		editor::LogToWorkspace
		(
			workspace,
			editor::LogLevel::WARN,
			"Nothing written: another document was opened while the file dialog was open"
		);

		return false;
	}

	void RequestWorkspaceDragCancel(editor::Workspace& workspace)
	{
		ui::RequestDragCancel(workspace.m_Canvas);
		ui::RequestDragCancel(workspace.m_FrameGraphPanel.m_Canvas);
	}

	// Such a drag pans the view while it is held still at an edge of the canvas.
	static bool HasPanningDrag(const ui::CanvasState& canvas)
	{
		const ui::DragType type = canvas.m_DragType;
		const bool isGraphDrag = type == ui::DragType::MOVE || type == ui::DragType::BOX_SELECT || type == ui::DragType::LINK;

		if (!isGraphDrag || !canvas.m_WasDragged)
		{
			return false;
		}

		// a canvas may keep the state of a drag after a release that it did not see
		return ImGui::IsMouseDown(ImGuiMouseButton_Left);
	}

	bool IsWorkspaceAnimating(const editor::Workspace& workspace)
	{
		const editor::ModelViewerPanel& modelViewer = workspace.m_ModelViewerPanel;
		const editor::StressPanel& stress = workspace.m_StressPanel;
		const bool isTurning = modelViewer.m_WantsPicture && modelViewer.m_Request.m_IsOrbiting;
		const bool isStressRunning = stress.m_IsVisible && stress.m_IsRunning;

		const bool isDragging = HasPanningDrag(workspace.m_Canvas) || HasPanningDrag(workspace.m_FrameGraphPanel.m_Canvas);

		return isTurning || isStressRunning || isDragging;
	}

	bool HasVisibleChange(const editor::Workspace& workspace, bool hasInputEvent)
	{
		const bool isAnimating = IsWorkspaceAnimating(workspace);

		return hasInputEvent || isAnimating;
	}

	bool CanDeleteSelection(const editor::Workspace& workspace)
	{
		const ui::CanvasState& canvas = workspace.m_Canvas;
		const bool hasSelectedNodes = ui::SelectedNodeCount(canvas) > 0;

		if (hasSelectedNodes)
		{
			return true;
		}

		const bool hasSelectedFrames = canvas.m_IsFrameSelected.Any();

		if (hasSelectedFrames)
		{
			return true;
		}

		const u32 selectedLink = ui::SelectedLink(canvas, workspace.m_Document->View());

		return selectedLink != ui::INVALID_INDEX;
	}

	bool IsContextMenuCurrent(const editor::Workspace& workspace)
	{
		return workspace.m_Document->Revision() == workspace.m_ContextMenuRevision;
	}

	void ReplaceDocument(editor::Workspace& workspace, std::unique_ptr<editor::IDocument> document)
	{
		// The changes of the document that goes are given up: no later start may offer them.
		RemoveOwnRecoveryRecord(workspace, FindWrittenAutosave(workspace.m_Autosave, workspace.m_DocumentSerial));

		workspace.m_Document = std::move(document);
		++workspace.m_DocumentSerial;
		// Save must not write the new document over the old one's file
		workspace.m_DocumentPath.clear();
		workspace.m_DocumentStamp = {};
		workspace.m_IsOverwriteQuestionOpen = false;
		// A material that never compiled has version 0, like the one before it: its errors go to the Log all the same.
		workspace.m_LastCompileVersion = 0;
		workspace.m_LastErrorCount = 0;

		ClearDiscardQuestion(workspace); // the question was about the document that is gone

		// So was a save or export that still waits for its dialog.
		if (workspace.m_FileRequest == editor::FileRequest::SAVE_DOCUMENT ||
			workspace.m_FileRequest == editor::FileRequest::EXPORT_MATERIALX)
		{
			workspace.m_FileRequest = editor::FileRequest::NONE;
		}

		workspace.m_Canvas.m_IsNodeSelected.Resize(0);
		workspace.m_Canvas.m_IsFrameSelected.Resize(0);
		workspace.m_Canvas.m_LinkSelection = {};
		// The new document can have the revision, the counts and even the address of the old one.
		workspace.m_Canvas.m_LayoutCache = {};
		workspace.m_Canvas.m_IsFitPending = true;
		workspace.m_Canvas.m_InitialMinZoom = workspace.m_Options.m_ShouldShowWholeGraph ? 0.0f : INITIAL_MIN_ZOOM;
		workspace.m_Canvas.m_DragType = ui::DragType::NONE;
		ui::EndValueEdit(workspace.m_Canvas);
		// The popups name sockets and nodes of the old document by index.
		workspace.m_IsSearchOpen = false;
		workspace.m_SearchFromSocket = ui::INVALID_INDEX;
		workspace.m_ContextMenuNode = ui::INVALID_INDEX;
		workspace.m_ContextMenuSocket = ui::INVALID_INDEX;
		workspace.m_ContextMenuComponent = 0;

		// A tour keeps node indices and history states of the document it runs on. A READY tour has not begun yet: this
		// replacement is the fresh document it asked for.
		if (workspace.m_Tour.m_Status != editor::TourStatus::READY)
		{
			editor::StopTour(workspace.m_Tour);
			workspace.m_IsTourStartPending = false;
			workspace.m_IsTourWaitingForSave = false;
			workspace.m_ShouldOpenTourQuestion = false;
		}
	}

	bool LoadScene(editor::Workspace& workspace, const char* name)
	{
		std::unique_ptr<editor::IDocument> document = MakeScene(name);

		if (!document)
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::ERR, "Unknown scene '%s'", name);

			return false;
		}

		ReplaceDocument(workspace, std::move(document));

		if (std::strcmp(name, "stress") == 0)
		{
			workspace.m_Canvas.m_InitialMinZoom = 0.0f; // stress opens zoomed out
		}

		const ui::GraphView view = workspace.m_Document->View();
		editor::LogToWorkspace
		(
			workspace,
			editor::LogLevel::OK,
			"Scene '%s' loaded: %u nodes, %u links, %u frames",
			name,
			static_cast<u32>(view.m_Nodes.size()),
			static_cast<u32>(view.m_Links.size()),
			static_cast<u32>(view.m_Frames.size())
		);

		return true;
	}

	u32 StartupFrameCount(const WorkspaceOptions& options)
	{
		const bool hasTour = options.m_TourPath[0] != '\0'; // its step selects and shows a node after the startup options
		const bool hasPanel = options.m_OpenPanel[0] != '\0';
		const bool hasView = HasViewOption(options);

		if (hasTour || hasPanel || hasView)
		{
			return STARTUP_VIEW_FRAME_COUNT;
		}

		return options.m_ImportPath[0] != '\0' || options.m_DocumentPath[0] != '\0' ? STARTUP_FILE_FRAME_COUNT : 1;
	}

	void InitializeWorkspace(editor::Workspace& workspace, const WorkspaceOptions& options, const app::EngineContext& engine)
	{
		workspace.m_Options = options;
		workspace.m_Engine = engine;
		workspace.m_StressPanel.m_Context = { .m_Jobs = engine.m_Jobs };
		workspace.m_StressPanel.m_FixedFrameSeconds = options.m_IsScripted ? SCRIPTED_FRAME_SECONDS : 0.0f;

		if (engine.m_Memory != nullptr)
		{
			workspace.m_StressPanel.m_Context.m_Allocator = engine.m_Memory->m_Persistent;
		}

		workspace.m_ShouldResetLayout = options.m_ShouldResetLayout;
		workspace.m_PerformancePanel.m_IsHUDVisible = options.m_ShouldShowPerformanceHUD;
		// set here and not by the settings file, which the first run does not have
		workspace.m_PerformancePanel.m_IsHUDShownByFlagOnly = options.m_ShouldShowPerformanceHUD;
		editor::LogToWorkspace(workspace, editor::LogLevel::INFO, "PrismLab editor started");
		editor::LogToWorkspace
		(
			workspace,
			editor::LogLevel::INFO,
			"Document: engine::graph with a UI sidecar, one undo tree for both (View > History)"
		);

		editor::LogToWorkspace
		(
			workspace,
			editor::LogLevel::INFO,
			"Viewport: live GPU preview when a GPU and DXC are available, else a CPU placeholder"
		);

		SetFrameGraph(workspace.m_FrameGraphPanel, MakeDemoFrameGraph(), false);
		BindOutliner(workspace.m_OutlinerPanel, engine);
		// The outliner starts with the viewer's built-in model; the viewer re-fills it when it loads a glTF file.
		SetOutlinerModel
		(
			workspace.m_OutlinerPanel,
			render::MakeMaterialGridModel(MATERIAL_GRID_COLUMNS, MATERIAL_GRID_ROWS),
			""
		);

		bool isInspectorBound = false;

		if (engine.m_Registry)
		{
			isInspectorBound = BindNodeSettingsInspector(workspace.m_NodeSettingsInspector, *engine.m_Registry);
		}

		if (isInspectorBound)
		{
			editor::LogToWorkspace(workspace, editor::LogLevel::OK, "Inspector: generated from Source/Reflect type tables");
		}
		else
		{
			editor::LogToWorkspace
			(
				workspace,
				editor::LogLevel::WARN,
				"Inspector: reflection not built in, using the hand-written panel"
			);
		}

		ReportUnknownPanels(workspace, options.m_OpenPanel);

		editor::LoadScene(workspace, options.m_Scene);

		if (!workspace.m_Document)
		{
			editor::LoadScene(workspace, "material");
		}
	}

	// Takes the scene or file of an allowed request; empty when there is none. A later key of the frame that allowed it may
	// have changed the document (Ctrl+N and Ctrl+Z together): then the user is asked again.
	static std::string TakePendingTarget(editor::Workspace& workspace, std::string& pending, editor::DiscardAction action)
	{
		std::string target = std::exchange(pending, std::string());

		const bool hasTarget = !target.empty();
		const bool isAllowed = IsPermissionCurrent(workspace);

		if (!hasTarget || isAllowed)
		{
			return target;
		}

		editor::RequestDiscard(workspace, action, target.c_str());

		return std::string();
	}

	static void ApplyPendingDocumentRequests(editor::Workspace& workspace)
	{
		// A quit may be asked about between the answer that allowed a new document and this frame: the document waits, as
		// replacing it would drop the question.
		const bool isQuitAsked = workspace.m_PendingDiscard == editor::DiscardAction::QUIT;

		if (isQuitAsked)
		{
			return;
		}

		const std::string scene = TakePendingTarget(workspace, workspace.m_PendingScene, DiscardAction::NEW_SCENE);

		if (!scene.empty())
		{
			editor::LoadScene(workspace, scene.c_str());
		}

		const std::string openPath =
			TakePendingTarget(workspace, workspace.m_PendingOpenPath, DiscardAction::OPEN_RECENT_DOCUMENT);

		if (!openPath.empty())
		{
			OpenRecentDocument(workspace, openPath.c_str());
		}

		const std::string importPath =
			TakePendingTarget(workspace, workspace.m_PendingImportPath, DiscardAction::IMPORT_MATERIALX_FILE);

		if (!importPath.empty())
		{
			ImportMaterialXFile(workspace, importPath.c_str());
		}

		if (workspace.m_IsTourStartPending)
		{
			BeginPendingTour(workspace);
		}
	}

	// Dear ImGui brings a tab into view when it is selected. The dock beside the Log gets its tabs and its width later, so the
	// selected tab could stand outside it from the start: it is brought into view again after each of these changes.
	static void KeepSelectedTabInView(editor::Workspace& workspace)
	{
		const ImGuiWindow* const log = ImGui::FindWindowByName("Log");
		ImGuiTabBar* const tabs = log != nullptr && log->DockNode != nullptr ? log->DockNode->TabBar : nullptr;

		if (tabs == nullptr)
		{
			return;
		}

		const f32 width = tabs->BarRect.GetWidth();
		const bool isChanged = width != workspace.m_LogTabBarWidth || tabs->Tabs.Size != workspace.m_LogTabCount;
		workspace.m_LogTabBarWidth = width;
		workspace.m_LogTabCount = tabs->Tabs.Size;

		if (isChanged && tabs->NextScrollToTabId == 0)
		{
			tabs->NextScrollToTabId = tabs->SelectedTabId;
		}
	}

	static void SetUpDockSpace(editor::Workspace& workspace)
	{
		const ImGuiViewport* viewport = ImGui::GetMainViewport();
		const ImGuiID dockspace = ImGui::GetID("PrismLabDock");
		const bool firstRun = ImGui::DockBuilderGetNode(dockspace) == nullptr;

		if (firstRun || workspace.m_ShouldResetLayout)
		{
			// `--open framegraph` gives the bottom dock most of the height so the plan is readable
			const std::string_view opened = workspace.m_Options.m_OpenPanel;
			const bool isWide = DoesPanelListName(opened, "framegraph") || DoesPanelListName(opened, "stress");
			BuildDefaultLayout(dockspace, viewport, isWide ? DOCK_BOTTOM_FRACTION_WIDE : DOCK_BOTTOM_FRACTION);

			workspace.m_ShouldResetLayout = false;
		}

		KeepSelectedTabInView(workspace);
		ImGui::DockSpaceOverViewport(dockspace, viewport);

		if (workspace.m_FrameIndex < 3 && !workspace.m_Options.m_HasZoom)
		{
			// the dock layout settles over the first frames: fit again with the final size
			workspace.m_Canvas.m_IsFitPending = true;
		}
	}

	static void DrawDockedPanels(editor::Workspace& workspace)
	{
		DrawGraph(workspace);
		DrawLibrary(workspace);
		DrawInspector(workspace);
		DrawViewport(workspace);
		DrawLog(workspace);
		workspace.m_FrameGraphPanel.m_Widgets = &workspace.m_Widgets;
		workspace.m_StressPanel.m_Widgets = &workspace.m_Widgets;
		workspace.m_ModelViewerPanel.m_Widgets = &workspace.m_Widgets;
		workspace.m_OutlinerPanel.m_Widgets = &workspace.m_Widgets;
		workspace.m_Canvas.m_Widgets = &workspace.m_Widgets;
		workspace.m_Scratch.m_FieldEdits.m_Widgets = &workspace.m_Widgets;
		DrawFrameGraphPanel(workspace.m_FrameGraphPanel);
		DrawStressPanel(workspace.m_StressPanel);
		const editor::MaterialResult* const material = workspace.m_Document->Material();
		// version 0: nothing has compiled yet
		workspace.m_ModelViewerPanel.m_HasGraphMaterial = material != nullptr && material->m_Version != 0;
		workspace.m_ModelViewerPanel.m_ModelFolderRect =
			workspace.m_Probe != nullptr ? &workspace.m_Probe->m_ModelFolderRect : nullptr;
		DrawModelViewerPanel(workspace.m_ModelViewerPanel);
		LogModelWarnings(workspace);
		UpdateSceneRecovery(workspace);
		UpdateOutliner(workspace.m_OutlinerPanel);
		DrawOutlinerPanel(workspace.m_OutlinerPanel);
		DrawHistoryWindow(workspace);
		workspace.m_PerformancePanel.m_IsIdleThrottled = workspace.m_IsIdleThrottled;
		DrawPerformancePanel(workspace.m_PerformancePanel);
	}

	void DrawWorkspace(editor::Workspace& workspace, f32 framesPerSecond)
	{
		PROFILE_ZONE("DrawWorkspace");
		workspace.m_FramesPerSecond = framesPerSecond;
		ui::SetTooltipsShown(workspace.m_ShowTooltips);
		ui::UpdateFingerScroll(workspace.m_FingerScroll, workspace.m_ModelViewerPanel.m_IsPictureHeld);
		ui::ApplyScaledPointerDistances(ImGui::GetIO());
		ApplyPendingDocumentRequests(workspace);

		ApplyStartupFiles(workspace);
		workspace.m_Document->SetJobSystem(workspace.m_Engine.m_Jobs);
		workspace.m_Document->SetMemory(workspace.m_Engine.m_Memory);
		workspace.m_Document->Update();
		UpdateAutosave(workspace, ImGui::GetIO().DeltaTime);

		LogMaterialCompile(workspace);
		CheckStartupDocumentCompiles(workspace);

		// The named controls are recorded only while a tour plays or a test probe looks (UI/WidgetTable.h).
		const bool isTourRunning = workspace.m_Tour.m_Status == TourStatus::RUNNING;
		const bool isTourFinished = workspace.m_Tour.m_Status == TourStatus::FINISHED;
		const bool isProbing = workspace.m_Probe != nullptr;
		ui::BeginWidgetFrame(workspace.m_Widgets, isTourRunning || isTourFinished || isProbing);

		// A click starts an undo step of its own, also while a text field still holds the one before open.
		if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
		{
			workspace.m_Document->EndCoalescing();
		}

		DrawMenuBar(workspace);
		DrawStatusBar(workspace);

		SetUpDockSpace(workspace);
		DrawDockedPanels(workspace);
		HandleGlobalShortcuts(workspace);

		// A drag (slider, card width, socket value) is one undo step while the button is held; releasing it ends the step.
		// Typing into a field that edits at every key (the hex field of a colour picker) is one step too, while the field
		// has the keyboard, and so are the arrow keys on a value that Space holds.
		const bool isMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
		const bool isTextInputWanted = ImGui::GetIO().WantTextInput;
		const bool isValueHeld = ui::IsValueHeldByKeyboard();

		if (!isMouseDown && !isTextInputWanted && !isValueHeld)
		{
			workspace.m_Document->EndCoalescing();
		}

		if (!workspace.m_IsStartupApplied && workspace.m_FrameIndex >= STARTUP_OPTIONS_FRAME)
		{
			ApplyStartupOptions(workspace);
			workspace.m_IsStartupApplied = true;

			// The frames before fitted the whole graph again: the step of a startup tour moves it to its node once more.
			if (!HasViewOption(workspace.m_Options))
			{
				workspace.m_TourFocusedStep = editor::NO_TOUR_INDEX;
			}
		}

		if (workspace.m_FrameIndex == StartupPopupFrame(workspace.m_Options.m_OpenPanel))
		{
			ApplyStartupPopups(workspace, workspace.m_Options.m_OpenPanel);
		}

		DrawSearchPopup(workspace);
		DrawCommandPalette(workspace);

		if (workspace.m_IsShortcutsWindowOpen)
		{
			DrawShortcutsWindow(workspace.m_IsShortcutsWindowOpen, CachedKeyboardShortcutRows());
		}

		DrawPreferencesAndHUD(workspace);
		DrawTourOverlay(workspace);
		RetryQuitAfterTextEdit(workspace);
		DrawDiscardQuestion(workspace);
		DrawOverwriteQuestion(workspace); // after the one above, whose Save may have opened it
		DrawRecoveryQuestion(workspace);
		++workspace.m_FrameIndex;
	}
} // namespace editor
