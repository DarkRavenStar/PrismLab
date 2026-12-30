// Source/Editor/TourOverlay.cpp
// The guided tour on screen: its start question, its window, the highlight, and the start of a tour.

#include <algorithm>
#include <cmath>
#include <vector>

#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/DocumentSave.h"
#include "Editor/Workspace.h"
#include "Editor/WorkspaceParts.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "Undo/UndoHistory.h"

namespace
{
	// The id of the undo-tree state the document is in; 0 for a document without history.
	u32 CurrentHistoryState(const editor::IDocument& document)
	{
		const undo::UndoHistory* history = document.History();

		return history != nullptr ? history->m_Steps[history->m_Current].m_Id : 0;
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

		if (isInView && canvas.m_View.m_Zoom >= editor::INITIAL_MIN_ZOOM)
		{
			return;
		}

		ui::FitView(canvas, view, false);

		if (canvas.m_View.m_Zoom < editor::INITIAL_MIN_ZOOM)
		{
			canvas.m_View.m_Zoom = editor::INITIAL_MIN_ZOOM;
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
		const bool isStartupFrame = workspace.m_FrameIndex == editor::STARTUP_OPTIONS_FRAME;
		const bool isPanelGiven = isStartupFrame && workspace.m_Options.m_OpenPanel[0] != '\0';

		if (panel != nullptr && panel->m_IsFocused && !isPanelGiven)
		{
			editor::BringWindowToFront(panel->m_WindowName);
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

	// The top-right corner of the Tour window: inside the graph canvas when it is wide enough, so the window covers only the
	// drawing and never part of a text panel (whose cut-off lines would show at the window's edges); else the top right of the
	// main viewport.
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

		ImGui::PushFont(fonts.m_Bold, editor::HEADING_FONT_SIZE);
		ImGui::TextUnformatted(step == nullptr ? tourFile.m_Name.c_str() : step->m_Title.c_str());

		ImGui::PopFont();
		ImGui::TextWrapped("%s", step == nullptr ? tourFile.m_Description.c_str() : step->m_Text.c_str());

		if (!run.m_Error.empty())
		{
			ImGui::TextColored
			(
				editor::ToImVec4(ui::ThemeColor(ui::ColorRole::STATUS_ERROR)),
				"This step could not run: %s",
				run.m_Error.c_str()
			);
		}
	}

	static void DrawTourNavigation
	(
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
				editor::ToImVec4(ui::ThemeColor(ui::ColorRole::STATUS_WARNING)),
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

			// The label switches: Tests/WidgetNames.txt lists the button as "Start", and the label it shows now is recorded
			// too.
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
				ImVec4 color = editor::ToImVec4(ui::ThemeColor(ui::ColorRole::ACCENT));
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
} // namespace

namespace editor
{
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

	void DrawTourOverlay(editor::Workspace& workspace)
	{
		editor::TourRun& run = workspace.m_Tour;

		DrawTourStartQuestion(workspace);

		FinishTourAfterSave(workspace);

		if (run.m_Status != editor::TourStatus::RUNNING &&
			run.m_Status != editor::TourStatus::FINISHED &&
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

		// The label switches: Tests/WidgetNames.txt lists the button as "Close", and the label it shows now is recorded too.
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
} // namespace editor
