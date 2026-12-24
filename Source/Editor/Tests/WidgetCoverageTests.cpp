// Source/Editor/Tests/WidgetCoverageTests.cpp
// Every control that Docs/EDITOR_FEATURES.md lists under "Controls found in editor source" has a name in the widget table
// (UI/WidgetTable.h), so that a tour step can point at it. A headless editor is driven through the states that draw the
// controls: panels brought forward, menus and popups opened with input events fed to Dear ImGui, a node of each input type
// selected, the modals asked. The table of every frame is gathered, and for each listed control the name
// "<file>/<call>/<label>" must be among the gathered names; a Begin or BeginPopupModal entry is a window, which must have
// been drawn. A control that no headless frame can draw is named in UNREACHABLE_CONTROLS with its reason.
// The test reads the page at run time (PRISMLAB_DOCS_FOLDER), so a control added to the page without a record call in the
// code fails here.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/Document.h"
#include "Editor/DocumentFile.h"
#include "Editor/FrameGraphPanel.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/OutlinerPanel.h"
#include "Editor/Tour.h"
#include "Editor/Workspace.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"
#include "Scene/Scene.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr f32 DISPLAY_WIDTH = 1600.0f;
	constexpr f32 DISPLAY_HEIGHT = 2000.0f; // tall: the Outliner under the Library keeps its rows in view
	constexpr f32 FRAMES_PER_SECOND = 60.0f;
	// the dock layout and a new window take some frames to appear
	constexpr u32 SETTLE_FRAMES = 6;
	// a menu, a popup or a combo opens in the frame after the click that asks for it
	constexpr u32 POPUP_FRAMES = 3;
	// frames the pointer rests on a widget before a click, so that it is hovered
	constexpr u32 HOVER_FRAMES = 2;
	// frames a window needs to scroll a widget into view
	constexpr u32 SCROLL_FRAMES = 2;
	// Escape presses that close a menu with its submenus
	constexpr u32 MENU_DEPTH = 3;
	// a page that lists fewer controls was not read
	constexpr std::size_t MINIMUM_CONTROL_COUNT = 100;
	// the texture id of a picture the host would have drawn; nothing reads it without a renderer
	constexpr u64 PICTURE_TEXTURE_ID = 1;
	constexpr u32 PICTURE_SIZE = 64;
	constexpr u64 BUFFER_BYTES = 4096;
	constexpr const char* INVENTORY_FILE = "EDITOR_FEATURES.md";
	constexpr const char* INVENTORY_SECTION = "## Controls found in editor source";
	constexpr const char* TOUR_FILE_STEM = "node_editor_basics";

	// The Inspector's widget of each input type of a node card; one node of each type shows them all.
	constexpr const char* INSPECTOR_FIELD_NAMES[] =
	{
		"Workspace/DragFloat/##v",
		"Workspace/ColorEdit3/##c",
		"Workspace/Checkbox/##b",
		"Workspace/DragInt/##i",
		"Workspace/DragFloat/##f",
	};

	// What no headless frame can draw, with the reason. Kept as short as it honestly can be.
	struct UnreachableControl
	{
		const char* m_Name;
		const char* m_Reason;
	};

	constexpr UnreachableControl UNREACHABLE_CONTROLS[] =
	{
		{
			.m_Name = "Inspector/BeginCombo/##v",
			.m_Reason = "no struct the editor inspects (NodeSettings, NodeRecord) has an enum field, so no combo is drawn",
		},
		{
			.m_Name = "Inspector/DragScalar/##v",
			.m_Reason = "the only integers of an inspected struct (NodeRecord's import links) are read-only, drawn as text",
		},
	};

	const reflect::Registry& Registry()
	{
		static const reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			editor::RegisterEditorReflection(created);
			material::RegisterNodeRecords(created);
			std::string errors;
			REQUIRE_MESSAGE(reflect::FinalizeRegistry(created, &errors), errors);

			return created;
		}();

		return registry;
	}

	// An ImGui context without a window or a renderer backend. Declare it before the workspace, so that it outlives it.
	struct HeadlessUI
	{
		HeadlessUI()
		{
			m_Context = ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			// as the editor sets them: without keyboard navigation Escape closes no popup and the next click is swallowed
			io.ConfigFlags |= ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_NavEnableKeyboard;
			io.DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT);
			u8* pixels = nullptr;
			int width = 0;
			int height = 0;
			// headless: build the atlas ourselves
			io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

			// the font pointers end with this ImGui context, not in the built-in one
			ui::SetCurrentContext(&m_Ui);
		}

		~HeadlessUI()
		{
			ui::SetCurrentContext(nullptr);
			ImGui::DestroyContext(m_Context);
		}

		HeadlessUI(const HeadlessUI&) = delete;
		HeadlessUI& operator=(const HeadlessUI&) = delete;

		ImGuiContext* m_Context = nullptr;
		ui::Context m_Ui;
	};

	// One control of the page: "- [ ] `Call` `Label`: ..." under "### File.cpp".
	struct ListedControl
	{
		std::string m_Call;
		std::string m_Label;
		std::string m_Name; // "<file stem>/<call>/<label>"
		bool m_IsWindow = false; // Begin or BeginPopupModal: found as a window, not as a row
	};

	// The editor under test, with what its frames showed.
	struct Session
	{
		editor::Workspace* m_Workspace = nullptr;
		editor::WidgetProbe m_Probe; // makes the workspace record its widget table
		std::vector<std::string> m_WatchedWindows; // the titles of the windows the page lists
		std::set<std::string> m_Names; // every row of every frame
		std::set<std::string> m_Windows; // the watched windows that were drawn in some frame
		u32 m_MostDroppedRows = 0;
	};

	// ---------------------------------------------------------------------------------------------------------------------
	// The page

	void ReadInventoryLine(const std::string& line, std::string& stem, std::vector<ListedControl>& controls)
	{
		if (line.rfind("### ", 0) == 0)
		{
			const std::size_t stemBegin = 4;
			const std::size_t stemEnd = line.find(".cpp");

			stem = line.substr(stemBegin, stemEnd == std::string::npos ? std::string::npos : stemEnd - stemBegin);

			return;
		}

		if (line.rfind("- [", 0) != 0)
		{
			return;
		}

		const std::size_t callBegin = line.find('`');
		const std::size_t callEnd = line.find('`', callBegin + 1);
		const std::size_t labelBegin = line.find('`', callEnd + 1);
		const std::size_t labelEnd = line.find('`', labelBegin + 1);

		if (labelEnd == std::string::npos)
		{
			return;
		}

		ListedControl control;
		control.m_Call = line.substr(callBegin + 1, callEnd - callBegin - 1);
		control.m_Label = line.substr(labelBegin + 1, labelEnd - labelBegin - 1);
		control.m_Name = stem + "/" + control.m_Call + "/" + control.m_Label;
		control.m_IsWindow = control.m_Call == "Begin" || control.m_Call == "BeginPopupModal";
		controls.push_back(control);
	}

	std::vector<ListedControl> ReadInventory()
	{
		const std::string path = std::string(PRISMLAB_DOCS_FOLDER) + INVENTORY_FILE;
		std::ifstream file(path);
		REQUIRE_MESSAGE(file.is_open(), "cannot read " << path);

		std::vector<ListedControl> controls;
		std::string stem;
		std::string line;
		bool isInSection = false;

		while (std::getline(file, line))
		{
			if (!line.empty() && line.back() == '\r')
			{
				line.pop_back();
			}

			if (line.rfind("## ", 0) == 0)
			{
				isInSection = line == INVENTORY_SECTION;

				continue;
			}

			if (isInSection)
			{
				ReadInventoryLine(line, stem, controls);
			}
		}

		return controls;
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Frames and input

	// Adds the rows of the frame just drawn and the watched windows that were drawn in it.
	void GatherFrame(Session& session)
	{
		const ui::WidgetTable& table = session.m_Workspace->m_Widgets;

		for (u32 row = 0; row < table.m_Count; ++row)
		{
			session.m_Names.insert(table.m_Rows[row].m_Name);
		}

		session.m_MostDroppedRows = std::max(session.m_MostDroppedRows, table.m_DroppedCount);

		for (const std::string& title : session.m_WatchedWindows)
		{
			const ImGuiWindow* window = ImGui::FindWindowByName(title.c_str());

			if (window != nullptr && window->Active)
			{
				session.m_Windows.insert(title);
			}
		}
	}

	void RunFrame(Session& session)
	{
		ImGui::NewFrame();
		editor::DrawWorkspace(*session.m_Workspace, FRAMES_PER_SECOND);
		ImGui::Render();
		GatherFrame(session);
	}

	void RunFrames(Session& session, u32 count)
	{
		for (u32 frame = 0; frame < count; ++frame)
		{
			RunFrame(session);
		}
	}

	void MoveMouse(Session& session, ui::Vec2 point)
	{
		ImGui::GetIO().AddMousePosEvent(point.x, point.y);
		RunFrames(session, HOVER_FRAMES);
	}

	// A press and a release of `button` where the mouse stands, then the frames in which what it opened is drawn.
	void ClickMouse(Session& session, ImGuiMouseButton button)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.AddMouseButtonEvent(button, true);
		RunFrame(session);
		io.AddMouseButtonEvent(button, false);
		RunFrame(session);
		RunFrames(session, POPUP_FRAMES);
	}

	void PressKey(Session& session, ImGuiKey key)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.AddKeyEvent(key, true);
		RunFrame(session);
		io.AddKeyEvent(key, false);
		RunFrame(session);
	}

	void CloseMenus(Session& session)
	{
		for (u32 press = 0; press < MENU_DEPTH; ++press)
		{
			PressKey(session, ImGuiKey_Escape);
		}
	}

	// The row of the last frame called `name`, scrolled into view when its window clips it; null when it was not drawn or
	// stays out of view.
	const ui::WidgetRow* FindVisibleRow(Session& session, const char* name)
	{
		ui::WidgetTable& table = session.m_Workspace->m_Widgets;
		const ui::WidgetRow* row = ui::FindWidgetRow(table, name);

		if (row != nullptr && !row->m_IsVisible)
		{
			ui::RequestWidgetScroll(table, name);
			RunFrames(session, SCROLL_FRAMES);
			row = ui::FindWidgetRow(table, name);
		}

		const bool isVisible = row != nullptr && row->m_IsVisible;

		return isVisible ? row : nullptr;
	}

	// Moves the mouse over the widget `name` and clicks it. False when the widget is not on screen.
	bool ClickWidget(Session& session, const char* name, ImGuiMouseButton button)
	{
		const ui::WidgetRow* row = FindVisibleRow(session, name);

		if (row == nullptr)
		{
			MESSAGE("not on screen, so not clicked: ", std::string(name));

			return false;
		}

		MoveMouse(session, ui::RectCenter(row->m_Rect));
		ClickMouse(session, button);

		return true;
	}

	void ClickEach(Session& session, std::span<const char* const> names)
	{
		for (const char* name : names)
		{
			ClickWidget(session, name, ImGuiMouseButton_Left);
		}
	}

	// Brings the dock tab or window `title` forward and draws it.
	void ShowWindow(Session& session, const char* title)
	{
		ImGui::SetWindowFocus(title);
		RunFrames(session, SETTLE_FRAMES);
	}

	// Ctrl+click on the first box of the inspector field `name` and `text`, without Enter.
	void TypeIntoField(Session& session, const char* name, const char* text)
	{
		constexpr f32 INTO_FIRST_BOX_PIXELS = 12.0f;
		const ui::WidgetRow* row = FindVisibleRow(session, name);
		REQUIRE(row != nullptr);
		MoveMouse(session, { .x = row->m_Rect.min.x + INTO_FIRST_BOX_PIXELS, .y = ui::RectCenter(row->m_Rect).y });
		ImGuiIO& io = ImGui::GetIO();
		io.AddKeyEvent(ImGuiMod_Ctrl, true);
		ClickMouse(session, ImGuiMouseButton_Left);
		io.AddKeyEvent(ImGuiMod_Ctrl, false);
		RunFrame(session);
		io.AddInputCharactersUTF8(text);
		RunFrame(session);
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// The graph

	void SelectOnly(editor::Workspace& workspace, u32 node)
	{
		ui::ClearSelection(workspace.m_Canvas);
		workspace.m_Canvas.m_IsNodeSelected.Resize(static_cast<u32>(workspace.m_Document->View().m_Nodes.size()));
		workspace.m_Canvas.m_IsNodeSelected.Set(node);
	}

	// Whether the last frame drew something of `color` within `area`.
	bool IsDrawnWithin(const ui::Rect& area, u32 color)
	{
		for (const ImDrawList* drawList : ImGui::GetDrawData()->CmdLists)
		{
			for (const ImDrawVert& vertex : drawList->VtxBuffer)
			{
				const bool isInside = vertex.pos.x >= area.min.x && vertex.pos.x <= area.max.x && vertex.pos.y >= area.min.y &&
					vertex.pos.y <= area.max.y;

				if (isInside && vertex.col == color)
				{
					return true;
				}
			}
		}

		return false;
	}

	bool HasValueInput(const editor::NodeType& nodeType, ui::SocketType type)
	{
		for (const editor::SocketDeclaration& input : nodeType.m_Inputs)
		{
			const bool isMatch = input.m_Type == type && input.m_HasValue;

			if (isMatch)
			{
				return true;
			}
		}

		return false;
	}

	// Adds the first node type with an unlinked input of `type` at the middle of the canvas and selects it; the new node, or
	// ui::INVALID_INDEX when no type has such an input.
	u32 AddNodeWithInput(editor::Workspace& workspace, ui::SocketType type)
	{
		const std::vector<editor::NodeType>& nodeTypes = workspace.m_Document->NodeTypes();

		for (u32 index = 0; index < nodeTypes.size(); ++index)
		{
			if (HasValueInput(nodeTypes[index], type))
			{
				const u32 node = workspace.m_Document->AddNode(index, workspace.m_GraphCenterWorld);
				SelectOnly(workspace, node);

				return node;
			}
		}

		return ui::INVALID_INDEX;
	}

	// The first socket of `type` whose value field is on a card, after the canvas laid the cards out.
	u32 FindValueSocket(const editor::Workspace& workspace, ui::SocketType type)
	{
		const ui::GraphView view = workspace.m_Document->View();

		for (u32 socket = 0; socket < view.m_Sockets.size(); ++socket)
		{
			if (view.m_Sockets[socket].m_Type != type)
			{
				continue;
			}

			if (ui::HasValueField(workspace.m_Canvas, view, socket))
			{
				return socket;
			}
		}

		return ui::INVALID_INDEX;
	}

	// A right click on the value field of a vector input opens the canvas context menu with the reset items.
	void ExploreGraphContextMenu(Session& session)
	{
		editor::Workspace& workspace = *session.m_Workspace;
		AddNodeWithInput(workspace, ui::SocketType::VECTOR);
		RunFrames(session, SETTLE_FRAMES);
		const u32 socket = FindValueSocket(workspace, ui::SocketType::VECTOR);

		if (socket == ui::INVALID_INDEX)
		{
			return;
		}

		const ui::CanvasState& canvas = workspace.m_Canvas;
		const ui::Vec2 fieldCenter = ui::RectCenter(ui::ValueFieldRect(canvas, socket, 0));
		MoveMouse(session, ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, fieldCenter));
		ClickMouse(session, ImGuiMouseButton_Right);
		CloseMenus(session);
	}

	// The typed input and the colour picker of a card's value field, started through the canvas.
	void ExploreValueEdit(Session& session, ui::SocketType type, ui::ValueEditType edit)
	{
		editor::Workspace& workspace = *session.m_Workspace;
		AddNodeWithInput(workspace, type);
		RunFrames(session, SETTLE_FRAMES);
		const u32 socket = FindValueSocket(workspace, type);

		if (socket == ui::INVALID_INDEX)
		{
			return;
		}

		ui::BeginValueEdit(workspace.m_Canvas, workspace.m_Document->View(), socket, edit);
		RunFrames(session, POPUP_FRAMES);
		ui::EndValueEdit(workspace.m_Canvas);
		RunFrames(session, POPUP_FRAMES);
	}

	bool AreInspectorFieldsSeen(const Session& session)
	{
		for (const char* name : INSPECTOR_FIELD_NAMES)
		{
			if (!session.m_Names.contains(name))
			{
				return false;
			}
		}

		return true;
	}

	// Selects one node type after the other until the Inspector has drawn the widget of every input type.
	void ExploreInspectorFields(Session& session)
	{
		editor::Workspace& workspace = *session.m_Workspace;
		const u32 typeCount = static_cast<u32>(workspace.m_Document->NodeTypes().size());

		for (u32 type = 0; type < typeCount && !AreInspectorFieldsSeen(session); ++type)
		{
			const u32 node = workspace.m_Document->AddNode(type, workspace.m_GraphCenterWorld);
			SelectOnly(workspace, node);
			RunFrames(session, HOVER_FRAMES);
		}

		// the node settings as plain checkboxes, as drawn when no reflected NodeSettings type is bound
		workspace.m_NodeSettingsInspector.m_Type = nullptr;
		RunFrames(session, HOVER_FRAMES);
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// The panels

	// A node in the Outliner scene, selected: its row, its context menu, the inspector of its record, the toolbar questions.
	void ExploreOutliner(Session& session)
	{
		editor::Workspace& workspace = *session.m_Workspace;
		editor::OutlinerPanel& outliner = workspace.m_OutlinerPanel;
		const scene::NodeHandle node = editor::OutlinerAddNode(outliner, scene::NodeHandle{}, "Coverage node");
		editor::OutlinerSelect(outliner, node, false);
		RunFrames(session, SETTLE_FRAMES);
		ClickWidget(session, "OutlinerPanel/TreeNodeEx/Coverage node", ImGuiMouseButton_Right);
		MESSAGE
		(
			"popup open after the right click on the Outliner row: ",
			ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)
		);

		CloseMenus(session);

		outliner.m_IsLoadConfirmPending = true;
		RunFrames(session, HOVER_FRAMES);
		outliner.m_IsLoadConfirmPending = false;
		outliner.m_IsModelChangeWaiting = true;
		RunFrames(session, HOVER_FRAMES);
		outliner.m_IsModelChangeWaiting = false;
		outliner.m_IsSaveConfirmPending = true;
		RunFrames(session, HOVER_FRAMES);
		outliner.m_IsSaveConfirmPending = false;
		RunFrame(session);
	}

	// The Model Viewer with a picture, its first light open and its combos open.
	void ExploreModelViewer(Session& session)
	{
		editor::ModelViewerPanel& viewer = session.m_Workspace->m_ModelViewerPanel;
		viewer.m_Texture = PICTURE_TEXTURE_ID;
		viewer.m_TextureWidth = PICTURE_SIZE;
		viewer.m_TextureHeight = PICTURE_SIZE;
		ShowWindow(session, "Model Viewer");

		const char* const steps[] =
		{
			"ModelViewerPanel/CollapsingHeader/Lights",
			"ModelViewerPanel/TreeNode/(dynamic)",
			"ModelViewerPanel/BeginCombo/Type",
		};

		for (const char* step : steps)
		{
			ClickWidget(session, step, ImGuiMouseButton_Left);
		}

		CloseMenus(session);
		// the light controls differ by type: a directional light casts shadows, a spot light has a distance and a cone
		viewer.m_Request.m_Lights[0].m_Type = editor::PanelLightType::SPOT;
		RunFrames(session, HOVER_FRAMES);
		ClickWidget(session, "ModelViewerPanel/BeginCombo/Model", ImGuiMouseButton_Left);
		CloseMenus(session);
	}

	// The Frame Graph with a buffer in its plan, so that the section of buffers and barriers is drawn.
	void ExploreFrameGraph(Session& session)
	{
		render::FrameGraphDebugView view = editor::MakeDemoFrameGraph();
		view.m_Buffers.push_back({ .m_Name = "Coverage buffer", .m_Size = BUFFER_BYTES });
		editor::SetFrameGraph(session.m_Workspace->m_FrameGraphPanel, view, false);
		ShowWindow(session, "Frame Graph");
	}

	// The tabs beside the Log, one after the other.
	void ExploreBottomTabs(Session& session)
	{
		ShowWindow(session, "Log");
		ShowWindow(session, "History");
		ShowWindow(session, "Performance");
		ShowWindow(session, "Renderer Stress");
		ClickWidget(session, "StressPanel/BeginCombo/Instances", ImGuiMouseButton_Left);
		CloseMenus(session);
		ExploreFrameGraph(session);
		ExploreModelViewer(session);
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// Menus and windows

	void ExploreMenuBar(Session& session)
	{
		editor::Workspace& workspace = *session.m_Workspace;
		workspace.m_RecentFiles.push_back("coverage/recent.prismdoc");

		const char* const fileMenus[] =
		{
			"Workspace/BeginMenu/File",
			"Workspace/BeginMenu/Autosave",
			"Workspace/BeginMenu/Open recent",
			"Workspace/BeginMenu/Bundled Examples",
		};

		ClickEach(session, fileMenus);
		CloseMenus(session);

		const char* const otherMenus[] =
		{
			"Workspace/BeginMenu/Edit",
			"Workspace/BeginMenu/View",
			"Workspace/BeginMenu/Node",
		};

		for (const char* menu : otherMenus)
		{
			ClickWidget(session, menu, ImGuiMouseButton_Left);
			CloseMenus(session);
		}

		const char* const helpMenus[] =
		{
			"Workspace/BeginMenu/Help",
			"Workspace/BeginMenu/Tours",
		};

		ClickEach(session, helpMenus);
		CloseMenus(session);
	}

	// The windows that a flag of the workspace opens: the command palette, the add-node search, the Preferences, the shortcuts
	// and the Performance HUD.
	void ExploreFlagWindows(Session& session)
	{
		editor::Workspace& workspace = *session.m_Workspace;

		workspace.m_IsPaletteOpen = true;
		workspace.m_WasPaletteJustOpened = true;
		workspace.m_PaletteQuery[0] = '\0';
		RunFrames(session, SETTLE_FRAMES);
		workspace.m_IsPaletteOpen = false;
		RunFrame(session);

		workspace.m_IsSearchOpen = true;
		workspace.m_WasSearchJustOpened = true;
		workspace.m_SearchQuery[0] = '\0';
		workspace.m_SearchIndex = 0;
		workspace.m_SearchWorldPosition = workspace.m_GraphCenterWorld;
		workspace.m_SearchFromSocket = ui::INVALID_INDEX;
		RunFrames(session, SETTLE_FRAMES);
		workspace.m_IsSearchOpen = false;
		RunFrame(session);

		workspace.m_IsPreferencesOpen = true;
		workspace.m_IsShortcutsWindowOpen = true;
		workspace.m_PerformancePanel.m_IsHUDVisible = true;
		RunFrames(session, SETTLE_FRAMES);
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// The tour and the modals

	// The question before a tour over unsaved work, the wait for a save, the player's buttons on a tour played to its end.
	void ExploreTour(Session& session)
	{
		editor::Workspace& workspace = *session.m_Workspace;
		editor::TourRun& run = workspace.m_Tour;
		const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + TOUR_FILE_STEM + editor::TOUR_FILE_EXTENSION;

		// unsaved work: the tour asks first
		workspace.m_Document->AddNode(0, workspace.m_GraphCenterWorld);
		REQUIRE(editor::StartTourFromPath(workspace, path.c_str()));
		RunFrames(session, SETTLE_FRAMES);
		ClickWidget(session, "Workspace/Button/Cancel", ImGuiMouseButton_Left);

		// "Save first": the player waits for the save
		REQUIRE(editor::StartTourFromPath(workspace, path.c_str()));
		editor::SaveBeforeTour(workspace);
		RunFrames(session, SETTLE_FRAMES);
		ClickWidget(session, "Workspace/Button/Cancel the tour", ImGuiMouseButton_Left);
		RunFrames(session, HOVER_FRAMES);

		// a saved document: the tour plays
		workspace.m_Document->MarkSaved();
		REQUIRE(editor::StartTourFromPath(workspace, path.c_str()));
		RunFrames(session, SETTLE_FRAMES);
		REQUIRE(run.m_Status == editor::TourStatus::RUNNING);
		REQUIRE(editor::TourNext(run, *workspace.m_Document));
		RunFrames(session, HOVER_FRAMES);

		// an edit between steps: the player offers the way back
		workspace.m_Document->AddNode(0, workspace.m_GraphCenterWorld);
		RunFrames(session, HOVER_FRAMES);
		REQUIRE(editor::ReturnToTour(run, *workspace.m_Document));

		while (run.m_Status == editor::TourStatus::RUNNING)
		{
			REQUIRE(editor::TourNext(run, *workspace.m_Document));
		}

		RunFrames(session, SETTLE_FRAMES);
		ClickWidget(session, "Workspace/Button/Close", ImGuiMouseButton_Left);
	}

	// The "Unsaved changes" question of a quit and the "Recover last session" offer. A scripted run never asks, so the
	// workspace is not scripted from here on.
	void ExploreModals(Session& session)
	{
		editor::Workspace& workspace = *session.m_Workspace;
		workspace.m_Options.m_IsScripted = false;
		workspace.m_Document->AddNode(0, workspace.m_GraphCenterWorld);
		const bool isAsking = !editor::RequestDiscard(workspace, editor::DiscardAction::QUIT, "");
		REQUIRE(isAsking);
		RunFrames(session, SETTLE_FRAMES);
		ClickWidget(session, "Workspace/Button/Cancel", ImGuiMouseButton_Left);

		workspace.m_IsOverwriteQuestionOpen = true; // as a Save over a changed file sets it
		RunFrames(session, SETTLE_FRAMES);
		ClickWidget(session, "Workspace/Button/Cancel", ImGuiMouseButton_Left);
		REQUIRE(!workspace.m_IsOverwriteQuestionOpen);

		editor::RecoveryOffer offer;
		offer.m_AutosavePath = "coverage/recover.autosave";
		workspace.m_Autosave.m_RecoveryOffers.push_back(offer);
		RunFrames(session, SETTLE_FRAMES);
		// Escape dismisses the offer for this run and leaves the autosave file alone
		PressKey(session, ImGuiKey_Escape);
	}

	// ---------------------------------------------------------------------------------------------------------------------
	// The check

	const char* UnreachableReason(const std::string& name)
	{
		for (const UnreachableControl& control : UNREACHABLE_CONTROLS)
		{
			if (name == control.m_Name)
			{
				return control.m_Reason;
			}
		}

		return nullptr;
	}

	bool WasDrawn(const Session& session, const ListedControl& control)
	{
		return control.m_IsWindow ? session.m_Windows.contains(control.m_Label) : session.m_Names.contains(control.m_Name);
	}

	void CheckListedControl(const Session& session, const ListedControl& control)
	{
		const bool isDrawn = WasDrawn(session, control);
		const char* reason = UnreachableReason(control.m_Name);

		if (reason != nullptr)
		{
			// an entry that became reachable has to leave the list: say so without failing
			WARN_MESSAGE(!isDrawn, control.m_Name << " is drawn now: remove it from UNREACHABLE_CONTROLS");

			return;
		}

		CHECK_MESSAGE
		(
			isDrawn,
			control.m_Name,
			" has no row in the widget table of any headless frame; rows dropped in the worst frame: ",
			session.m_MostDroppedRows
		);
	}
} // namespace

TEST_CASE("ABundledExampleAsksBeforeItReplacesUnsavedWork")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "material" };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	REQUIRE(workspace->m_Document->AddNode(0, workspace->m_GraphCenterWorld) != ui::INVALID_INDEX);
	REQUIRE(workspace->m_Document->IsModified());
	const u32 serial = workspace->m_DocumentSerial;

	REQUIRE(ClickWidget(session, "Workspace/BeginMenu/File", ImGuiMouseButton_Left));
	REQUIRE(ClickWidget(session, "Workspace/BeginMenu/Bundled Examples", ImGuiMouseButton_Left));
	REQUIRE(ClickWidget(session, "Workspace/MenuItem/##example/01_brushed_copper.mtlx", ImGuiMouseButton_Left));

	CHECK(workspace->m_PendingDiscard != editor::DiscardAction::NONE);
	CHECK(workspace->m_DocumentSerial == serial);
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::CANCEL);
	RunFrames(session, SETTLE_FRAMES);
	CHECK(workspace->m_DocumentSerial == serial);
	workspace->m_Probe = nullptr;
}

TEST_CASE("AQuitThatSavesOverAChangedFileAsksInItsOwnPopup")
{
	constexpr const char* DOCUMENT_PATH = "widget_coverage_changed_file.prismdoc";
	constexpr const char* CHANGED_TEXT = "another program's change";
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "material_empty" };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	REQUIRE(editor::SaveDocumentToPath(*workspace, DOCUMENT_PATH));
	std::ofstream(DOCUMENT_PATH, std::ios::binary | std::ios::trunc) << CHANGED_TEXT;
	REQUIRE(workspace->m_Document->AddNode(0, workspace->m_GraphCenterWorld) != ui::INVALID_INDEX);
	REQUIRE(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	RunFrames(session, SETTLE_FRAMES);
	REQUIRE(ClickWidget(session, "Workspace/Button/Save", ImGuiMouseButton_Left));
	RunFrames(session, SETTLE_FRAMES);
	CHECK(workspace->m_IsOverwriteQuestionOpen);

	// Escape answers the front question alone: the one about the unsaved changes comes back
	PressKey(session, ImGuiKey_Escape);
	RunFrames(session, SETTLE_FRAMES);
	CHECK(!workspace->m_IsOverwriteQuestionOpen);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	CHECK(!workspace->m_IsQuitRequested);

	REQUIRE(ClickWidget(session, "Workspace/Button/Save", ImGuiMouseButton_Left));
	RunFrames(session, SETTLE_FRAMES);
	REQUIRE(ClickWidget(session, "Workspace/Button/Overwrite", ImGuiMouseButton_Left));
	RunFrames(session, SETTLE_FRAMES);
	CHECK(workspace->m_IsQuitRequested);
	CHECK(!workspace->m_Document->IsModified());
	workspace->m_Probe = nullptr;

	for (const char* suffix : { "", ".bak", ".undo" })
	{
		std::filesystem::remove(std::string(DOCUMENT_PATH) + suffix);
	}
}

TEST_CASE("ADocumentThatComesWhileTheChangedFileIsAskedAboutLeavesTheEditorUsable")
{
	constexpr const char* DOCUMENT_PATH = "widget_coverage_replaced_document.prismdoc";
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "material_empty" };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	REQUIRE(editor::SaveDocumentToPath(*workspace, DOCUMENT_PATH));
	std::ofstream(DOCUMENT_PATH, std::ios::binary | std::ios::trunc) << "another program's change";
	editor::SaveOpenDocument(*workspace);
	REQUIRE(workspace->m_IsOverwriteQuestionOpen);
	RunFrames(session, SETTLE_FRAMES);
	REQUIRE(editor::LoadScene(*workspace, "material_empty"));
	RunFrames(session, SETTLE_FRAMES);
	CHECK(!workspace->m_IsOverwriteQuestionOpen);
	const u32 serial = workspace->m_DocumentSerial;

	// the menus answer the mouse again
	CHECK(ClickWidget(session, "Workspace/BeginMenu/File", ImGuiMouseButton_Left));
	CHECK(ClickWidget(session, "Workspace/MenuItem/New: Empty", ImGuiMouseButton_Left));
	CHECK(workspace->m_DocumentSerial > serial);
	workspace->m_Probe = nullptr;

	for (const char* suffix : { "", ".bak", ".undo" })
	{
		std::filesystem::remove(std::string(DOCUMENT_PATH) + suffix);
	}
}

TEST_CASE("TheNewMenuItemsOfTheFileMenuGiveADocumentThatCanBeSaved")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	// a demo scene, which cannot be saved, so that every item below has to replace it
	const editor::WorkspaceOptions options = { .m_Scene = "showcase" };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	REQUIRE(!editor::CanSaveDocument(*workspace));

	for (const char* item :
		 { "Workspace/MenuItem/New document", "Workspace/MenuItem/New: Material scene", "Workspace/MenuItem/New: Empty" })
	{
		CAPTURE(item);
		const u32 serial = workspace->m_DocumentSerial;
		REQUIRE(ClickWidget(session, "Workspace/BeginMenu/File", ImGuiMouseButton_Left));
		REQUIRE(ClickWidget(session, item, ImGuiMouseButton_Left));
		RunFrames(session, SETTLE_FRAMES);
		CHECK(workspace->m_DocumentSerial != serial);
		CHECK(editor::CanSaveDocument(*workspace));
	}

	workspace->m_Probe = nullptr;
}

TEST_CASE("DraggingARotationInTheOutlinerInspectorKeepsItAUnitQuaternion")
{
	constexpr f32 DRAG_PIXELS = 60.0f;
	constexpr f32 INTO_FIRST_BOX_PIXELS = 12.0f;
	constexpr f32 LENGTH_TOLERANCE = 0.001f;

	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "empty", .m_IsScripted = true };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	editor::OutlinerPanel& outliner = workspace->m_OutlinerPanel;
	const scene::NodeHandle node = editor::OutlinerAddNode(outliner, scene::NodeHandle{}, "Turned");
	editor::OutlinerSelect(outliner, node, false);
	RunFrames(session, SETTLE_FRAMES);

	const ui::WidgetRow* row = FindVisibleRow(session, "Inspector/Field/Rotation");
	REQUIRE(row != nullptr);
	// The first of the four boxes: the middle of the row is the gap between two of them.
	const ui::Vec2 start = { .x = row->m_Rect.min.x + INTO_FIRST_BOX_PIXELS, .y = ui::RectCenter(row->m_Rect).y };
	ImGuiIO& io = ImGui::GetIO();
	MoveMouse(session, start);
	RunFrame(session);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	RunFrame(session);
	MoveMouse(session, { .x = start.x + DRAG_PIXELS * 0.5f, .y = start.y });
	RunFrame(session);
	MoveMouse(session, { .x = start.x + DRAG_PIXELS, .y = start.y });
	RunFrame(session);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	RunFrames(session, SETTLE_FRAMES);

	scene::NodeRecord record;
	REQUIRE(scene::FindNodeRecord(outliner.m_Scene, node, record));
	const f32(&rotation)[4] = record.m_Local.m_Rotation;
	const bool isTurned = rotation[0] != 0.0f || rotation[1] != 0.0f || rotation[2] != 0.0f;
	CHECK(isTurned);
	const f32 squaredLength =
		rotation[0] * rotation[0] + rotation[1] * rotation[1] + rotation[2] * rotation[2] +
		rotation[3] * rotation[3];
	CHECK(squaredLength == doctest::Approx(1.0f).epsilon(LENGTH_TOLERANCE));
	workspace->m_Probe = nullptr;
}

TEST_CASE("AValueTypedInTheOutlinerInspectorStaysWithItsNode")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "empty", .m_IsScripted = true };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	editor::OutlinerPanel& outliner = workspace->m_OutlinerPanel;
	const scene::NodeHandle edited = editor::OutlinerAddNode(outliner, scene::NodeHandle{}, "Edited");
	const scene::NodeHandle other = editor::OutlinerAddNode(outliner, scene::NodeHandle{}, "Other");
	editor::OutlinerSelect(outliner, edited, false);
	ShowWindow(session, "Outliner");
	const auto otherRect = std::ranges::find(outliner.m_RowRects, other, &editor::OutlinerRowRect::m_Node);
	REQUIRE(otherRect != outliner.m_RowRects.end());
	const ui::Vec2 otherRow =
	{
		.x = (otherRect->m_MinX + otherRect->m_VisibilityX) * 0.5f,
		.y = (otherRect->m_MinY + otherRect->m_MaxY) * 0.5f,
	};

	TypeIntoField(session, "Inspector/Field/Position", "5");
	MoveMouse(session, otherRow);
	ClickMouse(session, ImGuiMouseButton_Left);
	REQUIRE(outliner.m_Active == other);

	scene::NodeRecord record;
	REQUIRE(scene::FindNodeRecord(outliner.m_Scene, edited, record));
	CHECK(record.m_Local.m_Position[0] == doctest::Approx(5.0f));
	REQUIRE(scene::FindNodeRecord(outliner.m_Scene, other, record));
	CHECK(record.m_Local.m_Position[0] == doctest::Approx(0.0f));
	workspace->m_Probe = nullptr;
}

TEST_CASE("AWidthTypedInTheInspectorStaysWithItsNode")
{
	constexpr f32 TYPED_WIDTH = 400.0f;
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "material", .m_IsScripted = true };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	REQUIRE(workspace->m_Document->View().m_Nodes.size() > 1);
	SelectOnly(*workspace, 0);
	ShowWindow(session, "Inspector");
	const f32 otherWidth = workspace->m_Document->View().m_Nodes[1].m_Width;

	TypeIntoField(session, "Inspector/Field/Width", "400");
	// what a press on the other card does: the canvas takes the keyboard and selects the card before the Inspector is drawn
	ImGui::ClearActiveID();
	SelectOnly(*workspace, 1);
	RunFrames(session, SETTLE_FRAMES);

	CHECK(workspace->m_Document->View().m_Nodes[0].m_Width == doctest::Approx(TYPED_WIDTH));
	CHECK(workspace->m_Document->View().m_Nodes[1].m_Width == doctest::Approx(otherWidth));
	workspace->m_Probe = nullptr;
}

TEST_CASE("TheColourButtonsShowTheDisplayColour")
{
	// linear 0.5, 0.25 and 0.125 on the screen, as the previews show them
	constexpr u32 DISPLAY_COLOR = IM_COL32(186, 136, 99, 255);
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "material", .m_IsScripted = true };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);

	const u32 node = AddNodeWithInput(*workspace, ui::SocketType::COLOR);
	REQUIRE(node != ui::INVALID_INDEX);
	const ui::GraphView view = workspace->m_Document->View();
	u32 socket = view.m_Nodes[node].m_FirstSocket + view.m_Nodes[node].m_OutputCount; // the inputs follow the outputs

	while (view.m_Sockets[socket].m_Type != ui::SocketType::COLOR)
	{
		++socket;
	}

	const std::string widgetName = std::string("Workspace/Inspector/") + view.m_Sockets[socket].m_Name;
	workspace->m_Document->SetSocketColor
	(
		socket,
		{
			.r = 0.5f,
			.g = 0.25f,
			.b = 0.125f,
			.a = 1.0f,
		}
	);

	ShowWindow(session, "Inspector");
	const ui::WidgetRow* row = FindVisibleRow(session, widgetName.c_str());
	REQUIRE(row != nullptr);
	CHECK(IsDrawnWithin(row->m_Rect, DISPLAY_COLOR));

	editor::PanelLight& light = workspace->m_ModelViewerPanel.m_Request.m_Lights[0];
	light.m_Color[0] = 0.5f;
	light.m_Color[1] = 0.25f;
	light.m_Color[2] = 0.125f;
	ShowWindow(session, "Model Viewer");
	ClickWidget(session, "ModelViewerPanel/CollapsingHeader/Lights", ImGuiMouseButton_Left);
	ClickWidget(session, "ModelViewerPanel/TreeNode/(dynamic)", ImGuiMouseButton_Left);
	row = FindVisibleRow(session, "ModelViewerPanel/ColorEdit4/Colour");
	REQUIRE(row != nullptr);
	CHECK(IsDrawnWithin(row->m_Rect, DISPLAY_COLOR));
	workspace->m_Probe = nullptr;
}

TEST_CASE("ClosingTheWindowKeepsANumberTypedWithoutEnter")
{
	constexpr f32 TYPED_WIDTH = 400.0f;
	constexpr f32 TYPED_VALUE = 7.0f;
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material" }, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	SelectOnly(*workspace, 0);
	ShowWindow(session, "Inspector");
	REQUIRE(!workspace->m_Document->IsModified());

	// a field of the Inspector: the number arrives and is unsaved work, so the editor asks
	TypeIntoField(session, "Inspector/Field/Width", "400");
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	RunFrame(session);
	CHECK(workspace->m_Document->View().m_Nodes[0].m_Width == doctest::Approx(TYPED_WIDTH));
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	CHECK(!workspace->m_IsQuitRequested);
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::CANCEL);
	RunFrames(session, POPUP_FRAMES);

	// the typed value of a card
	const u32 socket = FindValueSocket(*workspace, ui::SocketType::FLOAT);
	REQUIRE(socket != ui::INVALID_INDEX);
	workspace->m_Document->MarkSaved();
	const ui::ValueEditType typedInput = ui::ValueEditType::TEXT_INPUT;
	ui::BeginValueEdit(workspace->m_Canvas, workspace->m_Document->View(), socket, typedInput);
	RunFrames(session, POPUP_FRAMES);
	ImGui::GetIO().AddInputCharactersUTF8("7");
	RunFrame(session);
	workspace->m_IsQuitRequested = false;
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	RunFrame(session);
	CHECK(workspace->m_Document->View().m_Sockets[socket].m_Value == doctest::Approx(TYPED_VALUE));
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	CHECK(!workspace->m_IsQuitRequested);
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::CANCEL);
	RunFrames(session, POPUP_FRAMES);

	// a field in which nothing was typed holds the quit up for one frame only
	workspace->m_Document->MarkSaved();
	workspace->m_IsQuitRequested = false;
	TypeIntoField(session, "Inspector/Field/Width", "");
	editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, "");
	RunFrame(session);
	CHECK(workspace->m_IsQuitRequested);
	workspace->m_Probe = nullptr;
}

TEST_CASE("AQuitAskedForTwiceStillAsksAboutANumberTypedWithoutEnter")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material" }, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	SelectOnly(*workspace, 0);
	ShowWindow(session, "Inspector");
	TypeIntoField(session, "Inspector/Field/Width", "400");
	REQUIRE(!workspace->m_Document->IsModified());
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, "")); // as a double click on the close button
	CHECK(!workspace->m_IsQuitRequested);
	RunFrame(session);
	CHECK(workspace->m_Document->IsModified());
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	CHECK(!workspace->m_IsQuitRequested);
	workspace->m_Probe = nullptr;
}

TEST_CASE("ANumberTypedOnACardArrivesWhenAnotherTabHidesTheGraph")
{
	constexpr f32 TYPED_VALUE = 7.0f;
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material" }, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	const ImGuiWindow* const graph = ImGui::FindWindowByName("Graph");
	REQUIRE(graph != nullptr);
	ImGui::DockBuilderDockWindow("Log", graph->DockId); // as a layout file of PrismLab 1.0 may have it
	ImGui::SetWindowFocus("Graph");
	RunFrames(session, SETTLE_FRAMES);
	const u32 socket = FindValueSocket(*workspace, ui::SocketType::FLOAT);
	REQUIRE(socket != ui::INVALID_INDEX);
	workspace->m_Document->MarkSaved();
	const ui::ValueEditType typedInput = ui::ValueEditType::TEXT_INPUT;
	ui::BeginValueEdit(workspace->m_Canvas, workspace->m_Document->View(), socket, typedInput);
	RunFrames(session, POPUP_FRAMES);
	ImGui::GetIO().AddInputCharactersUTF8("7");
	RunFrame(session);
	REQUIRE(workspace->m_Canvas.m_ValueEdit.m_Type == typedInput);

	ImGui::SetWindowFocus("Log"); // Ctrl+Tab does this while the number is typed
	RunFrames(session, POPUP_FRAMES);
	REQUIRE(graph->Hidden);
	CHECK(workspace->m_Canvas.m_ValueEdit.m_Type == ui::ValueEditType::NONE);
	CHECK(workspace->m_Document->View().m_Sockets[socket].m_Value == doctest::Approx(TYPED_VALUE));

	// nothing holds the quit up any more
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	RunFrames(session, POPUP_FRAMES);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	CHECK(!editor::IsQuitUnderWay(*workspace));
	workspace->m_Probe = nullptr;
}

TEST_CASE("DeleteOverTheCanvasLeavesTheGraphAloneWhileTheOutlinerDeletes")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "material", .m_IsScripted = true };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	const ui::WidgetRow* canvasRow = FindVisibleRow(session, "CanvasDraw/InvisibleButton/##node_canvas");
	REQUIRE(canvasRow != nullptr);
	const ui::Vec2 overCanvas = ui::RectCenter(canvasRow->m_Rect);
	ImGuiIO& io = ImGui::GetIO();
	const auto tap = [&](ImGuiKey key)
	{
		io.AddKeyEvent(key, true);
		RunFrame(session);
		io.AddKeyEvent(key, false);
		RunFrames(session, SETTLE_FRAMES);
	};

	MoveMouse(session, overCanvas);
	RunFrame(session);
	tap(ImGuiKey_A); // every graph node is selected
	const size_t graphNodeCount = workspace->m_Document->View().m_Nodes.size();
	REQUIRE(graphNodeCount > 0);

	editor::OutlinerPanel& outliner = workspace->m_OutlinerPanel;
	const scene::NodeHandle node = editor::OutlinerAddNode(outliner, scene::NodeHandle{}, "Doomed");
	editor::OutlinerSelect(outliner, node, false);
	ImGui::SetWindowFocus("Outliner");
	RunFrames(session, SETTLE_FRAMES);

	MoveMouse(session, overCanvas);
	RunFrame(session);
	tap(ImGuiKey_Delete);

	CHECK(!scene::IsAlive(outliner.m_Scene, node));
	CHECK(workspace->m_Document->View().m_Nodes.size() == graphNodeCount);
	workspace->m_Probe = nullptr;
}

TEST_CASE("TheSystemConsoleMenuItemAsksForAToggleOnlyWhereThereIsAConsole")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "material" };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);

	// greyed out: no console to open
	REQUIRE(ClickWidget(session, "Workspace/BeginMenu/View", ImGuiMouseButton_Left));
	REQUIRE(ClickWidget(session, "Workspace/MenuItem/Toggle system console", ImGuiMouseButton_Left));
	CHECK(!workspace->m_IsSystemConsoleToggleRequested);
	CloseMenus(session);

	workspace->m_SystemConsole.m_IsAvailable = true;
	REQUIRE(ClickWidget(session, "Workspace/BeginMenu/View", ImGuiMouseButton_Left));
	REQUIRE(ClickWidget(session, "Workspace/MenuItem/Toggle system console", ImGuiMouseButton_Left));
	CHECK(workspace->m_IsSystemConsoleToggleRequested);
	workspace->m_Probe = nullptr;
}

TEST_CASE("EveryEditorFeaturesControlHasARegisteredTarget")
{
	const std::vector<ListedControl> controls = ReadInventory();
	REQUIRE(controls.size() > MINIMUM_CONTROL_COUNT);

	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "empty", .m_IsScripted = true };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;

	for (const ListedControl& control : controls)
	{
		if (control.m_IsWindow)
		{
			session.m_WatchedWindows.push_back(control.m_Label);
		}
	}

	RunFrames(session, SETTLE_FRAMES);
	ExploreOutliner(session);
	ExploreGraphContextMenu(session);
	ExploreValueEdit(session, ui::SocketType::FLOAT, ui::ValueEditType::TEXT_INPUT);
	ExploreValueEdit(session, ui::SocketType::COLOR, ui::ValueEditType::COLOR_PICKER);
	ExploreInspectorFields(session);
	ExploreBottomTabs(session);
	ExploreMenuBar(session);
	ExploreFlagWindows(session);
	ExploreTour(session);
	ExploreModals(session);

	for (const ListedControl& control : controls)
	{
		CheckListedControl(session, control);
	}

	workspace->m_Probe = nullptr;
}

// Enter that chooses a menu item must not also answer the popup the item opens: Dear ImGui reports the key press for the
// whole frame, and the popups are drawn after the menu bar of the same frame.
TEST_CASE("EnterOnAMenuItemOpensItsPopupAndRunsNothingInIt")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "empty", .m_IsScripted = true };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	workspace->m_Document->AddNode(0, workspace->m_GraphCenterWorld); // "Edit: Undo", the first command, can run
	RunFrames(session, SETTLE_FRAMES);
	const u32 stateBefore = workspace->m_Document->History()->m_Current;
	const std::size_t nodeCountBefore = workspace->m_Document->View().m_Nodes.size();
	REQUIRE(workspace->m_Document->CanUndo());

	const auto hoverMenuItem = [&session](const char* menu, const char* item)
	{
		REQUIRE(ClickWidget(session, menu, ImGuiMouseButton_Left));
		const ui::WidgetRow* row = FindVisibleRow(session, item);
		REQUIRE(row != nullptr);
		// Pointing at the item starts the keyboard there; Enter answers only once an arrow key has shown the keyboard cursor.
		MoveMouse(session, ui::RectCenter(row->m_Rect));
		PressKey(session, ImGuiKey_DownArrow);
		PressKey(session, ImGuiKey_UpArrow);
	};

	SUBCASE("the command palette")
	{
		constexpr i32 ROW_OF_THE_LAST_USE = 3;
		workspace->m_PaletteIndex = ROW_OF_THE_LAST_USE;
		hoverMenuItem("Workspace/BeginMenu/Help", "Workspace/MenuItem/Command palette...");
		PressKey(session, ImGuiKey_Enter);
		CHECK(workspace->m_IsPaletteOpen);
		CHECK(workspace->m_PaletteIndex == 0); // an empty query starts on the first command
		CHECK(workspace->m_Document->History()->m_Current == stateBefore);

		// a second Enter runs the first command
		RunFrames(session, SETTLE_FRAMES);
		PressKey(session, ImGuiKey_Enter);
		CHECK_FALSE(workspace->m_IsPaletteOpen);
		CHECK(workspace->m_Document->History()->m_Current != stateBefore);
	}

	SUBCASE("the node search")
	{
		hoverMenuItem("Workspace/BeginMenu/Node", "Workspace/MenuItem/Add node...");
		PressKey(session, ImGuiKey_Enter);
		CHECK(workspace->m_IsSearchOpen);
		CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCountBefore);

		// a second Enter adds the first node type
		RunFrames(session, SETTLE_FRAMES);
		PressKey(session, ImGuiKey_Enter);
		CHECK_FALSE(workspace->m_IsSearchOpen);
		CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCountBefore + 1);
	}

	workspace->m_Probe = nullptr;
}

// A document that replaces another one of the same size can get its memory back at the same address with the same revision. The
// canvas then took the old document's layout for current: the cards kept their old places and none could be selected.
TEST_CASE("ADocumentThatReplacesAnotherOfItsSizeIsLaidOutAnew")
{
	constexpr u32 REPLACEMENT_COUNT = 64; // the heap returns the same address now and then, not every time
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions options = { .m_Scene = "showcase", .m_IsScripted = true };
	const app::EngineContext engine = { .m_Registry = &Registry() };
	editor::InitializeWorkspace(*workspace, options, engine);

	Session session;
	session.m_Workspace = workspace.get();
	workspace->m_Probe = &session.m_Probe;
	RunFrames(session, SETTLE_FRAMES);
	const u32 nodeCount = static_cast<u32>(workspace->m_Document->View().m_Nodes.size());
	REQUIRE(nodeCount > 0);
	REQUIRE(workspace->m_Canvas.m_IsNodeSelected.Size() == nodeCount);
	u32 staleCount = 0;

	for (u32 i = 0; i < REPLACEMENT_COUNT; ++i)
	{
		REQUIRE(editor::LoadScene(*workspace, "showcase"));
		RunFrame(session);
		staleCount += workspace->m_Canvas.m_IsNodeSelected.Size() == nodeCount ? 0 : 1;
	}

	CHECK(staleCount == 0);
	workspace->m_Probe = nullptr;
}

// --zoom takes any positive number; far outside the canvas's own range the text size reached infinity and the editor stopped.
TEST_CASE("AZoomOptionOutsideTheCanvasRangeIsLimitedToIt")
{
	const f32 requests[] = { 50.0f, 0.001f };

	for (const f32 request : requests)
	{
		const HeadlessUI headless;
		const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		const editor::WorkspaceOptions options =
		{
			.m_Scene = "material",
			.m_HasZoom = true,
			.m_Zoom = request,
			.m_IsScripted = true,
		};

		const app::EngineContext engine = { .m_Registry = &Registry() };
		editor::InitializeWorkspace(*workspace, options, engine);

		Session session;
		session.m_Workspace = workspace.get();
		workspace->m_Probe = &session.m_Probe;
		RunFrames(session, SETTLE_FRAMES);
		CAPTURE(request);
		CHECK(workspace->m_Canvas.m_View.m_Zoom == (request > ui::MAX_ZOOM ? ui::MAX_ZOOM : ui::MIN_ZOOM));
		workspace->m_Probe = nullptr;
	}
}
