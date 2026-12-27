// Source/Editor/Workspace.cpp
// PrismLab editor workspace: dock layout, commands, log, start-up options, requests of the document and the frame that draws
// every panel and popup. The larger panels and popups have files of their own (WorkspaceParts.h).

#include "Editor/Workspace.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "imgui.h"

#include "imgui_internal.h"

#include "App/Version.h"
#include "Core/MemoryContext.h"
#include "Editor/DocumentRecovery.h"
#include "Editor/DocumentSave.h"
#include "Editor/FileHandling.h"
#include "Editor/HistoryPanel.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MaterialXFile.h"
#include "Editor/NavigationSelection.h"
#include "Editor/NodeClipboard.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/UIScale.h"
#include "Editor/WorkspaceParts.h"
#include "Profile/Profile.h"
#include "Render/ModelAsset.h"
#include "UI/FingerScroll.h"
#include "UI/Inspector.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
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

	// The time a frame of a scripted run stands for in the stress scene.
	constexpr f32 SCRIPTED_FRAME_SECONDS = 1.0f / 60.0f;

	// One step of View: UI Scale Increase / Decrease, in scale units (1 = 100 %).
	constexpr f32 UI_SCALE_COMMAND_STEP = 0.25f;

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

	// The commands of Edit > Preferences, the View settings and the bundled tours after the first.
	void RunSettingsCommand(editor::Workspace& workspace, editor::Command command)
	{
		switch (command)
		{
			case editor::Command::PREFERENCES:
				workspace.m_IsPreferencesOpen = true;
				editor::BringWindowToFront("Preferences");
				break;
			case editor::Command::TOGGLE_IDLE_POWER_SAVE:
				workspace.m_IsIdlePowerSaveEnabled = !workspace.m_IsIdlePowerSaveEnabled;
				break;
			case editor::Command::TOGGLE_PERFORMANCE_HUD:
				workspace.m_PerformancePanel.m_IsHUDVisible = !workspace.m_PerformancePanel.m_IsHUDVisible;
				break;
			case editor::Command::SHOW_PERFORMANCE: editor::BringWindowToFront("Performance"); break;
			case editor::Command::UI_SCALE_INCREASE: StepUIScale(workspace, UI_SCALE_COMMAND_STEP); break;
			case editor::Command::UI_SCALE_DECREASE: StepUIScale(workspace, -UI_SCALE_COMMAND_STEP); break;
			case editor::Command::UI_SCALE_RESET: ChooseUIScale(workspace, editor::NO_UI_SCALE); break;
			case editor::Command::START_TOUR_2:
			case editor::Command::START_TOUR_3:
			case editor::Command::START_TOUR_4:
			case editor::Command::START_TOUR_5:
			case editor::Command::START_TOUR_6:
			case editor::Command::START_TOUR_7:
			case editor::Command::START_TOUR_8:
			case editor::Command::START_TOUR_9:
			case editor::Command::START_TOUR_10:
			{
				const u32 tour = static_cast<u32>(command) - static_cast<u32>(editor::Command::START_TOUR_2) + 1;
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
	bool IsGraphEdit(editor::Command command)
	{
		const bool isRemoving = command == editor::Command::DELETE_SELECTION ||
			command == editor::Command::DELETE_AND_RECONNECT || command == editor::Command::CUT;

		const bool isAdding =
			command == editor::Command::ADD_NODE || command == editor::Command::PASTE || command == editor::Command::DUPLICATE;

		return isRemoving || isAdding || command == editor::Command::BYPASS || command == editor::Command::FRAME_SELECTION;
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
	// Panels

	const std::vector<editor::ShortcutRow>& CachedKeyboardShortcutRows()
	{
		// The COMMANDS table and the gestures never change at run time: built and sorted once, on first use.
		static const std::vector<editor::ShortcutRow> rows = editor::KeyboardShortcutRows();

		return rows;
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

	constexpr f32 PREFERENCES_WIDTH = 420.0f; // pixels at UI scale 1
	constexpr f32 PREFERENCES_SLIDER_WIDTH = 220.0f;
	constexpr i32 AUTOSAVE_STEP_SECONDS = 10;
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

		editor::KeepWindowInWorkArea();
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

	// `command` is one of the two save commands.
	void RunSaveShortcut(editor::Workspace& workspace, editor::Command command)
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
			RunSaveShortcut(workspace, editor::Command::SAVE_DOCUMENT_AS);

			return;
		}

		switch (editor::ChooseFileShortcut(keys))
		{
			case editor::FileShortcut::NEW_DOCUMENT: RunCommand(workspace, editor::Command::NEW_DOCUMENT); break;
			case editor::FileShortcut::OPEN_DOCUMENT:
				if (IsCommandEnabled(workspace, editor::Command::OPEN_DOCUMENT))
				{
					RunCommand(workspace, editor::Command::OPEN_DOCUMENT);
				}

				break;
			case editor::FileShortcut::SAVE_DOCUMENT: RunSaveShortcut(workspace, editor::Command::SAVE_DOCUMENT); break;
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
			RunCommand(workspace, editor::Command::SHOW_SHORTCUTS);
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
			RunCommand(workspace, io.KeyShift ? editor::Command::LATER : editor::Command::EARLIER);
		}
		else if (!isHistoryKeyConsumed && io.KeyCtrl && isZPressed)
		{
			RunCommand(workspace, io.KeyShift ? editor::Command::REDO : editor::Command::UNDO);
		}

		if (!isHistoryKeyConsumed && io.KeyCtrl && isYPressed)
		{
			RunCommand(workspace, editor::Command::REDO);
		}

		if (io.KeyCtrl && isPPressed)
		{
			OpenCommandPalette(workspace);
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

	constexpr u32 STARTUP_FILE_FRAME_COUNT = 2; // an --import is applied in the second frame
	constexpr u64 STARTUP_FILE_FRAME = 1; // the index of that frame; a --document is opened in it too
	// The options come after the panels of their frame: the next frame draws the view, a tab brought to the front takes it
	// and the popups open, and a popup takes one more to get its size.
	constexpr u32 STARTUP_VIEW_FRAME_COUNT = static_cast<u32>(editor::STARTUP_OPTIONS_FRAME) + 3;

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
				return editor::STARTUP_OPTIONS_FRAME + 1;
			}
		}

		return editor::STARTUP_OPTIONS_FRAME;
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
			case editor::HistoryAction::UNDO: RunCommand(workspace, editor::Command::UNDO); break;
			case editor::HistoryAction::REDO: RunCommand(workspace, editor::Command::REDO); break;
			case editor::HistoryAction::EARLIER: RunCommand(workspace, editor::Command::EARLIER); break;
			case editor::HistoryAction::LATER: RunCommand(workspace, editor::Command::LATER); break;
			case editor::HistoryAction::NONE: break;
		}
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

namespace editor
{
	void SelectOnly(editor::Workspace& workspace, u32 node)
	{
		ui::ClearSelection(workspace.m_Canvas);
		workspace.m_Canvas.m_IsNodeSelected.Resize(static_cast<u32>(workspace.m_Document->View().m_Nodes.size()));

		workspace.m_Canvas.m_IsNodeSelected.Set(node);
	}

	// Shows a window that may be collapsed, or behind others or another tab; one that is not drawn yet comes up in front.
	void BringWindowToFront(const char* name)
	{
		ImGui::SetWindowCollapsed(name, false);
		ImGui::SetWindowFocus(name);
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
