// Source/Editor/WorkspaceMenus.cpp
// The menu bar with every menu, the compile chip at its right end, and the status bar.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"

namespace
{
	constexpr f32 STATUS_BAR_HEIGHT = 28.0f;
	constexpr f32 STATUS_BAR_PADDING_X = 14.0f; // also kept right of the text at the bar's right edge
	// Pixel sizes of the drawn decorations at UI scale 1; every use goes through ui::Scaled, like the fonts.
	constexpr f32 STATUS_CHIP_PADDING = 28.0f; // width added to the compile chip text (dot and gap)
	constexpr f32 STATUS_CHIP_MARGIN = 12.0f; // chip distance from the right window edge
	constexpr f32 STATUS_CHIP_DOT_X = 6.0f;
	constexpr f32 STATUS_CHIP_DOT_RADIUS = 3.5f;
	constexpr f32 STATUS_CHIP_TEXT_INDENT = 18.0f;
	constexpr f32 READY_DOT_X = 4.0f;
	constexpr f32 READY_DOT_RADIUS = 4.0f;
	constexpr f32 READY_TEXT_INDENT = 16.0f;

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
				.min = editor::FromImVec2(ImGui::GetItemRectMin()),
				.max = editor::FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		ui::ItemTooltip("Show or hide these explanations everywhere in the editor. Turn them on again here.");

		menuItem("History (undo tree)", editor::Command::SHOW_HISTORY, "");

		menuItem("Performance", editor::Command::SHOW_PERFORMANCE, "");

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
			.min = editor::FromImVec2(ImGui::GetItemRectMin()),
			.max = editor::FromImVec2(ImGui::GetItemRectMax()),
		};
	}

	// File > Open recent: one item per file, newest first.
	void DrawRecentFilesMenu(editor::Workspace& workspace)
	{
		const bool hasRecentFiles = !workspace.m_RecentFiles.empty();
		bool isEnabled = false;

		if (hasRecentFiles)
		{
			isEnabled = IsCommandEnabled(workspace, editor::Command::OPEN_DOCUMENT);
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
		menuItem("Cut", editor::Command::CUT, "Ctrl+X");
		menuItem("Copy", editor::Command::COPY, "Ctrl+C");
		menuItem("Paste", editor::Command::PASTE, "Ctrl+V");
		menuItem("Duplicate", editor::Command::DUPLICATE, "Shift+D");
		ImGui::Separator();
		menuItem("Select all", editor::Command::SELECT_ALL, "A");
		menuItem("Delete", editor::Command::DELETE_SELECTION, "X");
		menuItem("Delete and reconnect", editor::Command::DELETE_AND_RECONNECT, "Ctrl+Delete");
		ImGui::Separator();
		menuItem("Preferences...", editor::Command::PREFERENCES, "");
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
			menuItem("New document", editor::Command::NEW_DOCUMENT, "Ctrl+N");
			menuItem("New: Material scene", editor::Command::SCENE_MATERIAL, "");
			menuItem("New: Stress scene (200 nodes)", editor::Command::SCENE_STRESS, "");
			menuItem("New: Showcase scene", editor::Command::SCENE_SHOWCASE, "");
			menuItem("New: Empty", editor::Command::SCENE_EMPTY, "");
			ImGui::Separator();
			menuItem("Open document...", editor::Command::OPEN_DOCUMENT, "Ctrl+O");
			DrawRecentFilesMenu(workspace);
			menuItem("Save document", editor::Command::SAVE_DOCUMENT, "Ctrl+S");
			menuItem("Save document as...", editor::Command::SAVE_DOCUMENT_AS, "Ctrl+Shift+S");
			DrawAutosaveMenu(workspace);
			ImGui::Separator();
			menuItem("Import MaterialX...", editor::Command::IMPORT_MATERIALX, "");
			DrawBundledExamplesMenu(workspace);
			menuItem("Export MaterialX...", editor::Command::EXPORT_MATERIALX, "");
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
				.min = editor::FromImVec2(ImGui::GetItemRectMin()),
				.max = editor::FromImVec2(ImGui::GetItemRectMax()),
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
				RunPickedCommand(workspace, editor::Command::UNDO);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Undo");
			NoteProbedMenuItem(workspace, "UNDO");

			ui::ItemTooltip(CommandTooltip(editor::Command::UNDO));
			std::snprintf
			(
				label,
				sizeof(label),
				workspace.m_Document->CanRedo() ? "Redo %s" : "Redo",
				workspace.m_Document->RedoLabel()
			);

			if (ImGui::MenuItem(label, "Ctrl+Shift+Z", false, workspace.m_Document->CanRedo()))
			{
				RunPickedCommand(workspace, editor::Command::REDO);
			}

			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Redo");
			NoteProbedMenuItem(workspace, "REDO");

			ui::ItemTooltip(CommandTooltip(editor::Command::REDO));
			menuItem("Earlier state", editor::Command::EARLIER, "Ctrl+Alt+Z");
			menuItem("Later state", editor::Command::LATER, "Ctrl+Alt+Shift+Z");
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
				.min = editor::FromImVec2(ImGui::GetItemRectMin()),
				.max = editor::FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		if (isViewMenuOpen)
		{
			menuItem("Fit all", editor::Command::FIT_ALL, "Home");
			menuItem("Fit selection", editor::Command::FIT_SELECTION, ".");
			ImGui::Separator();
			ImGui::MenuItem("Minimap", nullptr, &workspace.m_CanvasOptions.m_ShowMinimap);
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Minimap");

			if (workspace.m_Probe != nullptr)
			{
				workspace.m_Probe->m_ViewMinimapRect =
				{
					.min = editor::FromImVec2(ImGui::GetItemRectMin()),
					.max = editor::FromImVec2(ImGui::GetItemRectMax()),
				};
			}

			ui::ItemTooltip(CommandTooltip(editor::Command::TOGGLE_MINIMAP));
			ImGui::MenuItem("Grid", nullptr, &workspace.m_CanvasOptions.m_ShowGrid);
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Grid");

			if (workspace.m_Probe != nullptr)
			{
				workspace.m_Probe->m_ViewGridRect =
				{
					.min = editor::FromImVec2(ImGui::GetItemRectMin()),
					.max = editor::FromImVec2(ImGui::GetItemRectMax()),
				};
			}

			ui::ItemTooltip(CommandTooltip(editor::Command::TOGGLE_GRID));
			ImGui::MenuItem("Zoom controls and status", nullptr, &workspace.m_CanvasOptions.m_ShowOverlays);
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/MenuItem/Zoom controls and status");

			if (workspace.m_Probe != nullptr)
			{
				workspace.m_Probe->m_ViewOverlaysRect =
				{
					.min = editor::FromImVec2(ImGui::GetItemRectMin()),
					.max = editor::FromImVec2(ImGui::GetItemRectMax()),
				};
			}

			ui::ItemTooltip("Show or hide the zoom buttons and the status text on the canvas.");
			DrawViewMenuPanelItems(workspace, menuItem);
			DrawSystemConsoleMenuItem(workspace);

			ImGui::Separator();
			menuItem("Reset panel layout", editor::Command::RESET_LAYOUT, "");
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
				.min = editor::FromImVec2(ImGui::GetItemRectMin()),
				.max = editor::FromImVec2(ImGui::GetItemRectMax()),
			};
		}

		if (isNodeMenuOpen)
		{
			menuItem("Add node...", editor::Command::ADD_NODE, "Shift+A");
			menuItem("Bypass", editor::Command::BYPASS, "M");
			menuItem("Frame selection", editor::Command::FRAME_SELECTION, "Ctrl+J");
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
			menuItem("Keyboard shortcuts", editor::Command::SHOW_SHORTCUTS, "F1");

			const bool isToursMenuOpen = ImGui::BeginMenu("Tours");
			ui::RecordWidget(&workspace.m_Widgets, "Workspace/BeginMenu/Tours");

			if (isToursMenuOpen)
			{
				menuItem(editor::BUNDLED_TOURS[0].m_MenuName, editor::Command::START_TOUR, "");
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
		editor::DrawDot(ImGui::GetWindowDrawList(), chipDotCenter, ui::Scaled(STATUS_CHIP_DOT_RADIUS), chipColor);
	}
} // namespace

namespace editor
{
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

	std::string BundledExamplePath(const Workspace& workspace, const char* fileName)
	{
		return std::string(workspace.m_Options.m_ExampleFolder) + fileName;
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
} // namespace editor
