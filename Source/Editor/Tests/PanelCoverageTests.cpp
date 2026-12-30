// Source/Editor/Tests/PanelCoverageTests.cpp
// Headless tests of what the dock panels do when their widgets are used, drawn without a renderer backend.
//
// Covered:
//   - The History panel (Undo, Redo, Earlier, Later, a click on a row).
//   - The compile chip and the Log of the workspace.
//   - The Outliner (row context menu, drop on the empty area).
//   - The Model Viewer controls (what they write into the renderer request).
//
// Also covered:
//   - The Frame Graph panel (summary, diagnostics, buffers and barriers) and the Renderer Stress controls.
//
// How a widget is reached:
//   - The mouse is moved over a grid of points and the widget under it is read from ImGui (the hovered id).
//   - So a test needs no layout numbers.
//   - The text that a frame draws is read from ImGui's own text log.

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Core/Math.h"
#include "Editor/Document.h"
#include "Editor/DocumentSave.h"
#include "Editor/FrameGraphPanel.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/ModelViewerPanel.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/OutlinerPanel.h"
#include "Editor/PerformancePanel.h"
#include "Editor/StressGPU.h"
#include "Editor/StressPanel.h"
#include "Editor/UIScale.h"
#include "Editor/Workspace.h"
#include "Jobs/JobSystem.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"
#include "Scene/Scene.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/WidgetTable.h"
#include "Undo/UndoHistory.h"

namespace ed = editor;

namespace
{
	constexpr f32 DISPLAY_WIDTH = 1600.0f;
	constexpr f32 DISPLAY_HEIGHT = 1500.0f;
	// longer than the double-click time: two clicks stay two clicks, and a tooltip is shown at once
	constexpr f32 SECONDS_PER_FRAME = 1.0f;
	constexpr f32 EDITOR_FRAMES_PER_SECOND = 60.0f;
	// the dock layout settles over the first frames of the workspace
	constexpr u32 SETTLE_FRAMES = 10;
	constexpr u32 FIRST_FRAMES = 3; // a new window sizes itself before it draws
	constexpr f32 PANEL_WINDOW_WIDTH = 600.0f;
	constexpr f32 PANEL_WINDOW_HEIGHT = 600.0f;
	constexpr f32 SCAN_STEP_Y = 4.0f; // pixels between two scanned points, smaller than any widget
	// the first scanned point is inside the left edge of a widget that starts at the edge
	constexpr f32 SCAN_INSET = 12.0f;
	constexpr f32 MENU_ITEM_SCAN_STEP = 3.0f;
	constexpr f32 LOG_SCAN_STEP_X = 40.0f; // narrower than the hint of a log entry with more lines
	constexpr f32 DRAG_STEPS = 6.0f; // moves of a drag between its press and its release
	constexpr f32 ROW_CLICK_FRACTION = 0.6f; // right of the graph column of a history row
	constexpr u32 HISTORY_NODE_COUNT = 3;

	const reflect::Registry& Registry()
	{
		static reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			ed::RegisterEditorReflection(created);
			material::RegisterNodeRecords(created);
			std::string errors;
			REQUIRE_MESSAGE(reflect::FinalizeRegistry(created, &errors), errors);

			return created;
		}();

		return registry;
	}

	// An ImGui context without a window or a renderer backend. Declare it before the panel or workspace,
	// so that it outlives it.
	struct HeadlessUI
	{
		HeadlessUI()
		{
			m_Context = ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
			io.DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT);
			io.DeltaTime = SECONDS_PER_FRAME;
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

	// ---- finding and using widgets --------------------------------------------------------------------------------------

	// The widgets found by a scan: the ImGui id of each, with a point of the screen that is on it.
	using ItemMap = std::unordered_map<ImGuiID, ImVec2>;

	// Moves the mouse over the points of a grid, one frame each, and notes which widget is under it.
	template <typename Frame>
	ItemMap ScanItems(Frame& frame, ImVec2 low, ImVec2 high, f32 stepX, f32 stepY)
	{
		ItemMap items;
		ImGuiIO& io = ImGui::GetIO();

		for (f32 y = low.y; y < high.y; y += stepY)
		{
			for (f32 x = low.x; x < high.x; x += stepX)
			{
				io.AddMousePosEvent(x, y);
				frame();
				const ImGuiID hovered = ImGui::GetCurrentContext()->HoveredId;

				if (hovered != 0)
				{
					items.try_emplace(hovered, ImVec2(x, y));
				}
			}
		}

		return items;
	}

	// The scan of the whole rectangle of a window (the whole window when `stepX` is its width).
	template <typename Frame>
	ItemMap ScanWindow(Frame& frame, const ImGuiWindow& window, f32 stepX)
	{
		return ScanItems
		(
			frame,
			ImVec2(window.Pos.x + SCAN_INSET, window.Pos.y + SCAN_STEP_Y * 0.5f),
			ImVec2(window.Pos.x + window.Size.x, window.Pos.y + window.Size.y),
			stepX,
			SCAN_STEP_Y
		);
	}

	// One click, one input event per frame, and the frames that show what it did.
	template <typename Frame>
	void ClickAt(Frame& frame, ImVec2 position, ImGuiMouseButton button = ImGuiMouseButton_Left)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.AddMousePosEvent(position.x, position.y);
		frame();
		io.AddMouseButtonEvent(button, true);
		frame();
		io.AddMouseButtonEvent(button, false);
		frame();
		frame();
	}

	// A left drag from `from` to `to` in DRAG_STEPS moves.
	template <typename Frame>
	void DragFromTo(Frame& frame, ImVec2 from, ImVec2 to)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.AddMousePosEvent(from.x, from.y);
		frame();
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		frame();

		for (f32 step = 1.0f; step <= DRAG_STEPS; step += 1.0f)
		{
			const f32 along = step / DRAG_STEPS;
			io.AddMousePosEvent(from.x + (to.x - from.x) * along, from.y + (to.y - from.y) * along);
			frame();
		}

		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		frame();
		frame();
	}

	// Ctrl+click turns a slider or a drag field into a text field: type `text` and press Enter.
	template <typename Frame>
	void TypeIntoField(Frame& frame, ImVec2 position, const char* text)
	{
		ImGuiIO& io = ImGui::GetIO();
		io.AddKeyEvent(ImGuiMod_Ctrl, true);
		frame();
		ClickAt(frame, position);
		io.AddKeyEvent(ImGuiMod_Ctrl, false);
		frame();
		io.AddInputCharactersUTF8(text);
		frame();
		io.AddKeyEvent(ImGuiKey_Enter, true);
		frame();
		io.AddKeyEvent(ImGuiKey_Enter, false);
		frame();
		frame();
	}

	ImGuiWindow* FindWindowByPrefix(const char* prefix)
	{
		const ImGuiContext& context = *ImGui::GetCurrentContext();
		const size_t length = std::strlen(prefix);

		for (ImGuiWindow* window : context.Windows)
		{
			if (std::strncmp(window->Name, prefix, length) == 0)
			{
				return window;
			}
		}

		return nullptr;
	}

	// Gives a point on the widget `id`; false when the scan did not find the widget.
	bool FindItem(const ItemMap& items, ImGuiID id, ImVec2& position)
	{
		const auto found = items.find(id);

		if (found == items.end())
		{
			return false;
		}

		position = found->second;

		return true;
	}

	// Clicks the widget `id` of a scan; the check fails when the scan did not see it.
	template <typename Frame>
	void ClickItem(Frame& frame, const ItemMap& items, ImGuiID id, const char* what)
	{
		ImVec2 position;
		INFO(what);
		REQUIRE(FindItem(items, id, position));
		ImGui::GetIO().AddMousePosEvent(position.x, position.y);
		frame();
		REQUIRE(ImGui::GetCurrentContext()->HoveredId == id);
		ClickAt(frame, position);
	}

	// Moves the mouse to `position`, draws a frame and tells whether the widget under it is a disabled one.
	template <typename Frame>
	bool IsHoveringDisabledItem(Frame& frame, ImVec2 position)
	{
		ImGui::GetIO().AddMousePosEvent(position.x, position.y);
		frame();

		return ImGui::GetCurrentContext()->HoveredIdIsDisabled;
	}

	// The text the frame draws, from ImGui's own text log (every item is logged, also the clipped ones).
	template <typename Frame>
	std::string DrawAndReadText(Frame& frame)
	{
		ImGuiContext& context = *ImGui::GetCurrentContext();
		ImGui::NewFrame();
		ImGui::LogToBuffer(0);
		frame();
		// LogFinish clears the buffer: read it first
		const std::string text = context.LogBuffer.c_str();
		ImGui::LogFinish();
		ImGui::Render();

		return text;
	}

	bool Contains(const std::string& text, const char* part)
	{
		return text.find(part) != std::string::npos;
	}

	// ---- the workspace -------------------------------------------------------------------------------------------------

	void DrawEditorFrame(ed::Workspace& workspace)
	{
		ImGui::NewFrame();
		ed::DrawWorkspace(workspace, EDITOR_FRAMES_PER_SECOND);
		ImGui::Render();
	}

	void StartWorkspace(ed::Workspace& workspace, const char* scene)
	{
		ed::InitializeWorkspace(workspace, { .m_Scene = scene, .m_IsScripted = true }, { .m_Registry = &Registry() });

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			DrawEditorFrame(workspace);
		}
	}

	u32 CountLogLinesStartingWith(const ed::Workspace& workspace, const char* prefix)
	{
		u32 count = 0;

		for (const ed::LogLine& line : workspace.m_Log)
		{
			count += line.m_Text.rfind(prefix, 0) == 0 ? 1 : 0;
		}

		return count;
	}

	bool HasLogLine(const ed::Workspace& workspace, const char* part)
	{
		for (const ed::LogLine& line : workspace.m_Log)
		{
			if (Contains(line.m_Text, part))
			{
				return true;
			}
		}

		return false;
	}

	// The text of a frame of the editor with the window `windowName` in front (a tab of the bottom dock is drawn only then).
	std::string ReadEditorText(ed::Workspace& workspace, const char* windowName)
	{
		ImGui::SetWindowFocus(windowName);
		auto frame = [&]
		{
			ed::DrawWorkspace(workspace, EDITOR_FRAMES_PER_SECOND);
		};

		DrawEditorFrame(workspace);

		return DrawAndReadText(frame);
	}
} // namespace

// ---- the History panel -------------------------------------------------------------------------------------------

TEST_CASE("HistoryPanelButtonsAndRowsMoveTheDocument")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::IDocument& document = *workspace->m_Document;

	for (u32 node = 0; node < HISTORY_NODE_COUNT; ++node)
	{
		document.AddNode(0, { .x = 100.0f * static_cast<f32>(node), .y = 0.0f });
	}

	// steps 0 (the start) to 3; the state is step 2 with step 3 left to redo
	REQUIRE(document.Undo());
	const undo::UndoHistory& history = *document.History();
	REQUIRE(history.m_Steps.size() == HISTORY_NODE_COUNT + 1);
	REQUIRE(history.m_Current == HISTORY_NODE_COUNT - 1);

	auto frame = [&]
	{
		DrawEditorFrame(*workspace);
	};

	ImGui::SetWindowFocus("History");

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* window = ImGui::FindWindowByName("History");
	REQUIRE(window != nullptr);
	// the four buttons are on the first line of the window
	const ItemMap buttons = ScanItems
	(
		frame,
		ImVec2(window->Pos.x + 4.0f, window->Pos.y + 4.0f),
		ImVec2(window->Pos.x + 320.0f, window->Pos.y + 70.0f),
		6.0f,
		SCAN_STEP_Y
	);

	ClickItem(frame, buttons, window->GetID("Undo"), "Undo button");
	CHECK(history.m_Current == 1);
	CHECK(document.View().m_Nodes.size() == 1);
	ClickItem(frame, buttons, window->GetID("Redo"), "Redo button");
	CHECK(history.m_Current == 2);
	CHECK(document.View().m_Nodes.size() == 2);
	ClickItem(frame, buttons, window->GetID("Earlier"), "Earlier button");
	CHECK(history.m_Current == 1);
	ClickItem(frame, buttons, window->GetID("Later"), "Later button");
	CHECK(history.m_Current == 2);

	// a click on a row goes to that state: the newest row is the first one
	ImGuiWindow* rows = FindWindowByPrefix("History/##history_rows");
	REQUIRE(rows != nullptr);
	const f32 rowHeight = ImGui::GetTextLineHeightWithSpacing();
	const f32 rowX = rows->Pos.x + rows->Size.x * ROW_CLICK_FRACTION;
	const u32 rowCount = static_cast<u32>(history.m_Steps.size());
	const auto rowOfStep = [&](u32 step)
	{
		return ImVec2(rowX, rows->Pos.y + (static_cast<f32>(rowCount - 1 - step) + 0.5f) * rowHeight);
	};

	REQUIRE(rowOfStep(0).y < rows->Pos.y + rows->Size.y);
	ClickAt(frame, rowOfStep(HISTORY_NODE_COUNT));
	CHECK(history.m_Current == HISTORY_NODE_COUNT);
	CHECK(document.View().m_Nodes.size() == HISTORY_NODE_COUNT);
	CHECK(HasLogLine(*workspace, "History: state 3"));

	ClickAt(frame, rowOfStep(0));
	CHECK(history.m_Current == 0);
	CHECK(document.View().m_Nodes.empty());

	// the row of the current state is not a jump
	const u32 jumpsBefore = CountLogLinesStartingWith(*workspace, "History: state");
	ClickAt(frame, rowOfStep(0));
	CHECK(history.m_Current == 0);
	CHECK(CountLogLinesStartingWith(*workspace, "History: state") == jumpsBefore);
}

TEST_CASE("HistoryRowsStayClickableAfterManyUndoneBranches")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::IDocument& document = *workspace->m_Document;
	// every node added after an undo opens a branch: far more columns than the panel is wide
	constexpr u32 BRANCH_COUNT = 200;

	for (u32 branch = 0; branch < BRANCH_COUNT; ++branch)
	{
		document.AddNode(0, { .x = 0.0f, .y = 0.0f });
		REQUIRE(document.Undo());
	}

	const undo::UndoHistory& history = *document.History();
	REQUIRE(history.m_Steps.size() == BRANCH_COUNT + 1);
	REQUIRE(history.m_Current == 0);

	auto frame = [&]
	{
		DrawEditorFrame(*workspace);
	};

	ImGui::SetWindowFocus("History");

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* rows = FindWindowByPrefix("History/##history_rows");
	REQUIRE(rows != nullptr);
	// the newest state is the first row; its label is in the panel, not pushed past the right edge by the graph
	const ImVec2 newestRow
	(
		rows->Pos.x + rows->Size.x * ROW_CLICK_FRACTION,
		rows->Pos.y + ImGui::GetTextLineHeightWithSpacing() * 0.5f
	);

	ClickAt(frame, newestRow);
	CHECK(history.m_Current == BRANCH_COUNT);
}

// ---- the compile chip and the Log ---------------------------------------------------------------------------

TEST_CASE("CompileChipSaysOkAfterLoadingAMaterial")
{
	const HeadlessUI headless;
	REQUIRE(ed::IsMaterialSceneAvailable());
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "pbr");
	REQUIRE(workspace->m_Document->Material() != nullptr);
	CHECK(workspace->m_Document->Material()->m_IsOk);

	const std::string text = ReadEditorText(*workspace, "Log");
	CHECK(Contains(text, "Compile: OK"));
	CHECK(Contains(text, " ms, "));
	CHECK(Contains(text, " instr"));
	CHECK(!Contains(text, "error(s)"));
	CHECK(!Contains(text, "not a material graph"));
}

TEST_CASE("CompileChipCountsTheErrorsOfABrokenMaterial")
{
	const HeadlessUI headless;
	REQUIRE(ed::IsMaterialSceneAvailable());
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "pbr_error");
	REQUIRE(workspace->m_Document->Material() != nullptr);
	REQUIRE(!workspace->m_Document->Material()->m_IsOk);
	char expected[32];
	std::snprintf(expected, sizeof(expected), "Compile: %u error(s)", workspace->m_Document->Material()->m_ErrorCount);

	const std::string text = ReadEditorText(*workspace, "Log");
	CHECK(Contains(text, expected));
	CHECK(!Contains(text, "Compile: OK"));
}

TEST_CASE("TheLogReportsTheErrorsOfASecondBrokenMaterial")
{
	constexpr const char* COMPILE_ERROR = "Material does not compile";
	const HeadlessUI headless;
	REQUIRE(ed::IsMaterialSceneAvailable());
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "pbr_error");
	REQUIRE(CountLogLinesStartingWith(*workspace, COMPILE_ERROR) == 1);

	// another document with as many errors, and like the first one never compiled
	REQUIRE(ed::LoadScene(*workspace, "pbr_error"));
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	CHECK(CountLogLinesStartingWith(*workspace, COMPILE_ERROR) == 2);
}

// The status under the picture has room for the first few; a user must be able to read the rest somewhere.
TEST_CASE("TheLogShowsEveryWarningOfAModelImport")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const std::vector<std::string> warnings = { "loss one", "loss two", "loss three", "loss four", "loss five", "loss six" };
	ed::ReportModelWarnings(workspace->m_ModelViewerPanel, warnings);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);

	for (const std::string& warning : warnings)
	{
		CAPTURE(warning);
		CHECK(CountLogLinesStartingWith(*workspace, ("Model: " + warning).c_str()) == 1);
	}
}

TEST_CASE("CompileChipSaysWhenTheDocumentIsNotAMaterial")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "stress");
	REQUIRE(workspace->m_Document->Material() == nullptr);
	CHECK(Contains(ReadEditorText(*workspace, "Log"), "Compile: not a material graph"));
}

TEST_CASE("LogShowsTheLinesOfWhatTheEditorDid")
{
	const HeadlessUI headless;
	REQUIRE(ed::IsMaterialSceneAvailable());
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "pbr");
	CHECK(HasLogLine(*workspace, "PrismLab editor started"));
	CHECK(HasLogLine(*workspace, "Scene 'pbr' loaded"));
	ed::LogToWorkspace(*workspace, ed::LogLevel::WARN, "a warning of the test");

	const std::string text = ReadEditorText(*workspace, "Log");
	CHECK(Contains(text, "PrismLab editor started"));
	CHECK(Contains(text, "Scene 'pbr' loaded"));
	CHECK(Contains(text, "a warning of the test"));
	CHECK(Contains(text, "WARN"));
}

// A text with line breaks (a shader failure) must take one row of the Log, or the clipper's row height is wrong: the row shows
// the first line and a hint, the whole text is only the tooltip.
TEST_CASE("LogDrawsOnlyTheFirstLineOfAMultiLineEntryAndHintsTheRest")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const char* const hint = "[more lines: hover]";
	ed::LogToWorkspace(*workspace, ed::LogLevel::INFO, "%s", "a one line entry of the test");
	const std::string oneLineText = ReadEditorText(*workspace, "Log");
	CHECK(Contains(oneLineText, "a one line entry of the test"));
	CHECK(!Contains(oneLineText, hint));

	const char* const multiLineText = "shader failed in the first line\nsecond line of the compiler output";
	ed::LogToWorkspace(*workspace, ed::LogLevel::ERR, "%s", multiLineText);
	const std::string text = ReadEditorText(*workspace, "Log");
	CHECK(Contains(text, "shader failed in the first line"));
	CHECK(Contains(text, hint));
	CHECK(!Contains(text, "second line of the compiler output"));
}

TEST_CASE("ANewLogLineLeavesTheLogWhereItIsBeingRead")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const auto logLines = [&](u32 count)
	{
		for (u32 line = 0; line < count; ++line)
		{
			ed::LogToWorkspace(*workspace, ed::LogLevel::INFO, "%s", "a line of the test");
		}

		for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
		{
			DrawEditorFrame(*workspace);
		}
	};

	ImGui::SetWindowFocus("Log");
	logLines(200);
	ImGuiWindow* lines = FindWindowByPrefix("Log/##log_lines");
	REQUIRE(lines != nullptr);
	REQUIRE(lines->ScrollMax.y > 0.0f);
	CHECK(lines->Scroll.y == lines->ScrollMax.y); // at the newest line, the Log follows

	ImGui::SetScrollY(lines, 0.0f);
	logLines(0);
	logLines(1);
	CHECK(lines->Scroll.y == 0.0f);

	ImGui::SetScrollY(lines, lines->ScrollMax.y);
	logLines(0);
	logLines(5);
	CHECK(lines->Scroll.y == lines->ScrollMax.y);
}

// The Log is narrow in the default layout and cuts off a long line, often with a path or a reason at its end: the tooltip
// shows the whole line.
TEST_CASE("ALogLineWiderThanTheLogIsShownWholeAsATooltip")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const std::string wide = std::string(300, 'w') + " the end of the line";

	for (const bool isWide : { false, true })
	{
		workspace->m_Log.clear();
		ed::LogToWorkspace(*workspace, ed::LogLevel::INFO, "%s", isWide ? wide.c_str() : "short");
		ReadEditorText(*workspace, "Log");
		const ImGuiWindow* lines = FindWindowByPrefix("Log/##log_lines");
		REQUIRE(lines != nullptr);
		constexpr f32 TEXT_OFFSET = 60.0f; // right of the level
		ImGui::GetIO().AddMousePosEvent(lines->WorkRect.Min.x + TEXT_OFFSET, lines->WorkRect.Min.y + SCAN_STEP_Y);
		DrawEditorFrame(*workspace);
		DrawEditorFrame(*workspace);
		const ImGuiWindow* tooltip = FindWindowByPrefix("##Tooltip");
		const bool isTooltipShown = tooltip != nullptr && tooltip->Active;
		CAPTURE(isWide);
		CHECK(isTooltipShown == isWide);
	}
}

// The other lines are no explanation of a control: View > Tooltips does not hide them.
TEST_CASE("TheOtherLinesOfALogEntryAreShownWithTooltipsOff")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_Log.clear();
	ed::LogToWorkspace(*workspace, ed::LogLevel::ERR, "%s", "first line\nsecond line of the compiler output");
	ReadEditorText(*workspace, "Log");
	const ImGuiWindow* lines = FindWindowByPrefix("Log/##log_lines");
	REQUIRE(lines != nullptr);
	const ImVec2 firstRow = ImVec2(lines->WorkRect.Min.x, lines->WorkRect.Min.y + ImGui::GetTextLineHeight() * 0.5f);

	for (const bool areTooltipsShown : { true, false })
	{
		workspace->m_ShowTooltips = areTooltipsShown;
		bool isRestShown = false;

		for (f32 x = firstRow.x; x < lines->WorkRect.Max.x && !isRestShown; x += LOG_SCAN_STEP_X)
		{
			ImGui::GetIO().AddMousePosEvent(x, firstRow.y);
			DrawEditorFrame(*workspace);
			DrawEditorFrame(*workspace);
			isRestShown = Contains(ReadEditorText(*workspace, "Log"), "second line of the compiler output");
		}

		CAPTURE(areTooltipsShown);
		CHECK(isRestShown);
	}

	ui::SetTooltipsShown(true); // the switch is one for the process
}

// ---- the Outliner row context menu and the drop on the empty area -------------------------------------------

namespace
{
	struct OutlinerFixture
	{
		ed::OutlinerPanel m_Panel;
		scene::NodeHandle m_Rig;
		scene::NodeHandle m_Arm;
	};

	void BuildOutlinerFixture(OutlinerFixture& fixture)
	{
		fixture.m_Rig = scene::CreateNode(fixture.m_Panel.m_Scene, { .m_Name = "rig" });
		fixture.m_Arm = scene::CreateNode(fixture.m_Panel.m_Scene, { .m_Parent = fixture.m_Rig, .m_Name = "arm" });
	}

	void DrawOutlinerFrame(ed::OutlinerPanel& panel)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(PANEL_WINDOW_WIDTH, PANEL_WINDOW_HEIGHT));
		ed::DrawOutlinerPanel(panel);
		ImGui::Render();
	}

	ImVec2 RowCenter(const ed::OutlinerPanel& panel, scene::NodeHandle node)
	{
		for (const ed::OutlinerRowRect& rect : panel.m_RowRects)
		{
			if (rect.m_Node == node)
			{
				return ImVec2((rect.m_MinX + rect.m_MaxX) * 0.5f, (rect.m_MinY + rect.m_MaxY) * 0.5f);
			}
		}

		return ImVec2(-1.0f, -1.0f);
	}

	// Right-clicks a row and scans the context menu that opens; the menu is the topmost open popup.
	template <typename Frame>
	ItemMap OpenRowMenu(Frame& frame, const ed::OutlinerPanel& panel, scene::NodeHandle node, ImGuiWindow*& menu)
	{
		ClickAt(frame, RowCenter(panel, node), ImGuiMouseButton_Right);
		const ImGuiContext& context = *ImGui::GetCurrentContext();
		menu = context.OpenPopupStack.Size > 0 ? context.OpenPopupStack.back().Window : nullptr;

		if (menu == nullptr)
		{
			return {};
		}

		return ScanItems
		(
			frame,
			ImVec2(menu->Pos.x + SCAN_INSET, menu->Pos.y + 1.0f),
			ImVec2(menu->Pos.x + menu->Size.x, menu->Pos.y + menu->Size.y),
			menu->Size.x,
			MENU_ITEM_SCAN_STEP
		);
	}
} // namespace

TEST_CASE("OutlinerRowMenuRenamesAddsAChildAndMakesARoot")
{
	const HeadlessUI headless;
	OutlinerFixture fixture;
	ed::OutlinerPanel& panel = fixture.m_Panel;
	BuildOutlinerFixture(fixture);
	auto frame = [&]
	{
		DrawOutlinerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	REQUIRE(panel.m_RowRects.size() == 2);

	// Rename starts the rename of the row
	ImGuiWindow* menu = nullptr;
	ItemMap items = OpenRowMenu(frame, panel, fixture.m_Arm, menu);
	REQUIRE(menu != nullptr);
	CHECK(panel.m_ContextNode == fixture.m_Arm);
	ClickItem(frame, items, menu->GetID("Rename"), "Rename item");
	CHECK(panel.m_Renaming == fixture.m_Arm);
	panel.m_Renaming = {};
	frame();

	// Add child adds a node named New node under the row
	items = OpenRowMenu(frame, panel, fixture.m_Arm, menu);
	REQUIRE(menu != nullptr);
	ClickItem(frame, items, menu->GetID("Add child"), "Add child item");
	CHECK(scene::NodeCount(panel.m_Scene) == 3);
	scene::NodeRecord added;
	REQUIRE(scene::FindNodeRecord(panel.m_Scene, panel.m_Active, added));
	CHECK(added.m_Name == "New node");
	CHECK(scene::ParentOf(panel.m_Scene, panel.m_Active) == fixture.m_Arm);

	// Make root detaches the row from its parent; a root has nothing to detach, its item is disabled
	items = OpenRowMenu(frame, panel, fixture.m_Arm, menu);
	REQUIRE(menu != nullptr);
	CHECK(scene::ParentOf(panel.m_Scene, fixture.m_Arm) == fixture.m_Rig);
	ClickItem(frame, items, menu->GetID("Make root"), "Make root item");
	CHECK(!scene::ParentOf(panel.m_Scene, fixture.m_Arm).m_Generation);
	items = OpenRowMenu(frame, panel, fixture.m_Arm, menu);
	REQUIRE(menu != nullptr);
	CHECK(items.count(menu->GetID("Delete")) == 1);
	// the item is there but disabled: the mouse over it is a hover of a disabled item
	ImVec2 makeRootPoint;
	REQUIRE(FindItem(items, menu->GetID("Make root"), makeRootPoint));
	CHECK(IsHoveringDisabledItem(frame, makeRootPoint));
	REQUIRE(FindItem(items, menu->GetID("Delete"), makeRootPoint));
	CHECK(!IsHoveringDisabledItem(frame, makeRootPoint));
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
	frame();
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
	frame();
}

// Del and F2 stand beside the menu's items, so with the menu open they mean the row it belongs to.
TEST_CASE("OutlinerRowMenuSelectsItsRowForTheKeysItNames")
{
	const HeadlessUI headless;
	OutlinerFixture fixture;
	ed::OutlinerPanel& panel = fixture.m_Panel;
	BuildOutlinerFixture(fixture);
	auto frame = [&]
	{
		DrawOutlinerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ed::OutlinerSelect(panel, fixture.m_Rig, false);
	ImGuiWindow* menu = nullptr;
	OpenRowMenu(frame, panel, fixture.m_Arm, menu);
	REQUIRE(menu != nullptr);
	CHECK(panel.m_Active == fixture.m_Arm);
	CHECK(scene::IsSelected(panel.m_Scene, fixture.m_Arm));
	CHECK(!scene::IsSelected(panel.m_Scene, fixture.m_Rig));
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Delete, true);
	frame();
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Delete, false);
	frame();
	CHECK(scene::IsAlive(panel.m_Scene, fixture.m_Rig));
	CHECK(!scene::IsAlive(panel.m_Scene, fixture.m_Arm));
}

TEST_CASE("OutlinerRowMenuOnASelectedRowKeepsTheSelection")
{
	const HeadlessUI headless;
	OutlinerFixture fixture;
	ed::OutlinerPanel& panel = fixture.m_Panel;
	BuildOutlinerFixture(fixture);
	const scene::NodeHandle second = ed::OutlinerAddNode(panel, {}, "Second");
	auto frame = [&]
	{
		DrawOutlinerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ed::OutlinerSelect(panel, fixture.m_Arm, false);
	ed::OutlinerSelect(panel, second, true);
	ImGuiWindow* menu = nullptr;
	const ItemMap items = OpenRowMenu(frame, panel, fixture.m_Arm, menu);
	REQUIRE(menu != nullptr);
	CHECK(panel.m_Active == fixture.m_Arm);
	CHECK(scene::SelectionCount(panel.m_Scene) == 2);
	ClickItem(frame, items, menu->GetID("Delete"), "Delete item"); // as Del does
	CHECK(!scene::IsAlive(panel.m_Scene, fixture.m_Arm));
	CHECK(!scene::IsAlive(panel.m_Scene, second));
	CHECK(scene::IsAlive(panel.m_Scene, fixture.m_Rig));
}

TEST_CASE("OutlinerRowMenuDeletesTheRowAndItsChildren")
{
	const HeadlessUI headless;
	OutlinerFixture fixture;
	ed::OutlinerPanel& panel = fixture.m_Panel;
	BuildOutlinerFixture(fixture);
	auto frame = [&]
	{
		DrawOutlinerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* menu = nullptr;
	const ItemMap items = OpenRowMenu(frame, panel, fixture.m_Rig, menu);
	REQUIRE(menu != nullptr);
	ClickItem(frame, items, menu->GetID("Delete"), "Delete item");
	CHECK(scene::NodeCount(panel.m_Scene) == 0);
	CHECK(!scene::IsAlive(panel.m_Scene, fixture.m_Rig));
	CHECK(!scene::IsAlive(panel.m_Scene, fixture.m_Arm));
}

TEST_CASE("OutlinerDropOnTheEmptyAreaMakesARoot")
{
	const HeadlessUI headless;
	OutlinerFixture fixture;
	ed::OutlinerPanel& panel = fixture.m_Panel;
	BuildOutlinerFixture(fixture);
	auto frame = [&]
	{
		DrawOutlinerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	REQUIRE(scene::ParentOf(panel.m_Scene, fixture.m_Arm) == fixture.m_Rig);
	ImGuiWindow* tree = FindWindowByPrefix("Outliner/##tree");
	REQUIRE(tree != nullptr);
	// the empty area is the invisible button under the rows
	const ItemMap items = ScanItems
	(
		frame,
		ImVec2(tree->Pos.x + SCAN_INSET, tree->Pos.y + SCAN_STEP_Y * 0.5f),
		ImVec2(tree->Pos.x + SCAN_INSET + 1.0f, tree->Pos.y + tree->Size.y),
		tree->Size.x,
		SCAN_STEP_Y
	);

	ImVec2 dropPoint;
	REQUIRE(FindItem(items, tree->GetID("##root-drop"), dropPoint));
	DragFromTo(frame, RowCenter(panel, fixture.m_Arm), dropPoint);
	CHECK(!scene::ParentOf(panel.m_Scene, fixture.m_Arm).m_Generation);
	CHECK(scene::IsAlive(panel.m_Scene, fixture.m_Arm));
	CHECK(scene::NodeCount(panel.m_Scene) == 2);
}

// ---- the Model Viewer controls ------------------------------------------------------------------------------

namespace
{
	constexpr f32 VIEWER_PANEL_WIDTH = 1600.0f; // wide: the controls stand beside the picture
	constexpr f32 VIEWER_PANEL_HEIGHT = 1400.0f; // tall: every control is in view
	constexpr f32 VIEWER_SCAN_STEP_X = 40.0f;
	constexpr f32 EXPOSURE_TYPED = 2.5f;
	constexpr f32 ROTATION_TYPED = 120.0f;
	constexpr f32 INTENSITY_TYPED = 7.0f;
	constexpr f32 DEPTH_BIAS_TYPED = 4.0f;
	constexpr i32 FILTER_RADIUS_TYPED = 3;
	constexpr f32 VALUE_TOLERANCE = 1e-3f;

	void DrawViewerFrame(ed::ModelViewerPanel& panel)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(VIEWER_PANEL_WIDTH, VIEWER_PANEL_HEIGHT));
		ed::DrawModelViewerPanel(panel);
		ImGui::Render();
	}

	// Opens a header or a tree node of the controls the way a click does: the open state of the id.
	void OpenInControls(const char* label, i32 lightIndex)
	{
		ImGuiWindow* controls = FindWindowByPrefix("Model Viewer/controls");
		REQUIRE(controls != nullptr);
		ImGuiID seed = controls->ID;

		if (lightIndex >= 0)
		{
			seed = ImHashData(&lightIndex, sizeof(lightIndex), seed);
		}

		controls->StateStorage.SetInt(ImHashStr(label, 0, seed), 1);
	}

	// Clicks the item of the combo popup that is open.
	template <typename Frame>
	void ChooseFromOpenCombo(Frame& frame, const char* entry)
	{
		const ImGuiContext& context = *ImGui::GetCurrentContext();
		REQUIRE(!context.OpenPopupStack.empty());
		ImGuiWindow* popup = context.OpenPopupStack.back().Window;
		REQUIRE(popup != nullptr);
		REQUIRE(popup->WasActive);
		const ItemMap items = ScanItems
		(
			frame,
			ImVec2(popup->Pos.x + SCAN_INSET, popup->Pos.y + 1.0f),
			ImVec2(popup->Pos.x + popup->Size.x, popup->Pos.y + popup->Size.y),
			popup->Size.x,
			MENU_ITEM_SCAN_STEP
		);

		ClickItem(frame, items, popup->GetID(entry), entry);
	}
} // namespace

// ImGui takes "##" in a label as the start of a hidden id.
TEST_CASE("AModelNameWithTwoHashSignsIsShownWhole")
{
	const HeadlessUI headless;
	ed::ModelViewerPanel panel;
	panel.m_IsScanned = true;
	std::snprintf(panel.m_ModelFolder, ed::ASSET_PATH_CAPACITY, "models");
	panel.m_ModelFileNames = { "chair##old.glb", "table##new.glb" };
	auto frame = [&]
	{
		DrawViewerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* controls = FindWindowByPrefix("Model Viewer/controls");
	REQUIRE(controls != nullptr);
	const ItemMap items = ScanWindow(frame, *controls, VIEWER_SCAN_STEP_X);
	auto panelOnly = [&]
	{
		ed::DrawModelViewerPanel(panel);
	};

	ClickItem(frame, items, controls->GetID("Model"), "Model combo");
	const std::string list = DrawAndReadText(panelOnly);
	CAPTURE(list);
	CHECK(Contains(list, "##old.glb"));
	CHECK(Contains(list, "##new.glb"));

	ChooseFromOpenCombo(frame, "table##new.glb");
	REQUIRE(panel.m_ModelIndex == 1);
	const std::string closed = DrawAndReadText(panelOnly);
	CAPTURE(closed);
	CHECK(Contains(closed, "##new.glb"));
	CHECK(!Contains(closed, "##old.glb"));
}

TEST_CASE("ModelViewerCombosWriteThePathsOfTheRequest")
{
	const HeadlessUI headless;
	ed::ModelViewerPanel panel;
	panel.m_IsScanned = true; // the folders are the test's, not the environment's
	std::snprintf(panel.m_ModelFolder, ed::ASSET_PATH_CAPACITY, "models");
	std::snprintf(panel.m_EnvironmentFolder, ed::ASSET_PATH_CAPACITY, "skies");
	panel.m_ModelFileNames = { "a.glb", "b.glb" };
	panel.m_EnvironmentFileNames = { "dawn.hdr" };
	auto frame = [&]
	{
		DrawViewerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* controls = FindWindowByPrefix("Model Viewer/controls");
	REQUIRE(controls != nullptr);
	const ItemMap items = ScanWindow(frame, *controls, VIEWER_SCAN_STEP_X);

	ClickItem(frame, items, controls->GetID("Model"), "Model combo");
	ChooseFromOpenCombo(frame, "b.glb");
	CHECK(panel.m_ModelIndex == 1);
	CHECK(std::strcmp(panel.m_Request.m_ModelPath, "models/b.glb") == 0);

	ClickItem(frame, items, controls->GetID("Environment"), "Environment combo");
	ChooseFromOpenCombo(frame, "dawn.hdr");
	CHECK(panel.m_EnvironmentIndex == 0);
	CHECK(std::strcmp(panel.m_Request.m_EnvironmentPath, "skies/dawn.hdr") == 0);

	// picked again: the path is the same, and the host still learns of the pick
	const u32 pickCount = panel.m_Request.m_EnvironmentPickCount;
	ClickItem(frame, items, controls->GetID("Environment"), "Environment combo");
	ChooseFromOpenCombo(frame, "dawn.hdr");
	CHECK(panel.m_Request.m_EnvironmentPickCount == pickCount + 1);

	// the first entry of a combo means none: the built-in model and the procedural sky
	ClickItem(frame, items, controls->GetID("Model"), "Model combo");
	ChooseFromOpenCombo(frame, "(built-in sphere)");
	CHECK(panel.m_ModelIndex == -1);
	CHECK(panel.m_Request.m_ModelPath[0] == '\0');
	ClickItem(frame, items, controls->GetID("Environment"), "Environment combo");
	ChooseFromOpenCombo(frame, "(procedural sky)");
	CHECK(panel.m_EnvironmentIndex == -1);
	CHECK(panel.m_Request.m_EnvironmentPath[0] == '\0');
}

TEST_CASE("AListThatIsOpenedShowsTheFilesOfNow")
{
	const std::filesystem::path folder = std::filesystem::temp_directory_path() / "prismlab_list_of_now_test";
	std::error_code error;
	std::filesystem::remove_all(folder, error);
	std::filesystem::create_directories(folder, error);
	REQUIRE(std::ofstream(folder / "a.glb", std::ios::binary).put('x').good());
	REQUIRE(std::ofstream(folder / "b.glb", std::ios::binary).put('x').good());

	const HeadlessUI headless;
	ed::ModelViewerPanel panel;
	panel.m_IsScanned = true; // the folders are the test's, not the environment's
	std::snprintf(panel.m_ModelFolder, ed::ASSET_PATH_CAPACITY, "%s", folder.string().c_str());
	panel.m_ModelFileNames = { "a.glb", "b.glb" };
	auto frame = [&]
	{
		DrawViewerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* controls = FindWindowByPrefix("Model Viewer/controls");
	REQUIRE(controls != nullptr);
	const ItemMap items = ScanWindow(frame, *controls, VIEWER_SCAN_STEP_X);

	ClickItem(frame, items, controls->GetID("Model"), "Model combo");
	ChooseFromOpenCombo(frame, "b.glb");
	REQUIRE(panel.m_ModelIndex == 1);

	REQUIRE(std::ofstream(folder / "0.glb", std::ios::binary).put('x').good());
	std::filesystem::remove(folder / "a.glb", error);
	ClickItem(frame, items, controls->GetID("Model"), "Model combo");
	ChooseFromOpenCombo(frame, "b.glb");
	CHECK(panel.m_ModelFileNames == std::vector<std::string>{ "0.glb", "b.glb" });
	CHECK(panel.m_ModelIndex == 1);
	std::filesystem::remove_all(folder, error);
}

TEST_CASE("ModelViewerHoldsATypedValueToTheFieldsRange")
{
	const HeadlessUI headless;
	ed::ModelViewerPanel panel;
	panel.m_IsScanned = true;
	auto frame = [&]
	{
		DrawViewerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* controls = FindWindowByPrefix("Model Viewer/controls");
	REQUIRE(controls != nullptr);
	ItemMap items = ScanWindow(frame, *controls, VIEWER_SCAN_STEP_X);
	ImVec2 position;
	REQUIRE(FindItem(items, controls->GetID("Exposure"), position));
	TypeIntoField(frame, position, "-1");
	CHECK(panel.m_Request.m_Exposure > 0.0f);
	TypeIntoField(frame, position, "1000");
	CHECK(panel.m_Request.m_Exposure <= 8.0f);
	TypeIntoField(frame, position, "2.5");
	TypeIntoField(frame, position, "nan");
	CHECK(std::fabs(panel.m_Request.m_Exposure - EXPOSURE_TYPED) <= VALUE_TOLERANCE);
}

TEST_CASE("ModelViewerSlidersAndTogglesWriteTheRequest")
{
	const HeadlessUI headless;
	ed::ModelViewerPanel panel;
	panel.m_IsScanned = true;
	panel.m_HasGraphMaterial = true;
	auto frame = [&]
	{
		DrawViewerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* controls = FindWindowByPrefix("Model Viewer/controls");
	REQUIRE(controls != nullptr);
	ItemMap items = ScanWindow(frame, *controls, VIEWER_SCAN_STEP_X);
	const ed::ModelViewerRequest defaults;

	// exposure and environment rotation: type the value into the slider
	ImVec2 position;
	REQUIRE(FindItem(items, controls->GetID("Exposure"), position));
	TypeIntoField(frame, position, "2.5");
	CHECK(std::fabs(panel.m_Request.m_Exposure - EXPOSURE_TYPED) <= VALUE_TOLERANCE);
	REQUIRE(FindItem(items, controls->GetID("Environment rotation"), position));
	TypeIntoField(frame, position, "120");
	CHECK(std::fabs(panel.m_Request.m_EnvironmentRotation - ROTATION_TYPED) <= VALUE_TOLERANCE);

	// the Orbit checkbox turns the automatic orbit off and on
	CHECK(defaults.m_IsOrbiting);
	ClickItem(frame, items, controls->GetID("Orbit"), "Orbit checkbox");
	CHECK(!panel.m_Request.m_IsOrbiting);
	ClickItem(frame, items, controls->GetID("Orbit"), "Orbit checkbox");
	CHECK(panel.m_Request.m_IsOrbiting);

	// the second material source: the open material graph
	CHECK(!panel.m_Request.m_UsesGraphMaterial);
	const ItemMap sourceRow = ScanItems
	(
		frame,
		ImVec2(controls->Pos.x + SCAN_INSET, items.at(controls->GetID("Model materials")).y),
		ImVec2(controls->Pos.x + controls->Size.x, items.at(controls->GetID("Model materials")).y + 1.0f),
		VIEWER_SCAN_STEP_X * 0.25f,
		SCAN_STEP_Y
	);

	ClickItem(frame, sourceRow, controls->GetID("Open material graph"), "graph material radio");
	CHECK(panel.m_Request.m_UsesGraphMaterial);
	ClickItem(frame, sourceRow, controls->GetID("Model materials"), "model material radio");
	CHECK(!panel.m_Request.m_UsesGraphMaterial);
}

TEST_CASE("ModelViewerLightsAndShadowsWriteTheRequest")
{
	const HeadlessUI headless;
	ed::ModelViewerPanel panel;
	panel.m_IsScanned = true;
	auto frame = [&]
	{
		DrawViewerFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	// the lights section and the first light are folded: open them, as a click on their headers does
	OpenInControls("Lights", -1);
	OpenInControls("Light 1", 0);
	frame();
	frame();
	ImGuiWindow* controls = FindWindowByPrefix("Model Viewer/controls");
	REQUIRE(controls != nullptr);
	const ItemMap items = ScanWindow(frame, *controls, VIEWER_SCAN_STEP_X);
	ed::ModelViewerRequest& request = panel.m_Request;
	const ed::ModelViewerRequest defaults;
	REQUIRE(defaults.m_UsesModelLights);
	REQUIRE(defaults.m_IsShadowEnabled);
	REQUIRE(!defaults.m_Lights[0].m_IsEnabled);

	ClickItem(frame, items, controls->GetID("Use the model's lights"), "model lights checkbox");
	CHECK(!request.m_UsesModelLights);

	// the checkbox in front of "Light 1" switches the light on
	const i32 firstLight = 0;
	const ImGuiID lightSeed = ImHashData(&firstLight, sizeof(firstLight), controls->ID);
	// the open tree node pushes its own id: the settings of the light are under it
	const ImGuiID firstSeed = ImHashStr("Light 1", 0, lightSeed);
	ClickItem(frame, items, ImHashStr("##enabled", 0, lightSeed), "light 1 checkbox");
	CHECK(request.m_Lights[0].m_IsEnabled);
	CHECK(!request.m_Lights[1].m_IsEnabled);

	// the open light: its intensity is typed, its shadow checkbox is clicked
	ImVec2 position;
	REQUIRE(FindItem(items, ImHashStr("Intensity", 0, firstSeed), position));
	TypeIntoField(frame, position, "7");
	CHECK(std::fabs(request.m_Lights[0].m_Intensity - INTENSITY_TYPED) <= VALUE_TOLERANCE);
	TypeIntoField(frame, position, "nan"); // no number: the value stays
	CHECK(std::fabs(request.m_Lights[0].m_Intensity - INTENSITY_TYPED) <= VALUE_TOLERANCE);

	// a typed colour component is held to the range a drag has, 0 to 1
	const ImGuiID colorSeed = ImHashStr("Colour", 0, firstSeed);
	ImVec2 redPosition;
	REQUIRE(FindItem(items, ImHashStr("##X", 0, colorSeed), redPosition));
	TypeIntoField(frame, redPosition, "-5");
	CHECK(request.m_Lights[0].m_Color[0] >= 0.0f);
	TypeIntoField(frame, redPosition, "50");
	CHECK(request.m_Lights[0].m_Color[0] <= 1.0f);
	CHECK(request.m_Lights[0].m_CastsShadow);
	ClickItem(frame, items, ImHashStr("Casts shadows", 0, firstSeed), "casts shadows checkbox");
	CHECK(!request.m_Lights[0].m_CastsShadow);

	// the shadow settings: typed values, then the master switch
	REQUIRE(FindItem(items, controls->GetID("Depth bias (texels)"), position));
	TypeIntoField(frame, position, "4");
	CHECK(std::fabs(request.m_ShadowDepthBiasTexels - DEPTH_BIAS_TYPED) <= VALUE_TOLERANCE);
	REQUIRE(FindItem(items, controls->GetID("Filter radius (texels)"), position));
	TypeIntoField(frame, position, "3");
	CHECK(request.m_ShadowPcfRadius == FILTER_RADIUS_TYPED);
	ClickItem(frame, items, controls->GetID("Shadows"), "shadows checkbox");
	CHECK(!request.m_IsShadowEnabled);
}

// ---- the Frame Graph panel text -----------------------------------------------------------------------------

namespace
{
	constexpr u32 SAMPLE_PASS_COUNT = 2;
	constexpr u64 SAMPLE_BUFFER_BYTES = 4ull * 1024ull * 1024ull;
	constexpr u32 SAMPLE_BARRIER_COUNT = 1;

	render::FrameGraphDebugView MakeBuffersAndDiagnosticsView()
	{
		render::FrameGraphDebugView view;

		for (u32 pass = 0; pass < SAMPLE_PASS_COUNT; ++pass)
		{
			view.m_Passes.emplace_back().m_Name = pass == 0 ? "fill" : "shade";
		}

		view.m_Stats.m_DeclaredPassCount = SAMPLE_PASS_COUNT;
		view.m_Stats.m_RenderPassCount = SAMPLE_PASS_COUNT;
		view.m_Stats.m_BarrierCount = SAMPLE_BARRIER_COUNT;
		view.m_Buffers.push_back
		(
			{
				.m_Name = "particles",
				.m_Size = SAMPLE_BUFFER_BYTES,
				.m_HasContent = true,
				.m_FirstCompiledPass = 0,
				.m_LastCompiledPass = 1,
			}
		);

		view.m_Barriers.push_back
		(
			{
				.m_ResourceName = "particles",
				.m_IsBuffer = true,
				.m_FromCompiledPass = 0,
				.m_ToCompiledPass = 1,
				.m_Hazard = render::FrameGraphHazard::READ_AFTER_WRITE,
			}
		);

		view.m_Diagnostics.push_back
		(
			{
				.m_Code = render::FrameGraphDiagnostic::Code::READ_BEFORE_WRITE,
				.m_PassName = "shade",
				.m_TextureName = "color",
				.m_Message = "reads color before any pass writes it",
			}
		);

		return view;
	}
} // namespace

TEST_CASE("FrameGraphPanelListsBuffersBarriersAndDiagnostics")
{
	const HeadlessUI headless;
	ed::FrameGraphPanel panel;
	ed::SetFrameGraph(panel, MakeBuffersAndDiagnosticsView(), false);
	CHECK(Contains(panel.m_SummaryText, "2 passes (0 culled, 0 merged)"));
	CHECK(Contains(panel.m_SummaryText, "1 barriers"));
	// spaces in front would indent the first line only, once the text wraps
	CHECK(panel.m_SummaryText.starts_with("2 passes"));
	auto frame = [&]
	{
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
		ed::DrawFrameGraphPanel(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawAndReadText(frame);
	}

	// folded: the header line, the summary and the diagnostics are there, the buffers and barriers are not
	const std::string folded = DrawAndReadText(frame);
	CHECK(Contains(folded, "demo frame"));
	CHECK(Contains(folded, "2 passes (0 culled, 0 merged)"));
	CHECK(Contains(folded, "Frame graph diagnostics (1):"));
	CHECK(Contains(folded, "shade (color): reads color before any pass writes it"));
	CHECK(Contains(folded, "Buffers and barriers"));
	CHECK(!Contains(folded, "particles"));

	// open: the buffer with its passes, and the barrier with its hazard
	ImGuiWindow* window = ImGui::FindWindowByName("Frame Graph");
	REQUIRE(window != nullptr);
	window->StateStorage.SetInt(window->GetID("Buffers and barriers"), 1);
	DrawAndReadText(frame);
	const std::string open = DrawAndReadText(frame);
	CHECK(Contains(open, "particles"));
	CHECK(Contains(open, "4.00 MiB"));
	CHECK(Contains(open, "passes 0..1  (has content)"));
	CHECK(Contains(open, "buffer  particles: pass 0 -> 1 (RAW)"));
}

TEST_CASE("FrameGraphPanelWithoutBuffersHasNoBuffersSection")
{
	const HeadlessUI headless;
	ed::FrameGraphPanel panel;
	ed::SetFrameGraph(panel, ed::MakeDemoFrameGraph(), true);
	panel.m_View.m_Buffers.clear();
	panel.m_View.m_Barriers.clear();
	panel.m_View.m_Diagnostics.clear();
	auto frame = [&]
	{
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
		ed::DrawFrameGraphPanel(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawAndReadText(frame);
	}

	const std::string text = DrawAndReadText(frame);
	CHECK(Contains(text, "live renderer"));
	CHECK(!Contains(text, "Buffers and barriers"));
	CHECK(!Contains(text, "Frame graph diagnostics"));
}

// ---- the Renderer Stress controls ---------------------------------------------------------------------------------

namespace
{
	constexpr f32 STRESS_SCAN_HEIGHT = 170.0f; // the lines of controls at the top of the window
	constexpr f32 STRESS_SCAN_STEP_X = 8.0f;
	// the combo entries by their labels: the last one is the largest count, the first one the smallest
	constexpr const char* STRESS_SMALLEST_LABEL = "1 000";
	constexpr const char* STRESS_LARGEST_LABEL = "400 000";
	constexpr const char* STRESS_SHOWCASE_LABEL = "20 000";
	constexpr const char* STRESS_PARTICLE_LABEL = "100 000"; // of the particle count combo
	constexpr const char* STRESS_CULL_LABEL = "GPU"; // of the culling combo
	constexpr i32 LARGEST_COUNT_INDEX = 5; // the last of the six counts of the Instances combo
	constexpr i32 SHOWCASE_COUNT_INDEX = 2; // 20 000, the count of the README picture
	constexpr i32 LARGEST_PARTICLE_INDEX = 2;

	void DrawStressFrame(ed::StressPanel& panel)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(PANEL_WINDOW_WIDTH, PANEL_WINDOW_HEIGHT));
		ed::DrawStressPanel(panel);
		ImGui::Render();
	}
} // namespace

namespace
{
	// The rectangle around everything a window drew in one colour; empty (Min right of Max) when it drew nothing in it.
	ImRect BoundsOfColour(const ImGuiWindow& window, u32 colour)
	{
		ImRect bounds(FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX);

		for (const ImDrawVert& vertex : window.DrawList->VtxBuffer)
		{
			if (vertex.col == colour)
			{
				bounds.Add(vertex.pos);
			}
		}

		return bounds;
	}
} // namespace

// Offsets written in plain pixels stay at their scale 1 size while the text around them grows, which a phone shows first.
TEST_CASE("TheViewportFooterAndThePaletteShortcutsStayInsideTheirAreaAtALargeScale")
{
	constexpr f32 PHONE_SCALE = 3.0f;
	constexpr f32 SHORTCUT_MARGIN = 4.0f; // right of a shortcut box at scale 1
	constexpr f32 ROUNDING_SLACK = 1.0f; // pixels
	constexpr f32 FOOTER_ALPHA = 150.0f;

	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	ui::ApplyScaledStyle(ui::GetCurrentContext(), ImGui::GetStyle(), PHONE_SCALE);
	StartWorkspace(*workspace, "material");

	const ImGuiWindow* const viewport = FindWindowByPrefix("Viewport");
	REQUIRE(viewport != nullptr);
	const u32 footerColour = ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), static_cast<u32>(FOOTER_ALPHA));
	const ImRect footer = BoundsOfColour(*viewport, footerColour);
	REQUIRE(footer.Min.y < footer.Max.y);
	CHECK(footer.Max.y <= viewport->WorkRect.Max.y);

	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* results = nullptr;

	for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
	{
		if (window->WasActive && std::strstr(window->Name, "##palette_results") != nullptr)
		{
			results = window;
		}
	}

	REQUIRE(results != nullptr);
	const ImRect boxes = BoundsOfColour(*results, ui::ThemeColor(ui::ColorRole::WIDGET_BACKGROUND));
	REQUIRE(boxes.Min.x < boxes.Max.x);
	CHECK(boxes.Min.x >= results->WorkRect.Min.x);
	CHECK(boxes.Max.x <= results->WorkRect.Max.x - SHORTCUT_MARGIN * PHONE_SCALE + ROUNDING_SLACK);
}

TEST_CASE("ThePlaceholderSphereOfALowViewportStaysOffItsTexts")
{
	constexpr u32 FOOTER_ALPHA = 150;
	constexpr u32 RIM_ALPHA = 90;
	constexpr f32 TITLE_TOP = 10.0f; // of the title in the Viewport
	constexpr f32 ROUNDING_SLACK = 1.0f; // pixels

	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	const u32 footerColour = ui::WithAlpha(ui::ThemeColor(ui::ColorRole::TEXT_DIMMED), FOOTER_ALPHA);
	const u32 rimColour = ui::WithAlpha(ui::PACKED_BLACK, RIM_ALPHA);

	ImGui::DockBuilderDockWindow("Viewport", 0); // on its own, so that the test sets its size

	for (const ImVec2 size : { ImVec2(280.0f, 160.0f), ImVec2(280.0f, 200.0f), ImVec2(400.0f, 400.0f) })
	{
		CAPTURE(size.y);

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			ImGui::SetWindowSize("Viewport", size);
			DrawEditorFrame(*workspace);
		}

		const ImGuiWindow* const viewport = FindWindowByPrefix("Viewport");
		REQUIRE(viewport != nullptr);
		REQUIRE(viewport->Size.y == size.y);
		const ImRect footer = BoundsOfColour(*viewport, footerColour);
		const ImRect rim = BoundsOfColour(*viewport, rimColour);
		REQUIRE(footer.Min.y < footer.Max.y);
		REQUIRE(rim.Min.y < rim.Max.y);
		CHECK(rim.Max.y <= footer.Min.y + ROUNDING_SLACK);
		CHECK(rim.Min.y >= viewport->WorkRect.Min.y + TITLE_TOP + ImGui::GetFontSize() - ROUNDING_SLACK);
	}
}

TEST_CASE("ThePlaceholderSphereKeepsASizeThatShowsAShape")
{
	constexpr u32 RIM_ALPHA = 90;
	constexpr f32 PHONE_SCALE = 3.0f;
	constexpr f32 SMALLEST_DIAMETER = 32.0f; // at scale 1
	constexpr f32 DIAMETER_SHARE = 0.72f; // of the smaller side of a Viewport with room
	constexpr f32 ROUNDING_SLACK = 3.0f; // pixels: the rim is a line with a width

	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	const u32 rimColour = ui::WithAlpha(ui::PACKED_BLACK, RIM_ALPHA);
	ImGui::DockBuilderDockWindow("Viewport", 0); // on its own, so that the test sets its size

	auto drawAt = [&](const ImVec2& size)
	{
		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			ImGui::SetWindowSize("Viewport", size);
			DrawEditorFrame(*workspace);
		}
	};

	drawAt(ImVec2(400.0f, 400.0f));
	const ImGuiWindow* const viewport = FindWindowByPrefix("Viewport");
	REQUIRE(viewport != nullptr);
	const ImVec2 area = viewport->WorkRect.GetSize();
	const f32 fullDiameter = std::min(area.x, area.y) * DIAMETER_SHARE;
	CHECK(std::abs(BoundsOfColour(*viewport, rimColour).GetHeight() - fullDiameter) <= ROUNDING_SLACK);

	// the low Viewport of a phone held sideways, whose two texts fill it
	ui::ApplyScaledStyle(ui::GetCurrentContext(), ImGui::GetStyle(), PHONE_SCALE);
	drawAt(ImVec2(900.0f, 300.0f));
	CHECK(BoundsOfColour(*viewport, rimColour).GetHeight() >= SMALLEST_DIAMETER * PHONE_SCALE - ROUNDING_SLACK);
}

TEST_CASE("StressMapShowsItsCameraAllTheWayAround")
{
	const HeadlessUI headless;
	jobs::JobSystem jobSystem(0);
	ed::StressPanel panel;
	panel.m_Context = { .m_Jobs = &jobSystem };
	panel.m_IsOrbiting = false;

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawStressFrame(panel);
	}

	const ImGuiWindow* window = ImGui::FindWindowByName("Renderer Stress");
	REQUIRE(window != nullptr);

	// in front of the lattice, right of it, behind it and left of it
	for (u32 quarter = 0; quarter < 4; ++quarter)
	{
		CAPTURE(quarter);
		panel.m_OrbitAngle = static_cast<f32>(quarter) * core::PI * 0.5f;
		DrawStressFrame(panel);
		const ImRect map = BoundsOfColour(*window, ui::ThemeColor(ui::ColorRole::CANVAS_BACKGROUND));
		const ImRect camera = BoundsOfColour(*window, ui::ThemeColor(ui::ColorRole::ACTIVE_NODE));
		REQUIRE(map.Min.x < map.Max.x);
		REQUIRE(camera.Min.x < camera.Max.x);
		CHECK(camera.Min.x >= map.Min.x);
		CHECK(camera.Min.y >= map.Min.y);
		CHECK(camera.Max.x <= map.Max.x);
		CHECK(camera.Max.y <= map.Max.y);
	}

	ed::DestroyStressPanel(panel);
}

TEST_CASE("StressPanelControlsWriteTheirChoices")
{
	const HeadlessUI headless;
	ed::StressPanel panel;
	auto frame = [&]
	{
		DrawStressFrame(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* window = ImGui::FindWindowByName("Renderer Stress");
	REQUIRE(window != nullptr);
	const ItemMap items = ScanItems
	(
		frame,
		ImVec2(window->Pos.x + 4.0f, window->Pos.y + 4.0f),
		ImVec2(window->Pos.x + PANEL_WINDOW_WIDTH, window->Pos.y + STRESS_SCAN_HEIGHT),
		STRESS_SCAN_STEP_X,
		SCAN_STEP_Y
	);

	REQUIRE(panel.m_IsOrbiting);
	REQUIRE(panel.m_IsRunning);
	REQUIRE(panel.m_DisplayMode == 0);
	REQUIRE(!panel.m_ShowsInViewport);

	// Orbit and Run are checkboxes
	ClickItem(frame, items, window->GetID("Orbit"), "Orbit checkbox");
	CHECK(!panel.m_IsOrbiting);
	ClickItem(frame, items, window->GetID("Run"), "Run checkbox");
	CHECK(!panel.m_IsRunning);
	ClickItem(frame, items, window->GetID("Run"), "Run checkbox");
	CHECK(panel.m_IsRunning);

	// Map and 3D are a radio pair; the 3D picture is asked for with 3D, and with the Viewport checkbox
	CHECK(!panel.m_WantsPicture);
	ClickItem(frame, items, window->GetID("3D"), "3D radio");
	CHECK(panel.m_DisplayMode == 1);
	CHECK(panel.m_WantsPicture);
	ClickItem(frame, items, window->GetID("Map"), "Map radio");
	CHECK(panel.m_DisplayMode == 0);
	CHECK(!panel.m_WantsPicture);
	ClickItem(frame, items, window->GetID("Viewport"), "Viewport checkbox");
	CHECK(panel.m_ShowsInViewport);
	CHECK(panel.m_WantsPicture);
	ClickItem(frame, items, window->GetID("Viewport"), "Viewport checkbox");
	CHECK(!panel.m_ShowsInViewport);
	CHECK(!panel.m_WantsPicture);

	// the Instances combo: the smallest and the largest count
	ClickItem(frame, items, window->GetID("Instances"), "Instances combo");
	ChooseFromOpenCombo(frame, STRESS_SMALLEST_LABEL);
	CHECK(panel.m_InstanceCountIndex == 0);
	ClickItem(frame, items, window->GetID("Instances"), "Instances combo");
	ChooseFromOpenCombo(frame, STRESS_LARGEST_LABEL);
	CHECK(panel.m_InstanceCountIndex == LARGEST_COUNT_INDEX);
	ClickItem(frame, items, window->GetID("Instances"), "Instances combo");
	ChooseFromOpenCombo(frame, STRESS_SHOWCASE_LABEL);
	CHECK(panel.m_InstanceCountIndex == SHOWCASE_COUNT_INDEX);

	REQUIRE(panel.m_CullChoice == ed::StressCullChoice::AUTO);
	ClickItem(frame, items, window->GetID("Culling"), "Culling combo");
	ChooseFromOpenCombo(frame, STRESS_CULL_LABEL);
	CHECK(panel.m_CullChoice == ed::StressCullChoice::GPU);

	// the particle fountain: off at first, then its count
	REQUIRE(!panel.m_AreParticlesShown);
	ClickItem(frame, items, window->GetID("Particles"), "Particles checkbox");
	CHECK(panel.m_AreParticlesShown);
	ClickItem(frame, items, window->GetID("Particle count"), "Particle count combo");
	ChooseFromOpenCombo(frame, STRESS_PARTICLE_LABEL);
	CHECK(panel.m_ParticleCountIndex == LARGEST_PARTICLE_INDEX);
}

TEST_CASE("StressPictureIsRenderedAgainOnlyWhenSomethingItDependsOnChanges")
{
	ed::StressGPU gpu;
	ed::StressPictureKey key =
	{
		.m_SceneSerial = 1,
		.m_InstanceCount = 10000,
		.m_OrbitAngle = 0.5f,
		.m_Width = 1920,
		.m_Height = 1080,
		.m_CpuLodMaxErrorPixels = 2.0f,
		.m_GpuLodMaxErrorPixels = 2.0f,
		.m_RendererSerial = 1,
	};

	// nothing rendered yet: never current
	CHECK_FALSE(IsStressPictureCurrent(gpu, key));
	gpu.m_HasPicture = true;
	gpu.m_PictureHash = ed::HashStressPicture(key);
	// an idle frame (Run off or Orbit off) asks for the same picture: kept, no readback and no upload
	CHECK(IsStressPictureCurrent(gpu, key));

	const ed::StressPictureKey base = key;
	auto changed = [&](auto edit)
	{
		ed::StressPictureKey other = base;
		edit(other);

		return !IsStressPictureCurrent(gpu, other);
	};

	CHECK(changed([](ed::StressPictureKey& k) { k.m_SceneSerial = 2; }));

	CHECK(changed([](ed::StressPictureKey& k) { k.m_InstanceCount = 50000; }));

	CHECK(changed([](ed::StressPictureKey& k) { k.m_OrbitAngle = 0.504f; }));

	CHECK(changed([](ed::StressPictureKey& k) { k.m_Width = 3840; }));

	CHECK(changed([](ed::StressPictureKey& k) { k.m_Height = 2160; }));

	CHECK(changed([](ed::StressPictureKey& k) { k.m_CpuLodMaxErrorPixels = 3.0f; }));

	CHECK(changed([](ed::StressPictureKey& k) { k.m_GpuLodMaxErrorPixels = 3.0f; }));

	CHECK(changed([](ed::StressPictureKey& k) { k.m_RendererSerial = 2; }));

	// a renderer that was just made, or a resize, drops the picture
	gpu.m_HasPicture = false;
	CHECK_FALSE(IsStressPictureCurrent(gpu, key));
}

TEST_CASE("ATurntableAndARunningStressSceneKeepTheFullFrameRateWithoutInput")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	ed::ModelViewerRequest& request = workspace->m_ModelViewerPanel.m_Request;
	ed::StressPanel& stress = workspace->m_StressPanel;
	CHECK_FALSE(ed::HasVisibleChange(*workspace, false)); // no panel is shown yet
	CHECK(ed::HasVisibleChange(*workspace, true));

	workspace->m_ModelViewerPanel.m_WantsPicture = true;
	request.m_IsOrbiting = true;
	CHECK(ed::HasVisibleChange(*workspace, false));
	request.m_IsOrbiting = false;
	CHECK_FALSE(ed::HasVisibleChange(*workspace, false));

	// the stress panel's map moves too, although it asks for no picture of the renderer
	jobs::JobSystem jobSystem(0);
	stress.m_Context = { .m_Jobs = &jobSystem };
	stress.m_IsRunning = true;
	DrawStressFrame(stress);
	CHECK_FALSE(stress.m_WantsPicture);
	CHECK(ed::HasVisibleChange(*workspace, false));
	stress.m_IsRunning = false;
	DrawStressFrame(stress);
	CHECK_FALSE(ed::HasVisibleChange(*workspace, false));
	ed::DestroyStressPanel(stress);
}

TEST_CASE("TheNodeSearchAndTheCommandPaletteOpenInsideTheWindow")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	ImGuiIO& io = ImGui::GetIO();
	io.DisplaySize.y = 420.0f; // a phone held sideways
	const auto isInside = [&io](const char* name)
	{
		const ImGuiWindow* const window = ImGui::FindWindowByName(name);
		REQUIRE(window != nullptr);
		const ImRect rect = window->Rect();

		return rect.Min.x >= 0.0f && rect.Min.y >= 0.0f && rect.Max.x <= io.DisplaySize.x && rect.Max.y <= io.DisplaySize.y;
	};

	io.AddMousePosEvent(io.DisplaySize.x - 20.0f, io.DisplaySize.y - 20.0f);
	DrawEditorFrame(*workspace);
	workspace->m_IsSearchOpen = true;
	workspace->m_WasSearchJustOpened = true;

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(workspace->m_IsSearchOpen);
	CHECK(isInside("##add_node_search"));

	workspace->m_IsSearchOpen = false;
	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(workspace->m_IsPaletteOpen);
	CHECK(isInside("##command_palette"));
}

// Held at an edge, such a drag pans the view with no event of the mouse.
TEST_CASE("AHeldDragOnACanvasKeepsTheFullFrameRateWithoutInput")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();

	bool& isButtonDown = ImGui::GetIO().MouseDown[ImGuiMouseButton_Left];

	for (ui::CanvasState* canvas : { &workspace->m_Canvas, &workspace->m_FrameGraphPanel.m_Canvas })
	{
		for (const ui::DragType type : { ui::DragType::MOVE, ui::DragType::BOX_SELECT, ui::DragType::LINK })
		{
			canvas->m_DragType = type;
			isButtonDown = true;
			canvas->m_WasDragged = false;
			CHECK_FALSE(ed::HasVisibleChange(*workspace, false)); // only pressed
			canvas->m_WasDragged = true;
			CHECK(ed::HasVisibleChange(*workspace, false));
			isButtonDown = false; // released over a hidden canvas: its state still names the drag
			CHECK_FALSE(ed::HasVisibleChange(*workspace, false));
		}

		canvas->m_DragType = ui::DragType::NONE;
		CHECK_FALSE(ed::HasVisibleChange(*workspace, false));
	}
}

TEST_CASE("StressPanelSkipsItsOwnCullWhileTheRendererPictureIsShown")
{
	const HeadlessUI headless;
	jobs::JobSystem jobSystem(0);
	ed::StressPanel panel;
	panel.m_Context = { .m_Jobs = &jobSystem };
	panel.m_DisplayMode = 1;

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawStressFrame(panel);
	}

	// no picture yet: the panel culls the lattice itself (the map needs the visible rows)
	CHECK_FALSE(IsStressPictureShown(panel));
	CHECK(panel.m_DrawStream.m_InstanceRows.size() > 0);
	CHECK(panel.m_Stats.m_InstancesTotal > 0);

	// the host shows a renderer picture: the panel takes the renderer's numbers and does not cull again
	panel.m_DrawStream.m_InstanceRows.clear();
	panel.m_TextureId = 1;
	panel.m_PictureStats.m_InstancesTotal = 777;
	panel.m_PictureStats.m_InstancesVisible = 123;
	panel.m_PictureStats.m_CpuMs = 0.25f;
	CHECK(IsStressPictureShown(panel));
	DrawStressFrame(panel);
	CHECK(panel.m_Stats.m_InstancesTotal == 777);
	CHECK(panel.m_Stats.m_InstancesVisible == 123);
	CHECK(panel.m_DrawStream.m_InstanceRows.empty());
	CHECK(std::strstr(panel.m_OverlayText, "visible 123") != nullptr);
	ed::DestroyStressPanel(panel);
}

// The picture in the Viewport stays the renderer's while the panel shows the Map.
TEST_CASE("TheViewportTextInMapModeHoldsTheRenderersNumbers")
{
	const HeadlessUI headless;
	jobs::JobSystem jobSystem(0);
	ed::StressPanel panel;
	panel.m_Context = { .m_Jobs = &jobSystem };
	panel.m_DisplayMode = 0;
	panel.m_ShowsInViewport = true;
	panel.m_TextureId = 1;
	panel.m_PictureStats.m_InstancesVisible = 7;

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawStressFrame(panel);
	}

	CHECK(panel.m_Stats.m_InstancesVisible != 7); // the Map keeps the panel's own cull
	CHECK(std::strstr(panel.m_OverlayText, "visible 7 (") != nullptr);
	ed::DestroyStressPanel(panel);
}

// An f32 angle that only grows loses its small steps: from 131,072 radians on, a turn of 0.004 is rounded away.
TEST_CASE("TheStressCameraStillTurnsAfterDays")
{
	constexpr f32 ANGLE_AFTER_FIVE_DAYS = 131072.0f; // at 60 frames a second
	constexpr u32 TURNED_FRAMES = 100;
	constexpr f64 RADIANS_PER_FRAME = 0.004;
	constexpr f64 TOLERANCE = 0.001;
	constexpr f64 FULL_TURN = 2.0 * static_cast<f64>(core::PI);
	const HeadlessUI headless;
	ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
	jobs::JobSystem jobSystem(0);
	ed::StressPanel panel;
	panel.m_Context = { .m_Jobs = &jobSystem };
	panel.m_OrbitAngle = ANGLE_AFTER_FIVE_DAYS;
	DrawStressFrame(panel); // brings the angle into its range
	const f64 start = static_cast<f64>(panel.m_OrbitAngle);

	for (u32 frame = 0; frame < TURNED_FRAMES; ++frame)
	{
		DrawStressFrame(panel);
	}

	const f64 turned = static_cast<f64>(panel.m_OrbitAngle) - start;
	const f64 error = std::remainder(turned - RADIANS_PER_FRAME * TURNED_FRAMES, FULL_TURN);
	CHECK(std::fabs(error) < TOLERANCE);
	ed::DestroyStressPanel(panel);
}

TEST_CASE("TheStressCameraTurnsAsFastAtEveryFrameRate")
{
	constexpr f32 RADIANS_PER_SECOND = 0.24f;
	constexpr f32 TOLERANCE = 0.001f;
	const HeadlessUI headless;
	jobs::JobSystem jobSystem(0);

	for (const u32 framesPerSecond : { 30u, 60u, 240u })
	{
		CAPTURE(framesPerSecond);
		ImGui::GetIO().DeltaTime = 1.0f / static_cast<f32>(framesPerSecond);
		ed::StressPanel panel;
		panel.m_Context = { .m_Jobs = &jobSystem };
		DrawStressFrame(panel);
		const f32 start = panel.m_OrbitAngle;

		for (u32 frame = 0; frame < framesPerSecond; ++frame)
		{
			DrawStressFrame(panel);
		}

		CHECK(std::fabs(panel.m_OrbitAngle - start - RADIANS_PER_SECOND) < TOLERANCE);
		ed::DestroyStressPanel(panel);
	}
}

TEST_CASE("StressPanelWithRunOffShowsTheNumbersOfTheNewPicture")
{
	constexpr u32 FIRST_VISIBLE_COUNT = 123;
	constexpr u32 NEXT_VISIBLE_COUNT = 456;
	const HeadlessUI headless;
	jobs::JobSystem jobSystem(0);
	ed::StressPanel panel;
	panel.m_Context = { .m_Jobs = &jobSystem };
	panel.m_DisplayMode = 1;
	panel.m_TextureId = 1;
	panel.m_PictureStats.m_InstancesVisible = FIRST_VISIBLE_COUNT;

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawStressFrame(panel);
	}

	REQUIRE(panel.m_Stats.m_InstancesVisible == FIRST_VISIBLE_COUNT);

	// Run is off and the host draws the picture again (another size, another culling choice)
	panel.m_IsRunning = false;
	panel.m_PictureStats.m_InstancesVisible = NEXT_VISIBLE_COUNT;
	const u32 frameCount = panel.m_FrameCount;
	DrawStressFrame(panel);
	CHECK(panel.m_Stats.m_InstancesVisible == NEXT_VISIBLE_COUNT);
	CHECK(std::strstr(panel.m_OverlayText, "visible 456") != nullptr);
	CHECK(panel.m_FrameCount == frameCount); // no frame of the timeline
	ed::DestroyStressPanel(panel);
}

TEST_CASE("StressPanelCullsOnceForTheMapAfterThe3DPictureLeftItsDrawStreamStale")
{
	const HeadlessUI headless;
	jobs::JobSystem jobSystem(0);
	ed::StressPanel panel;
	panel.m_Context = { .m_Jobs = &jobSystem };
	panel.m_DisplayMode = 1;

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawStressFrame(panel);
	}

	// the 3D picture is shown and Run is off: the CPU cull is skipped, so the draw stream no longer matches the camera
	panel.m_IsRunning = false;
	panel.m_TextureId = 1;
	DrawStressFrame(panel);
	CHECK(panel.m_IsDrawStreamStale);
	panel.m_DrawStream.m_InstanceRows.clear();

	// back to the Map with Run still off: one cull refreshes the rows
	panel.m_DisplayMode = 0;
	panel.m_TextureId = 0;
	DrawStressFrame(panel);
	CHECK_FALSE(panel.m_IsDrawStreamStale);
	CHECK(panel.m_DrawStream.m_InstanceRows.size() > 0);
	ed::DestroyStressPanel(panel);
}

TEST_CASE("CommandPaletteQueryMatchesEveryWordInAnyOrderIgnoringCase")
{
	CHECK(ed::MatchesCommandQuery("View: Toggle Performance HUD", "perf hud"));
	CHECK(ed::MatchesCommandQuery("View: Toggle Performance HUD", "HUD   toggle"));
	CHECK(ed::MatchesCommandQuery("View: Toggle Performance HUD", ""));
	CHECK(ed::MatchesCommandQuery("View: Toggle Performance HUD", "  "));
	CHECK_FALSE(ed::MatchesCommandQuery("View: Toggle Performance HUD", "perf grid"));
	CHECK_FALSE(ed::MatchesCommandQuery("Edit: Undo", "perf hud"));
}

TEST_CASE("TheCommandPaletteRunsTheWholeNameBeforeALongerMatch")
{
	CHECK(ed::IsWholeCommandName("View: Performance", "view: performance"));
	CHECK(ed::IsWholeCommandName("View: Performance", "performance"));
	CHECK_FALSE(ed::IsWholeCommandName("View: Toggle Performance HUD", "View: Performance"));

	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_PerformancePanel.m_IsHUDVisible = false;
	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;
	std::snprintf(workspace->m_PaletteQuery, sizeof(workspace->m_PaletteQuery), "%s", "View: Performance");
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
	DrawEditorFrame(*workspace);
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
	DrawEditorFrame(*workspace);

	// "View: Toggle Performance HUD" is listed first and holds both words
	CHECK_FALSE(workspace->m_IsPaletteOpen);
	CHECK_FALSE(workspace->m_PerformancePanel.m_IsHUDVisible);
}

namespace
{
	void TapEditorKey(ed::Workspace& workspace, ImGuiKey key)
	{
		ImGui::GetIO().AddKeyEvent(key, true);
		DrawEditorFrame(workspace);
		ImGui::GetIO().AddKeyEvent(key, false);
		DrawEditorFrame(workspace);
	}

	void OpenNodeSearch(ed::Workspace& workspace, const char* query)
	{
		workspace.m_IsSearchOpen = true;
		workspace.m_WasSearchJustOpened = true;
		std::snprintf(workspace.m_SearchQuery, sizeof(workspace.m_SearchQuery), "%s", query);
		DrawEditorFrame(workspace);
		DrawEditorFrame(workspace);
		DrawEditorFrame(workspace);
	}
} // namespace

TEST_CASE("TheEnterOfTheNumberPadChoosesInTheSearchAndInTheCommandPalette")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	OpenNodeSearch(*workspace, "mix");
	REQUIRE(!workspace->m_SearchHits.empty());
	TapEditorKey(*workspace, ImGuiKey_KeypadEnter);
	CHECK_FALSE(workspace->m_IsSearchOpen);
	CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCount + 1);

	workspace->m_IsPreferencesOpen = false;
	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;
	std::snprintf(workspace->m_PaletteQuery, sizeof(workspace->m_PaletteQuery), "%s", "preferences");
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	TapEditorKey(*workspace, ImGuiKey_KeypadEnter);
	CHECK_FALSE(workspace->m_IsPaletteOpen);
	CHECK(workspace->m_IsPreferencesOpen);
}

// Shift+A works with the keyboard on the Graph, wherever the pointer rests: the new node must not land beside the view.
TEST_CASE("ANodeAskedForWithThePointerOffTheGraphComesIntoView")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	const ui::CanvasState& canvas = workspace->m_Canvas;
	ImGui::SetWindowFocus("Graph");
	ImGui::GetIO().AddMousePosEvent(canvas.m_ScreenOrigin.x * 0.5f, canvas.m_ScreenOrigin.y + canvas.m_ScreenSize.y * 0.5f);
	DrawEditorFrame(*workspace);
	REQUIRE(canvas.m_ScreenOrigin.x > 1.0f); // the Library is left of the Graph

	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
	TapEditorKey(*workspace, ImGuiKey_A);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
	DrawEditorFrame(*workspace);
	REQUIRE(workspace->m_IsSearchOpen);

	const ui::Rect visible = ui::VisibleWorldRect(canvas.m_View, canvas.m_ScreenSize);
	CHECK(ui::ContainsPoint(visible, workspace->m_SearchWorldPosition));
}

// The canvas under the pointer takes the letter keys as soon as no text field has the keyboard.
TEST_CASE("AnEnterThatFindsNothingKeepsTheKeyboardInTheSearch")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "stress");
	const ui::CanvasState& canvas = workspace->m_Canvas;
	const ui::Vec2 pointer = canvas.m_ScreenOrigin + canvas.m_ScreenSize * 0.5f;
	ImGui::GetIO().AddMousePosEvent(pointer.x, pointer.y);
	DrawEditorFrame(*workspace);
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	REQUIRE(nodeCount > 0);
	workspace->m_Canvas.m_IsNodeSelected.Set(0);
	OpenNodeSearch(*workspace, "no node has this name");
	REQUIRE(workspace->m_SearchHits.empty());
	REQUIRE(ImGui::GetIO().WantTextInput);
	TapEditorKey(*workspace, ImGuiKey_Enter);
	CHECK(workspace->m_IsSearchOpen);
	DrawEditorFrame(*workspace); // ImGui gives the field back in the frame after Enter and reports it one frame later
	CHECK(ImGui::GetIO().WantTextInput);
	TapEditorKey(*workspace, ImGuiKey_X);
	CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCount);
}

// A click on the popup's own padding lets go of the field: the field takes the keyboard back, or X deletes the selection.
TEST_CASE("AClickInTheSearchOrThePaletteGivesTheKeyboardBackToTheField")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "stress");
	const ui::CanvasState& canvas = workspace->m_Canvas;
	const ui::Vec2 pointer = canvas.m_ScreenOrigin + canvas.m_ScreenSize * 0.5f;
	ImGuiIO& io = ImGui::GetIO();
	io.AddMousePosEvent(pointer.x, pointer.y);
	DrawEditorFrame(*workspace);
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	REQUIRE(nodeCount > 0);
	workspace->m_Canvas.m_IsNodeSelected.Set(0);

	// clicks the padding of the open popup, puts the pointer back on the graph beside it and types X
	const auto clickThenType = [&](const char* windowName)
	{
		const ImGuiWindow* const popup = ImGui::FindWindowByName(windowName);
		REQUIRE(popup != nullptr);
		io.AddMousePosEvent(popup->Pos.x + 2.0f, popup->Pos.y + 2.0f);
		DrawEditorFrame(*workspace);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		DrawEditorFrame(*workspace);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		DrawEditorFrame(*workspace);
		const ImVec2 beside(canvas.m_ScreenOrigin.x + 8.0f, canvas.m_ScreenOrigin.y + 8.0f);
		REQUIRE(!popup->Rect().Contains(beside));
		io.AddMousePosEvent(beside.x, beside.y);
		DrawEditorFrame(*workspace);
		DrawEditorFrame(*workspace);
		CHECK(io.WantTextInput);
		TapEditorKey(*workspace, ImGuiKey_X);
		CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCount);
	};

	OpenNodeSearch(*workspace, "no node has this name");
	clickThenType("##add_node_search");
	CHECK(workspace->m_IsSearchOpen);
	TapEditorKey(*workspace, ImGuiKey_Escape);
	DrawEditorFrame(*workspace);
	REQUIRE(!workspace->m_IsSearchOpen);

	workspace->m_Canvas.m_IsNodeSelected.Set(0);
	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	clickThenType("##command_palette");
	CHECK(workspace->m_IsPaletteOpen);
}

// Up and Down choose a result while the field keeps the letters: without it, X would delete the selected node.
TEST_CASE("AnArrowKeyInTheSearchOrThePaletteKeepsTheKeyboardInTheTextField")
{
	const HeadlessUI headless;
	ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard; // as the editor's host does
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "stress");
	OpenNodeSearch(*workspace, "mi");
	REQUIRE(workspace->m_SearchHits.size() > 1);
	TapEditorKey(*workspace, ImGuiKey_DownArrow);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_SearchIndex == 1);
	CHECK(ImGui::GetIO().WantTextInput);
	TapEditorKey(*workspace, ImGuiKey_Tab);
	DrawEditorFrame(*workspace);
	CHECK(ImGui::GetIO().WantTextInput);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
	TapEditorKey(*workspace, ImGuiKey_Tab);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
	DrawEditorFrame(*workspace);
	CHECK(ImGui::GetIO().WantTextInput);
	TapEditorKey(*workspace, ImGuiKey_Escape);

	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	REQUIRE(workspace->m_PaletteHits.size() > 1);
	TapEditorKey(*workspace, ImGuiKey_DownArrow);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_PaletteIndex == 1);
	CHECK(ImGui::GetIO().WantTextInput);
}

TEST_CASE("ANodeAddedTwiceAtOnePlaceDoesNotHideTheFirst")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();

	for (u32 added = 0; added < 2; ++added)
	{
		OpenNodeSearch(*workspace, "mix");
		TapEditorKey(*workspace, ImGuiKey_Enter);
	}

	const ui::GraphView view = workspace->m_Document->View();
	REQUIRE(view.m_Nodes.size() == nodeCount + 2);
	const core::Vec2 first = view.m_Nodes[nodeCount].m_Position;
	const core::Vec2 second = view.m_Nodes[nodeCount + 1].m_Position;
	CHECK(first.x != second.x);
}

TEST_CASE("PreferencesComeBackWhenTheirWindowWasCollapsed")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_IsPreferencesOpen = true;
	DrawEditorFrame(*workspace);
	const ImGuiWindow* preferences = ImGui::FindWindowByName("Preferences");
	REQUIRE(preferences != nullptr);
	ImGui::SetWindowCollapsed("Preferences", true);
	DrawEditorFrame(*workspace);
	REQUIRE(preferences->Collapsed);

	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;
	std::snprintf(workspace->m_PaletteQuery, sizeof(workspace->m_PaletteQuery), "%s", "preferences");
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	TapEditorKey(*workspace, ImGuiKey_Enter);
	DrawEditorFrame(*workspace);
	CHECK_FALSE(preferences->Collapsed);
	CHECK(ImGui::GetCurrentContext()->NavWindow == preferences);
}

TEST_CASE("ANodeAskedForWithThePointerOnTheMinimapComesOutFromUnderIt")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	const ui::CanvasState& canvas = workspace->m_Canvas;
	REQUIRE(workspace->m_CanvasOptions.m_ShowMinimap);
	constexpr f32 INSIDE_MINIMAP = 40.0f; // from the bottom right corner of the canvas
	const ui::Vec2 pointer = canvas.m_ScreenOrigin + canvas.m_ScreenSize - ui::Vec2{ .x = INSIDE_MINIMAP, .y = INSIDE_MINIMAP };
	ImGui::GetIO().AddMousePosEvent(pointer.x, pointer.y);
	DrawEditorFrame(*workspace);

	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
	TapEditorKey(*workspace, ImGuiKey_A);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
	DrawEditorFrame(*workspace);
	REQUIRE(workspace->m_IsSearchOpen);
	const ui::Vec2 asked = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, workspace->m_SearchWorldPosition);
	CHECK(asked.x < pointer.x - INSIDE_MINIMAP);
}

// The keys of the graph follow the pointer, and the undo key follows the keyboard focus: the key takes the focus along, or
// Ctrl+Z would undo an edit of the Outliner and leave the graph as it is.
TEST_CASE("AGraphKeyWithTheKeyboardInTheOutlinerIsTakenBackByTheNextUndo")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	const ui::CanvasState& canvas = workspace->m_Canvas;
	const ui::Vec2 pointer = canvas.m_ScreenOrigin + canvas.m_ScreenSize * 0.5f;
	ImGui::GetIO().AddMousePosEvent(pointer.x, pointer.y);
	ImGui::SetWindowFocus("Outliner");
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	REQUIRE(nodeCount > 1);
	ui::ClearSelection(workspace->m_Canvas);
	workspace->m_Canvas.m_IsNodeSelected.Set(0);
	TapEditorKey(*workspace, ImGuiKey_X);
	REQUIRE(workspace->m_Document->View().m_Nodes.size() == nodeCount - 1);

	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	TapEditorKey(*workspace, ImGuiKey_Z);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCount);
}

// The same for a change by a command: a menu or the palette gives the keyboard back to the panel that had it before.
TEST_CASE("AGraphCommandWithTheKeyboardInTheOutlinerIsTakenBackByTheNextUndo")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	ImGui::SetWindowFocus("Outliner");
	DrawEditorFrame(*workspace);
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	ui::ClearSelection(workspace->m_Canvas);
	workspace->m_Canvas.m_IsNodeSelected.Set(0);

	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;
	std::snprintf(workspace->m_PaletteQuery, sizeof(workspace->m_PaletteQuery), "%s", "duplicate");
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	TapEditorKey(*workspace, ImGuiKey_Enter);
	DrawEditorFrame(*workspace);
	REQUIRE(workspace->m_Document->View().m_Nodes.size() == nodeCount + 1);

	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	TapEditorKey(*workspace, ImGuiKey_Z);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCount);
}

TEST_CASE("AnUndoOrSelectAllPickedInThePaletteTakesTheKeyboardToTheGraph")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	ed::IDocument& document = *workspace->m_Document;
	const std::size_t nodeCount = document.View().m_Nodes.size();
	document.AddNode(0, { .x = 0.0f, .y = 0.0f });
	document.AddNode(0, { .x = 300.0f, .y = 0.0f });
	const auto pickInPalette = [&](const char* query)
	{
		ImGui::SetWindowFocus("Outliner");
		DrawEditorFrame(*workspace);
		workspace->m_IsPaletteOpen = true;
		workspace->m_WasPaletteJustOpened = true;
		std::snprintf(workspace->m_PaletteQuery, sizeof(workspace->m_PaletteQuery), "%s", query);
		DrawEditorFrame(*workspace);
		DrawEditorFrame(*workspace);
		TapEditorKey(*workspace, ImGuiKey_Enter);
		DrawEditorFrame(*workspace);
	};

	pickInPalette("undo");
	REQUIRE(document.View().m_Nodes.size() == nodeCount + 1);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	TapEditorKey(*workspace, ImGuiKey_Z);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
	CHECK(document.View().m_Nodes.size() == nodeCount);

	pickInPalette("select all");
	TapEditorKey(*workspace, ImGuiKey_Delete);
	DrawEditorFrame(*workspace);
	CHECK(document.View().m_Nodes.size() < nodeCount);
}

namespace
{
	// Clicks a control by its name in the widget table; the workspace must have a probe, which switches the table on.
	void ClickNamedWidget(ed::Workspace& workspace, const char* name)
	{
		const ui::WidgetRow* row = ui::FindWidgetRow(workspace.m_Widgets, name);
		INFO(name);
		REQUIRE(row != nullptr);
		const ui::Vec2 center = ui::RectCenter(row->m_Rect);
		auto frame = [&]
		{
			DrawEditorFrame(workspace);
		};

		ClickAt(frame, ImVec2(center.x, center.y));
	}
} // namespace

TEST_CASE("PerformanceComesBackFromTheViewMenuWhenItsWindowWasCollapsed")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	workspace->m_Probe = probe.get();
	const ImGuiWindow* performance = ImGui::FindWindowByName("Performance");
	REQUIRE(performance != nullptr);
	ImGui::DockContextProcessUndockWindow(ImGui::GetCurrentContext(), ImGui::FindWindowByName("Performance"));
	DrawEditorFrame(*workspace);
	ImGui::SetWindowCollapsed("Performance", true);
	DrawEditorFrame(*workspace);
	REQUIRE(performance->Collapsed);

	ClickNamedWidget(*workspace, "Workspace/BeginMenu/View");
	ClickNamedWidget(*workspace, "Workspace/MenuItem/Performance");
	CHECK_FALSE(performance->Collapsed);
	workspace->m_Probe = nullptr;
}

// One question follows the other in the same place: the second click of a double click must not answer the next one.
TEST_CASE("ADoubleClickOnDiscardAnswersOneRecoveryQuestion")
{
	constexpr f32 QUICK_SECONDS_PER_FRAME = 1.0f / 60.0f;
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::RecoveryOffer offer;
	offer.m_AutosavePath = "first.autosave";
	offer.m_DocumentPath = "first.prismlab";
	workspace->m_Autosave.m_RecoveryOffers.push_back(offer);
	offer.m_AutosavePath = "second.autosave";
	offer.m_DocumentPath = "other.prismlab";
	workspace->m_Autosave.m_RecoveryOffers.push_back(offer);
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	workspace->m_Probe = probe.get();

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	ImGui::GetIO().DeltaTime = QUICK_SECONDS_PER_FRAME;
	const ui::WidgetRow* discard = ui::FindWidgetRow(workspace->m_Widgets, "Workspace/Button/Discard");
	REQUIRE(discard != nullptr);
	const ui::Vec2 center = ui::RectCenter(discard->m_Rect);
	auto frame = [&]
	{
		DrawEditorFrame(*workspace);
	};

	ClickAt(frame, ImVec2(center.x, center.y));
	REQUIRE(workspace->m_Autosave.m_RecoveryOffers.size() == 1);
	ClickAt(frame, ImVec2(center.x, center.y));
	CHECK(workspace->m_Autosave.m_RecoveryOffers.size() == 1);
	workspace->m_Probe = nullptr;
}

// A question grows with its text up to the size of the main window; a longer line would lose its end, the file's name.
TEST_CASE("AQuestionAboutAFileShowsTheWholePath")
{
	constexpr u32 PATH_LENGTH = 240;
	const std::string path = "C:/" + std::string(PATH_LENGTH, 'a') + "/scene.json";
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");

	const auto isTextCut = [&](const char* title)
	{
		for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
		{
			DrawEditorFrame(*workspace);
		}

		const ImGuiWindow* const window = ImGui::FindWindowByName(title);
		REQUIRE(window != nullptr);
		REQUIRE(window->Active);

		return window->ContentSize.x > window->InnerRect.GetWidth();
	};

	workspace->m_DocumentPath = path;
	workspace->m_IsOverwriteQuestionOpen = true;
	CHECK_FALSE(isTextCut("File changed"));
	ed::AnswerOverwriteQuestion(*workspace, ed::OverwriteAnswer::CANCEL);
	DrawEditorFrame(*workspace);

	std::snprintf(workspace->m_OutlinerPanel.m_ScenePath, sizeof(workspace->m_OutlinerPanel.m_ScenePath), "%s", path.c_str());
	workspace->m_OutlinerPanel.m_HasUnsavedEdits = true;
	workspace->m_PendingDiscard = ed::DiscardAction::QUIT;
	CHECK_FALSE(isTextCut("Unsaved changes"));
	ed::AnswerDiscardQuestion(*workspace, ed::DiscardAnswer::CANCEL);
	DrawEditorFrame(*workspace);

	ed::RecoveryOffer offer;
	offer.m_DocumentPath = path;
	workspace->m_Autosave.m_RecoveryOffers.push_back(offer);
	CHECK_FALSE(isTextCut("Recover last session"));
}

TEST_CASE("AnEmptySceneFileFieldAsksForAName")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::OutlinerPanel& outliner = workspace->m_OutlinerPanel;
	outliner.m_ScenePath[0] = '\0';
	CHECK_FALSE(ed::OutlinerSave(outliner));
	CHECK(Contains(outliner.m_Status, "type a file name"));
	CHECK_FALSE(ed::OutlinerLoad(outliner));
	CHECK(Contains(outliner.m_Status, "type a file name"));

	outliner.m_HasUnsavedEdits = true;
	workspace->m_PendingDiscard = ed::DiscardAction::QUIT;
	const std::string text = ReadEditorText(*workspace, "Unsaved changes");
	REQUIRE(Contains(text, "The Outliner scene has unsaved changes."));
	CHECK(Contains(text, "The scene has no file name"));
	CHECK_FALSE(Contains(text, "Save writes the scene to"));
}

TEST_CASE("TheUnsavedChangesQuestionSaysWhyADemoGraphCannotBeSaved")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "stress");
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });
	REQUIRE(!ed::CanSaveDocument(*workspace));
	REQUIRE(workspace->m_Document->IsModified());
	workspace->m_PendingDiscard = ed::DiscardAction::QUIT; // a scripted run never asks by itself

	const std::string text = ReadEditorText(*workspace, "Unsaved changes");
	REQUIRE(Contains(text, "The open document has unsaved changes."));
	CHECK(Contains(text, "Only a material graph can be saved"));
	CHECK_FALSE(Contains(text, "Save before the editor closes?"));
}

// The text at the right edge of a bar ends inside the window while there is room. In a window too narrow for both sides it
// keeps to the right of the left side and runs out of the window, instead of being drawn over the left side.
TEST_CASE("TheTextsOfTheMenuBarAndTheStatusBarDoNotOverlapInANarrowWindow")
{
	constexpr f32 NARROW_WIDTH = 400.0f; // under the width of the menus and the compile status together
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::WidgetProbe probe;
	workspace->m_Probe = &probe; // records the widgets

	const auto contentRight = [](const char* title)
	{
		const ImGuiWindow* const window = ImGui::FindWindowByName(title);
		REQUIRE(window != nullptr);

		return std::max(window->DC.CursorMaxPos.x, window->DC.IdealMaxPos.x);
	};

	DrawEditorFrame(*workspace);
	CHECK(contentRight("##MainMenuBar") <= DISPLAY_WIDTH);
	CHECK(contentRight("##statusbar") <= DISPLAY_WIDTH);

	ImGui::GetIO().DisplaySize.x = NARROW_WIDTH;

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ui::WidgetRow* const help = ui::FindWidgetRow(workspace->m_Widgets, "Workspace/BeginMenu/Help");
	REQUIRE(help != nullptr);
	CHECK(contentRight("##MainMenuBar") > std::max(NARROW_WIDTH, help->m_Rect.max.x));
	CHECK(contentRight("##statusbar") > NARROW_WIDTH);
	workspace->m_Probe = nullptr;
}

TEST_CASE("TheShortcutsComeToTheFrontWhenAnotherWindowCoversThem")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	TapEditorKey(*workspace, ImGuiKey_F1);
	REQUIRE(workspace->m_IsShortcutsWindowOpen);
	const ImGuiWindow* shortcuts = ImGui::GetCurrentContext()->NavWindow;
	workspace->m_IsPreferencesOpen = true;
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	REQUIRE(ImGui::GetCurrentContext()->NavWindow != shortcuts);
	TapEditorKey(*workspace, ImGuiKey_F1);
	REQUIRE(workspace->m_IsShortcutsWindowOpen);
	CHECK(ImGui::GetCurrentContext()->NavWindow == shortcuts);
}

// Space holds a number for the arrow keys, as the button of the mouse holds it for a drag: one step until it is let go.
TEST_CASE("ANumberChangedWithTheArrowKeysIsOneUndoStep")
{
	constexpr u32 HELD_FRAMES = 8;
	const HeadlessUI headless;
	ImGuiIO& io = ImGui::GetIO();
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard; // as the editor's host does
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::IDocument& document = *workspace->m_Document;
	const u32 node = document.AddNode(ed::FindNodeType("Mix Color"), {});
	REQUIRE(node != ui::INVALID_INDEX);
	workspace->m_Canvas.m_IsNodeSelected.Resize(static_cast<u32>(document.View().m_Nodes.size()));
	workspace->m_Canvas.m_IsNodeSelected.Set(node);
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	workspace->m_Probe = probe.get();
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	const ui::WidgetRow* row = ui::FindWidgetRow(workspace->m_Widgets, "Workspace/DragFloat/##f");
	REQUIRE(row != nullptr);
	const ui::Vec2 center = ui::RectCenter(row->m_Rect);
	io.AddMousePosEvent(center.x, center.y);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	const ImGuiID number = ImGui::GetCurrentContext()->HoveredId;
	REQUIRE(number != 0);

	const u32 before = undo::StepCount(*document.History());

	for (u32 change = 1; change <= 2; ++change)
	{
		ImGui::ActivateItemByID(number); // what Space does to the item the keyboard is on
		DrawEditorFrame(*workspace);
		DrawEditorFrame(*workspace);
		REQUIRE(ImGui::GetActiveID() == number);
		io.AddKeyEvent(ImGuiKey_LeftArrow, true);

		for (u32 frame = 0; frame < HELD_FRAMES; ++frame)
		{
			DrawEditorFrame(*workspace);
		}

		io.AddKeyEvent(ImGuiKey_LeftArrow, false);
		DrawEditorFrame(*workspace);
		ImGui::ClearActiveID();
		DrawEditorFrame(*workspace);
		CAPTURE(change);
		CHECK(undo::StepCount(*document.History()) == before + change);
	}

	workspace->m_Probe = nullptr;
}

namespace
{
	// The middle of the History row of step `step`, whose window lies at `rows`.
	ImVec2 HistoryRowCenter(const ImGuiWindow& rows, const undo::UndoHistory& history, u32 step)
	{
		const f32 rowsAbove = static_cast<f32>(undo::StepCount(history) - 1 - step); // the newest step is the first row

		return ImVec2
		(
			rows.Pos.x + rows.Size.x * ROW_CLICK_FRACTION,
			rows.Pos.y + (rowsAbove + 0.5f) * ImGui::GetTextLineHeightWithSpacing()
		);
	}

	enum class HistoryPressType
	{
		CLICK_ON_OLDER_ROW,
		CLICK_ON_CURRENT_ROW,
		// the release comes from a long press or a second finger, which puts the mouse off the screen first
		TAKEN_BACK,
	};

	// Types a number without Enter and presses a History row. The press takes the keyboard out of the number field, which records
	// the number as a new step: every row moves down by one before the button comes up.
	void RunPressOnAHistoryRowAfterATypedNumber(HistoryPressType press)
	{
		constexpr u32 ADDED_NODES = 4;
		constexpr u32 CLICKED_STEP = 2;
		const HeadlessUI headless;
		ImGuiIO& io = ImGui::GetIO();
		const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
		StartWorkspace(*workspace, "empty");
		ed::IDocument& document = *workspace->m_Document;

		for (u32 added = 0; added < ADDED_NODES; ++added)
		{
			REQUIRE
			(
				document.AddNode(ed::FindNodeType("Mix Color"), { .x = 300.0f * static_cast<f32>(added) }) != ui::INVALID_INDEX
			);
		}

		const undo::UndoHistory& history = *document.History();
		REQUIRE(undo::StepCount(history) == ADDED_NODES + 1);
		workspace->m_Canvas.m_IsNodeSelected.Resize(static_cast<u32>(document.View().m_Nodes.size()));
		workspace->m_Canvas.m_IsNodeSelected.Set(0);
		const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
		workspace->m_Probe = probe.get();
		auto frame = [&]
		{
			DrawEditorFrame(*workspace);
		};

		ImGui::SetWindowFocus("History");
		frame();
		frame();

		// Ctrl+click into the number, type, and leave the field without Enter
		const ui::WidgetRow* number = ui::FindWidgetRow(workspace->m_Widgets, "Workspace/DragFloat/##f");
		REQUIRE(number != nullptr);
		const ui::Vec2 center = ui::RectCenter(number->m_Rect);
		io.AddKeyEvent(ImGuiMod_Ctrl, true);
		frame();
		ClickAt(frame, ImVec2(center.x, center.y));
		io.AddKeyEvent(ImGuiMod_Ctrl, false);
		frame();
		io.AddInputCharactersUTF8("0.125");
		frame();
		REQUIRE(io.WantTextInput);
		REQUIRE(undo::StepCount(history) == ADDED_NODES + 1);

		const ImGuiWindow* rows = FindWindowByPrefix("History/##history_rows");
		REQUIRE(rows != nullptr);

		if (press == HistoryPressType::CLICK_ON_CURRENT_ROW)
		{
			ClickAt(frame, HistoryRowCenter(*rows, history, ADDED_NODES));
			CHECK(undo::StepCount(history) == ADDED_NODES + 2);
			CHECK(history.m_Current == ADDED_NODES + 1); // the step of the number
			workspace->m_Probe = nullptr;

			return;
		}

		if (press == HistoryPressType::TAKEN_BACK)
		{
			const ImVec2 pressed = HistoryRowCenter(*rows, history, CLICKED_STEP);
			io.AddMousePosEvent(pressed.x, pressed.y);
			frame();
			io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
			frame();
			frame();
			io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
			io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
			frame();
			frame();
			CHECK(undo::StepCount(history) == ADDED_NODES + 2);
			CHECK(history.m_Current == ADDED_NODES + 1); // the step of the number
			workspace->m_Probe = nullptr;

			return;
		}

		ClickAt(frame, HistoryRowCenter(*rows, history, CLICKED_STEP));
		CHECK(undo::StepCount(history) == ADDED_NODES + 2); // the number is kept as a step of its own
		CHECK(history.m_Current == CLICKED_STEP);
		CHECK(document.View().m_Nodes.size() == CLICKED_STEP);

		// a press that is dragged off its row is still no click
		const ImVec2 from = HistoryRowCenter(*rows, history, CLICKED_STEP + 1);
		DragFromTo(frame, from, HistoryRowCenter(*rows, history, CLICKED_STEP - 1));
		CHECK(history.m_Current == CLICKED_STEP);
		workspace->m_Probe = nullptr;
	}
} // namespace

TEST_CASE("AClickOnAHistoryRowAfterATypedNumberGoesToThatRow")
{
	RunPressOnAHistoryRowAfterATypedNumber(HistoryPressType::CLICK_ON_OLDER_ROW);
}

TEST_CASE("AClickOnTheCurrentHistoryRowAfterATypedNumberKeepsTheNumber")
{
	RunPressOnAHistoryRowAfterATypedNumber(HistoryPressType::CLICK_ON_CURRENT_ROW);
}

TEST_CASE("APressOnAHistoryRowThatIsTakenBackAfterATypedNumberIsNoClick")
{
	RunPressOnAHistoryRowAfterATypedNumber(HistoryPressType::TAKEN_BACK);
}

namespace
{
	// Adds a node and selects it, so the Inspector shows it.
	u32 AddSelectedNode(ed::Workspace& workspace, const char* typeName)
	{
		ed::IDocument& document = *workspace.m_Document;
		const u32 node = document.AddNode(ed::FindNodeType(typeName), {});
		REQUIRE(node != ui::INVALID_INDEX);
		workspace.m_Canvas.m_IsNodeSelected.Resize(static_cast<u32>(document.View().m_Nodes.size()));
		workspace.m_Canvas.m_IsNodeSelected.Set(node);

		return node;
	}

	u32 CountOf(const std::string& text, const std::string& word)
	{
		u32 count = 0;

		for (std::size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + 1))
		{
			++count;
		}

		return count;
	}
} // namespace

// A search opens the categories it finds something in, and only while it is typed.
TEST_CASE("ALibraryCategoryThatWasClosedIsClosedAgainAfterASearch")
{
	constexpr const char* ROW_NAME = "Workspace/Selectable/##kind/Mix Color";
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	workspace->m_Probe = probe.get();
	auto frame = [&]
	{
		DrawEditorFrame(*workspace);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	REQUIRE(ui::FindWidgetRow(workspace->m_Widgets, ROW_NAME) != nullptr);
	const u32 type = ed::FindNodeType("Mix Color");
	const ui::NodeCategory category = workspace->m_Document->NodeTypes()[type].m_Category;
	const std::string headerName = std::string("Workspace/TreeNodeEx/") + ui::NodeCategoryName(category);
	const ui::WidgetRow* const header = ui::FindWidgetRow(workspace->m_Widgets, headerName);
	REQUIRE(header != nullptr);
	REQUIRE(header->m_IsVisible);
	const ui::Vec2 center = ui::RectCenter(header->m_Rect);
	ClickAt(frame, ImVec2(center.x, center.y));
	REQUIRE(ui::FindWidgetRow(workspace->m_Widgets, ROW_NAME) == nullptr);

	std::snprintf(workspace->m_LibraryFilter, sizeof(workspace->m_LibraryFilter), "mix");
	frame();
	frame();
	CHECK(ui::FindWidgetRow(workspace->m_Widgets, ROW_NAME) != nullptr);
	workspace->m_LibraryFilter[0] = '\0';
	frame();
	frame();
	CHECK(ui::FindWidgetRow(workspace->m_Widgets, ROW_NAME) == nullptr);
	workspace->m_Probe = nullptr;
}

// The card shows 0.0004 for this input, so the Inspector may not say 0.000.
TEST_CASE("TheInspectorShowsSmallNumbersAsTheCardDoes")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::IDocument& document = *workspace->m_Document;
	const u32 node = AddSelectedNode(*workspace, "Mix Color");
	const ui::NodeRow row = document.View().m_Nodes[node];
	u32 number = ui::INVALID_INDEX;

	for (u32 input = 0; input < row.m_InputCount; ++input)
	{
		const u32 socket = row.m_FirstSocket + row.m_OutputCount + input;

		if (document.View().m_Sockets[socket].m_Type == ui::SocketType::FLOAT)
		{
			number = socket;
		}
	}

	REQUIRE(number != ui::INVALID_INDEX);
	document.SetSocketValue(number, 0.0004f);
	DrawEditorFrame(*workspace);
	CHECK(Contains(ReadEditorText(*workspace, "Inspector"), "0.0004"));
	document.SetSocketValue(number, 0.25f);
	DrawEditorFrame(*workspace);
	CHECK(Contains(ReadEditorText(*workspace, "Inspector"), "0.250"));
	document.SetSocketValue(number, 0.02500001f); // what a drag on the card leaves of 0.025
	DrawEditorFrame(*workspace);
	const std::string dragged = ReadEditorText(*workspace, "Inspector");
	CHECK(Contains(dragged, "0.025"));
	CHECK(!Contains(dragged, "0.02500001"));
}

// The fields of a reflected struct: a model in the wrong unit has a scale such as 0.0001.
TEST_CASE("TheOutlinerShowsASmallScale")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::OutlinerPanel& outliner = workspace->m_OutlinerPanel;
	const scene::NodeHandle node = scene::CreateNode
	(
		outliner.m_Scene,
		{
			.m_Name = "box",
			.m_Local =
			{
				.m_Scale = { 0.0001f, 1.0f, 1.0f },
			},
		}
	);

	ed::OutlinerSelect(outliner, node, false);
	DrawEditorFrame(*workspace);
	CHECK(Contains(ReadEditorText(*workspace, "Outliner"), "0.0001"));
}

// With a large interface the names of the inputs do not fit beside their controls: they end in "..." and show whole on a hover.
// That is no explanation of a control, so View > Tooltips does not hide it.
TEST_CASE("AnInputNameThatDoesNotFitInTheInspectorIsShownWholeAsATooltip")
{
	constexpr f32 LARGE_SCALE = 3.0f;
	constexpr f32 TEXT_OFFSET = 30.0f; // right of the socket's dot and the space after it, at scale 1
	constexpr std::size_t LONG_NAME = 9;
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_ShowTooltips = false;
	ui::ApplyScaledStyle(ui::GetCurrentContext(), ImGui::GetStyle(), LARGE_SCALE);
	const u32 node = AddSelectedNode(*workspace, "Principled BSDF");
	DrawEditorFrame(*workspace);
	const std::string before = ReadEditorText(*workspace, "Inspector");
	const ImGuiWindow* inspector = FindWindowByPrefix("Inspector");
	REQUIRE(inspector != nullptr);
	const ui::NodeRow row = workspace->m_Document->View().m_Nodes[node];
	bool isNameShown = false;

	for (f32 y = inspector->InnerRect.Min.y; y < inspector->InnerRect.Max.y && !isNameShown; y += SCAN_STEP_Y * LARGE_SCALE)
	{
		ImGui::GetIO().AddMousePosEvent(inspector->WorkRect.Min.x + TEXT_OFFSET * LARGE_SCALE, y);
		DrawEditorFrame(*workspace);
		const std::string hovered = ReadEditorText(*workspace, "Inspector");

		for (u32 input = 0; input < row.m_InputCount; ++input)
		{
			const u32 socket = row.m_FirstSocket + row.m_OutputCount + input;
			const std::string name = workspace->m_Document->View().m_Sockets[socket].m_Name;
			isNameShown = isNameShown || (name.size() >= LONG_NAME && CountOf(hovered, name) > CountOf(before, name));
		}
	}

	CHECK(isNameShown);
	ui::SetTooltipsShown(true); // the switch is one for the process
}

// ---- the Performance panel and HUD ---------------------------------------------------------------------------------------

namespace
{
	constexpr f32 STEADY_FRAME_MS = 10.0f;
	constexpr f32 SLOW_FRAME_MS = 40.0f;
	// one slow frame in ten: p50 stays steady, p95 is the slow one
	constexpr u32 SLOW_FRAME_EVERY = 10;
	constexpr u32 SAMPLE_DRAWS = 42;
	constexpr u64 SAMPLE_TRIANGLES = 1234;
	constexpr u64 SAMPLE_UPLOAD_BYTES = 3 * 1024;

	ed::PerformanceSample MakeSample(f32 frameMs)
	{
		return
		{
			.m_FrameMs = frameMs,
			.m_CpuMs = 3.0f,
			.m_CanvasMs = 1.0f,
			.m_GpuMs = ed::NO_GPU_TIME,
			.m_DrawCount = SAMPLE_DRAWS,
			.m_TriangleCount = SAMPLE_TRIANGLES,
			.m_UploadBytes = SAMPLE_UPLOAD_BYTES,
		};
	}

	// FillHistory of this many frames ends with a readout: every 38 frames (34 of 10 ms and 4 of 40 ms) take 500 ms, one
	// READOUT_INTERVAL_SECONDS. They average 13.16 ms, 76 frames per second.
	constexpr u32 FRAMES_UP_TO_A_READOUT = 4 * 38;
	constexpr u32 STEADY_FRAMES_PER_READOUT = 50; // 50 x STEADY_FRAME_MS = READOUT_INTERVAL_SECONDS

	void FillHistory(ed::PerformancePanel& panel, u32 frames)
	{
		for (u32 i = 0; i < frames; ++i)
		{
			ed::PushPerformanceSample(panel, MakeSample(i % SLOW_FRAME_EVERY == 0 ? SLOW_FRAME_MS : STEADY_FRAME_MS));
		}
	}

	// `sample` has STEADY_FRAME_MS; after a readout, the last of these makes the next one.
	void PushSamplesOfOneReadout(ed::PerformancePanel& panel, const ed::PerformanceSample& sample)
	{
		for (u32 i = 0; i < STEADY_FRAMES_PER_READOUT; ++i)
		{
			ed::PushPerformanceSample(panel, sample);
		}
	}
} // namespace

TEST_CASE("PerformanceHistoryKeeps120FramesWithNearestRankPercentiles")
{
	ed::PerformancePanel panel;
	CHECK(ed::ComputeFrameTimePercentiles(panel).m_P50 == 0.0f);

	// the ring wraps: only the last 120 frames count
	FillHistory(panel, ed::PERFORMANCE_HISTORY_FRAMES + 30);

	CHECK(panel.m_Count == ed::PERFORMANCE_HISTORY_FRAMES);
	const ed::FrameTimePercentiles percentiles = ed::ComputeFrameTimePercentiles(panel);
	CHECK(percentiles.m_P50 == doctest::Approx(STEADY_FRAME_MS));
	CHECK(percentiles.m_P95 == doctest::Approx(SLOW_FRAME_MS));
	CHECK(ed::FRAME_BUDGET_120_FPS_MS == doctest::Approx(8.333f).epsilon(0.001));
	CHECK(ed::FRAME_BUDGET_60_FPS_MS == doctest::Approx(16.667f).epsilon(0.001));
}

TEST_CASE("PerformancePercentilesAreSortedOncePerSampleNotOncePerCall")
{
	ed::PerformancePanel panel;
	FillHistory(panel, ed::PERFORMANCE_HISTORY_FRAMES);
	const ed::FrameTimePercentiles first = ed::ComputeFrameTimePercentiles(panel);
	// made for the current sample count: the next calls (the panel, then the HUD, in the same frame) read the cache
	CHECK(panel.m_PercentilesSerial == panel.m_SampleSerial);
	panel.m_CachedPercentiles.m_P50 = 99.0f; // a marker: a recomputation would overwrite it
	CHECK(ed::ComputeFrameTimePercentiles(panel).m_P50 == 99.0f);
	panel.m_CachedPercentiles = first;

	// a new sample invalidates the cache and the numbers follow it (the readout, which reads them too, is not due)
	panel.m_ReadoutSum = {};
	ed::PushPerformanceSample(panel, MakeSample(SLOW_FRAME_MS));
	CHECK(panel.m_PercentilesSerial != panel.m_SampleSerial);
	CHECK(ed::ComputeFrameTimePercentiles(panel).m_P95 == doctest::Approx(SLOW_FRAME_MS));
	CHECK(panel.m_PercentilesSerial == panel.m_SampleSerial);
}

// Text that changes with every frame cannot be read: it holds still for half a second and then shows the average of that time.
TEST_CASE("TheLiveNumbersHoldStillForHalfASecond")
{
	const HeadlessUI headless;
	ed::PerformancePanel panel;
	auto frame = [&]
	{
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(PANEL_WINDOW_WIDTH, PANEL_WINDOW_HEIGHT));
		ed::DrawPerformancePanel(panel);
	};

	PushSamplesOfOneReadout(panel, MakeSample(STEADY_FRAME_MS));

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawAndReadText(frame);
	}

	const std::string first = DrawAndReadText(frame);
	CHECK(Contains(first, "FPS: 100"));
	CHECK(Contains(first, "CPU ms: 3.00"));

	// 49 frames, 490 ms: the CPU time alternates between 4 and 6 ms, and no text moves
	ed::PerformanceSample sample = MakeSample(STEADY_FRAME_MS);

	for (u32 i = 0; i + 1 < STEADY_FRAMES_PER_READOUT; ++i)
	{
		sample.m_CpuMs = i % 2 == 0 ? 4.0f : 6.0f;
		sample.m_GpuMs = i % 2 == 0 ? 2.0f : ed::NO_GPU_TIME; // a picture every other frame
		ed::PushPerformanceSample(panel, sample);
		CHECK(panel.m_Readout.m_CpuMs == 3.0f);
	}

	CHECK(DrawAndReadText(frame) == first);
	CHECK(panel.m_Count == 2 * STEADY_FRAMES_PER_READOUT - 1); // the sparkline has every frame

	// the 50th frame completes half a second: the average, and the GPU time of the frames that have one
	sample.m_CpuMs = 6.0f;
	sample.m_GpuMs = ed::NO_GPU_TIME;
	ed::PushPerformanceSample(panel, sample);
	const std::string next = DrawAndReadText(frame);
	CHECK(Contains(next, "CPU ms: 5.00"));
	CHECK(Contains(next, "GPU ms: 2.00"));
}

// A picture taken after a few frames, and the first half second on screen, must not show the start-up frame alone.
TEST_CASE("TheLiveNumbersFollowEveryFrameUntilTheFirstHalfSecondIsOver")
{
	ed::PerformancePanel panel;

	// the first frame has no frame before it: its work counts, a frame time does not
	ed::PushPerformanceSample(panel, MakeSample(0.0f));
	CHECK(panel.m_Count == 0);
	CHECK(panel.m_Readout.m_FramesPerSecond == 0.0f);
	CHECK(panel.m_Readout.m_CpuMs == 3.0f);

	ed::PushPerformanceSample(panel, MakeSample(SLOW_FRAME_MS));
	CHECK(panel.m_Readout.m_FramesPerSecond == doctest::Approx(1000.0f / SLOW_FRAME_MS));

	// 40 ms and 3 x 10 ms: 4 frames in 70 ms
	for (u32 i = 0; i < 3; ++i)
	{
		ed::PushPerformanceSample(panel, MakeSample(STEADY_FRAME_MS));
	}

	CHECK(panel.m_Count == 4);
	CHECK(panel.m_Readout.m_FrameMs == doctest::Approx(17.5f));
	CHECK(panel.m_Readout.m_FramesPerSecond == doctest::Approx(4.0f * 1000.0f / 70.0f));
	CHECK_FALSE(panel.m_HasFullReadout);
}

// At rest the editor draws a few frames a second; once it is used again, the next readout must not count the rest any more.
TEST_CASE("TheFramesPerSecondAreRightHalfASecondAfterARest")
{
	constexpr f32 IDLE_FRAME_MS = 250.0f;
	ed::PerformancePanel panel;

	for (u32 i = 0; i < ed::PERFORMANCE_HISTORY_FRAMES; ++i)
	{
		ed::PushPerformanceSample(panel, MakeSample(IDLE_FRAME_MS));
	}

	CHECK(panel.m_Readout.m_FramesPerSecond == doctest::Approx(1000.0f / IDLE_FRAME_MS));
	PushSamplesOfOneReadout(panel, MakeSample(STEADY_FRAME_MS));
	CHECK(panel.m_Readout.m_FramesPerSecond == doctest::Approx(1000.0f / STEADY_FRAME_MS));
	CHECK(panel.m_Readout.m_FrameMs == doctest::Approx(STEADY_FRAME_MS));
}

// A picture is drawn in software: its frame rate would read as the editor's speed.
TEST_CASE("TheStatusBarLeavesTheFrameRateOutOfAPicture")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const std::string onScreen = ReadEditorText(*workspace, "History");
	CHECK(Contains(onScreen, " ms   "));
	CHECK(Contains(onScreen, " fps"));

	workspace->m_ShouldShowFramesPerSecond = false;
	const std::string inPicture = ReadEditorText(*workspace, "History");
	CHECK(Contains(inPicture, "canvas "));
	CHECK_FALSE(Contains(inPicture, " fps"));
}

TEST_CASE("TheStressNumbersHoldStillWhileRunIsOn")
{
	constexpr u32 FIRST_VISIBLE_COUNT = 123;
	constexpr u32 NEXT_VISIBLE_COUNT = 456;
	constexpr f32 QUICK_SECONDS_PER_FRAME = 1.0f / 60.0f;
	const HeadlessUI headless;
	ImGui::GetIO().DeltaTime = QUICK_SECONDS_PER_FRAME; // several frames fit into one readout
	jobs::JobSystem jobSystem(0);
	ed::StressPanel panel;
	panel.m_Context = { .m_Jobs = &jobSystem };
	panel.m_DisplayMode = 1;
	panel.m_TextureId = 1;
	panel.m_PictureStats.m_InstancesVisible = FIRST_VISIBLE_COUNT;
	DrawStressFrame(panel);
	REQUIRE(std::strstr(panel.m_OverlayText, "visible 123") != nullptr);

	const f64 shownSeconds = panel.m_ShownStatsSeconds;
	panel.m_PictureStats.m_InstancesVisible = NEXT_VISIBLE_COUNT;
	DrawStressFrame(panel);
	REQUIRE(ImGui::GetTime() - shownSeconds < ed::READOUT_INTERVAL_SECONDS);
	CHECK(panel.m_Stats.m_InstancesVisible == NEXT_VISIBLE_COUNT); // measured every frame
	CHECK(std::strstr(panel.m_OverlayText, "visible 123") != nullptr); // shown twice a second

	while (ImGui::GetTime() - shownSeconds < ed::READOUT_INTERVAL_SECONDS)
	{
		DrawStressFrame(panel);
	}

	CHECK(std::strstr(panel.m_OverlayText, "visible 456") != nullptr);

	// a picture with another number of instances is another scene: its numbers replace the old ones at once
	panel.m_PictureStats.m_InstancesTotal = NEXT_VISIBLE_COUNT;
	panel.m_PictureStats.m_InstancesVisible = FIRST_VISIBLE_COUNT;
	DrawStressFrame(panel);
	CHECK(std::strstr(panel.m_OverlayText, "visible 123") != nullptr);
	ed::DestroyStressPanel(panel);
}

// With Run off the map stands still, and the texts must be those of the frame it stands at.
TEST_CASE("TheStressMapShowsTheNumbersOfTheFrameRunStoppedAt")
{
	constexpr f32 QUICK_SECONDS_PER_FRAME = 1.0f / 60.0f;
	constexpr f32 STOPPED_CPU_MS = 7.0f;
	const HeadlessUI headless;
	ImGui::GetIO().DeltaTime = QUICK_SECONDS_PER_FRAME;
	jobs::JobSystem jobSystem(0);
	ed::StressPanel panel;
	panel.m_Context = { .m_Jobs = &jobSystem };
	DrawStressFrame(panel);
	DrawStressFrame(panel);
	REQUIRE(panel.m_FrameCount > 0);
	REQUIRE_FALSE(IsStressPictureShown(panel));

	// the last frame before Run went off, not in the texts yet
	panel.m_Stats.m_CpuMs = STOPPED_CPU_MS;
	REQUIRE(panel.m_ShownStats.m_CpuMs != STOPPED_CPU_MS);
	panel.m_IsRunning = false;
	DrawStressFrame(panel);
	CHECK(panel.m_ShownStats.m_CpuMs == STOPPED_CPU_MS);
	ed::DestroyStressPanel(panel);
}

TEST_CASE("TheChosenGraphMaterialComesBackWithTheNextMaterialDocument")
{
	const HeadlessUI headless;
	ed::ModelViewerPanel panel;
	panel.m_IsScanned = true;
	panel.m_HasGraphMaterial = true;
	panel.m_Request.m_UsesGraphMaterial = true;
	DrawViewerFrame(panel);
	CHECK(panel.m_Request.m_UsesGraphMaterial);

	// a document without a compiled material is open for a while
	panel.m_HasGraphMaterial = false;
	DrawViewerFrame(panel);
	panel.m_HasGraphMaterial = true;
	DrawViewerFrame(panel);
	CHECK(panel.m_Request.m_UsesGraphMaterial);
}

TEST_CASE("PerformancePanelShowsOnlyMeasuredNumbers")
{
	const HeadlessUI headless;
	ed::PerformancePanel panel;
	FillHistory(panel, FRAMES_UP_TO_A_READOUT);
	auto frame = [&]
	{
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(PANEL_WINDOW_WIDTH, PANEL_WINDOW_HEIGHT));
		ed::DrawPerformancePanel(panel);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawAndReadText(frame);
	}

	// No GPU timestamps, no counting heap, no adapter name: each says n/a instead of a made-up value.
	const std::string unmeasured = DrawAndReadText(frame);
	CHECK(Contains(unmeasured, "Frame ms: 13.16 (p50 10.00, p95 40.00 over 120 frames)"));
	CHECK(Contains(unmeasured, "CPU ms: 3.00 (canvas 1.00, rest of the UI 2.00)"));
	CHECK(Contains(unmeasured, "GPU ms: n/a (no picture drawn, or no GPU timestamps)"));
	CHECK(Contains(unmeasured, "Draws: 42"));
	CHECK(Contains(unmeasured, "Triangles: 1234"));
	CHECK(Contains(unmeasured, "Upload KiB: 3.0"));
	CHECK(Contains(unmeasured, "Persistent Heap: n/a"));
	CHECK(Contains(unmeasured, "Scratch Arena: n/a"));
	CHECK(Contains(unmeasured, "Device: n/a (not reported)"));
	CHECK(Contains(unmeasured, "Thermal: unknown"));

	// Measured: the numbers the host gave are shown as they are, once the next readout is due.
	ed::PerformanceSample sample = MakeSample(STEADY_FRAME_MS);
	sample.m_GpuMs = 1.25f;
	PushSamplesOfOneReadout(panel, sample);
	ed::PerformanceContext& context = panel.m_Context;
	std::snprintf(context.m_Device, sizeof(context.m_Device), "%s", "Test Adapter");
	std::snprintf(context.m_Backend, sizeof(context.m_Backend), "%s", "gpu (vulkan)");
	context.m_PixelWidth = 3840;
	context.m_PixelHeight = 2160;
	context.m_UIScale = 2.0f;
	context.m_Thermal.m_Level = platform::ThermalLevel::MODERATE;
	context.m_HasPersistentHeap = true;
	context.m_PersistentHeapBytes = 2 * 1024 * 1024;
	context.m_PersistentHeapPeakBytes = 3 * 1024 * 1024;
	context.m_HasScratchArena = true;
	context.m_ScratchPeakBytes = 512 * 1024;
	context.m_ScratchReservedBytes = 64ull * 1024 * 1024;
	const std::string measured = DrawAndReadText(frame);
	CHECK(Contains(measured, "GPU ms: 1.25"));
	CHECK(Contains(measured, "Persistent Heap: 2.0 MiB (peak 3.0 MiB)"));
	CHECK(Contains(measured, "Scratch Arena: peak 512.0 KiB (main thread) of 64 MiB reserved"));
	CHECK(Contains(measured, "Device: Test Adapter"));
	CHECK(Contains(measured, "Backend: gpu (vulkan)"));
	CHECK(Contains(measured, "Resolution: 3840 x 2160 px, UI scale 2.00"));
	CHECK(Contains(measured, "Thermal: moderate"));
	// the sparkline marks both frame budgets (drawn as lines with labels, not as logged text)
	REQUIRE(std::size(ed::FRAME_BUDGET_LINES) == 2);
	CHECK(ed::FRAME_BUDGET_LINES[0].m_Milliseconds == ed::FRAME_BUDGET_120_FPS_MS);
	CHECK(std::strcmp(ed::FRAME_BUDGET_LINES[0].m_Label, "8.33 ms (120 FPS)") == 0);
	CHECK(ed::FRAME_BUDGET_LINES[1].m_Milliseconds == ed::FRAME_BUDGET_60_FPS_MS);
	CHECK(std::strcmp(ed::FRAME_BUDGET_LINES[1].m_Label, "16.67 ms (60 FPS)") == 0);
}

TEST_CASE("PerformanceTabDocksBesideTheLogAndTheHUDFollowsTheViewMenuFlag")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	ed::InitializeWorkspace
	(
		*workspace,
		{
			.m_Scene = "empty",
			.m_IsScripted = true,
			.m_ShouldShowPerformanceHUD = true,
		},
		{ .m_Registry = &Registry() }
	);

	FillHistory(workspace->m_PerformancePanel, ed::PERFORMANCE_HISTORY_FRAMES);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* performance = ImGui::FindWindowByName("Performance");
	const ImGuiWindow* log = ImGui::FindWindowByName("Log");
	REQUIRE(performance != nullptr);
	REQUIRE(log != nullptr);
	CHECK(performance->DockNode != nullptr);
	CHECK(performance->DockNode == log->DockNode);

	// --perf-hud: the HUD is drawn from the start, inside the top-right corner of the work area
	CHECK(workspace->m_PerformancePanel.m_IsHUDVisible);
	const ImGuiWindow* hud = ImGui::FindWindowByName("Performance HUD");
	REQUIRE(hud != nullptr);
	CHECK(hud->Active);
	const ImGuiViewport* viewport = ImGui::GetMainViewport();
	CHECK(hud->Pos.x + hud->Size.x <= viewport->WorkPos.x + viewport->WorkSize.x);
	CHECK(hud->Pos.x > viewport->WorkPos.x + viewport->WorkSize.x * 0.5f);
	CHECK(hud->Pos.y >= viewport->WorkPos.y);

	const std::string text = ReadEditorText(*workspace, "Performance");
	CHECK(Contains(text, "p95 40.00"));
	CHECK(Contains(text, "GPU ms: n/a"));

	// View > Performance HUD off: the HUD is no longer drawn
	workspace->m_PerformancePanel.m_IsHUDVisible = false;
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	CHECK(!ImGui::FindWindowByName("Performance HUD")->Active);
}

TEST_CASE("ThePreferencesWindowStaysInsideANarrowDisplay")
{
	constexpr f32 PHONE_WIDTH = 300.0f; // narrower than the window at UI scale 1
	constexpr f32 PHONE_HEIGHT = 640.0f;
	const HeadlessUI headless;
	ImGui::GetIO().DisplaySize = ImVec2(PHONE_WIDTH, PHONE_HEIGHT);
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_IsPreferencesOpen = true;
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);

	// as a drag, or a position saved on a wider display, would leave it
	ImGui::SetWindowPos("Preferences", ImVec2(-120.0f, PHONE_HEIGHT));
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);

	const ImGuiWindow* window = ImGui::FindWindowByName("Preferences");
	REQUIRE(window != nullptr);
	CHECK(window->Pos.x >= 0.0f);
	CHECK(window->Pos.y >= 0.0f);
	CHECK(window->Pos.x + window->Size.x <= PHONE_WIDTH);
	CHECK(window->Pos.y + window->Size.y <= PHONE_HEIGHT);
}

// ImGui does not write every flag of a dock node to the layout file: the Graph window has to ask for its own again.
TEST_CASE("TheGraphStaysDockedAfterItsLayoutIsReadFromAFile")
{
	std::string layout;

	for (u32 start = 0; start < 2; ++start)
	{
		CAPTURE(start);
		const HeadlessUI headless;
		ImGui::LoadIniSettingsFromMemory(layout.c_str(), layout.size());
		const auto workspace = std::make_unique<ed::Workspace>();
		StartWorkspace(*workspace, "material");

		const ImGuiWindow* window = ImGui::FindWindowByName("Graph");
		REQUIRE(window != nullptr);
		REQUIRE(window->DockNode != nullptr);
		CHECK((window->DockNode->MergedFlags & ImGuiDockNodeFlags_NoUndocking) != 0);
		CHECK((window->DockNode->MergedFlags & ImGuiDockNodeFlags_NoDockingOverMe) != 0); // a second tab could not leave
		layout = ImGui::SaveIniSettingsToMemory();
	}
}

namespace
{
	constexpr const char* DOCK_ID_KEY = "DockId=0x";
	constexpr size_t DOCK_ID_LENGTH = 17; // DockId=0x and eight digits

	// Where the dock id of the window stands in an ImGui layout text, npos when the window is not docked there.
	size_t FindDockID(const std::string& layout, const char* windowName)
	{
		const size_t window = layout.find(std::string("[Window][") + windowName + "]");

		return window == std::string::npos ? window : layout.find(DOCK_ID_KEY, window);
	}
} // namespace

// A layout file can put a panel and the Graph in one place.
TEST_CASE("APanelThatALayoutFilePutsOnTheGraphCanBeTakenOut")
{
	std::string layout;
	{
		const HeadlessUI headless;
		const auto workspace = std::make_unique<ed::Workspace>();
		StartWorkspace(*workspace, "material");
		layout = ImGui::SaveIniSettingsToMemory();
	}

	const size_t graphID = FindDockID(layout, "Graph");
	const size_t logID = FindDockID(layout, "Log");
	REQUIRE(graphID != std::string::npos);
	REQUIRE(logID != std::string::npos);
	layout.replace(logID, DOCK_ID_LENGTH, layout.substr(graphID, DOCK_ID_LENGTH));

	const HeadlessUI headless;
	ImGui::LoadIniSettingsFromMemory(layout.c_str(), layout.size());
	const auto workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");

	const ImGuiWindow* graph = ImGui::FindWindowByName("Graph");
	const ImGuiWindow* log = ImGui::FindWindowByName("Log");
	REQUIRE((graph != nullptr && log != nullptr));
	REQUIRE(log->DockNode != nullptr);
	REQUIRE(log->DockNode == graph->DockNode);
	CHECK((log->DockNode->MergedFlags & ImGuiDockNodeFlags_NoUndocking) == 0);
}

TEST_CASE("ADragOnTheCanvasEndsWhenAnotherTabHidesTheGraph")
{
	const HeadlessUI headless;
	const auto workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "material");
	DrawEditorFrame(*workspace);
	const ImGuiWindow* const graph = ImGui::FindWindowByName("Graph");
	REQUIRE(graph != nullptr);
	ImGui::DockBuilderDockWindow("Log", graph->DockId); // as a layout file of PrismLab 1.0 may have it
	ImGui::SetWindowFocus("Graph");

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawEditorFrame(*workspace);
	}

	workspace->m_CanvasOptions.m_ShowMinimap = false;
	ui::FitView(workspace->m_Canvas, workspace->m_Document->View(), false); // the first card may lie outside the Graph
	DrawEditorFrame(*workspace);
	const ui::CanvasState& canvas = workspace->m_Canvas;
	const ui::Rect& card = canvas.m_NodeLayouts[0].m_Rect;
	const ui::Vec2 header = card.min + ui::Vec2{ .x = 0.5f * (card.max.x - card.min.x), .y = 12.0f };
	const ui::Vec2 pointer = ui::WorldToScreen(canvas.m_View, canvas.m_ScreenOrigin, header);
	ImGuiIO& io = ImGui::GetIO();
	io.AddMousePosEvent(pointer.x, pointer.y);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	io.AddMousePosEvent(pointer.x + 30.0f, pointer.y);
	DrawEditorFrame(*workspace);
	REQUIRE(canvas.m_DragType == ui::DragType::MOVE);

	ImGui::SetWindowFocus("Log");
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	REQUIRE(graph->Hidden);
	CHECK(canvas.m_DragType == ui::DragType::NONE);
}

// Opens the command palette, types the name of a command and presses Enter.
static void RunFromPalette(ed::Workspace& workspace, const char* commandName)
{
	workspace.m_IsPaletteOpen = true;
	workspace.m_WasPaletteJustOpened = true;
	workspace.m_PaletteQuery[0] = '\0';
	DrawEditorFrame(workspace);
	DrawEditorFrame(workspace);
	ImGuiIO& io = ImGui::GetIO();
	io.AddInputCharactersUTF8(commandName);
	DrawEditorFrame(workspace);
	DrawEditorFrame(workspace);
	io.AddKeyEvent(ImGuiKey_Enter, true);
	DrawEditorFrame(workspace);
	io.AddKeyEvent(ImGuiKey_Enter, false);
	DrawEditorFrame(workspace);
	REQUIRE(!workspace.m_IsPaletteOpen);
}

TEST_CASE("TheUIScaleStepsFromTheScaleInUse")
{
	constexpr f32 SAVED_SCALE = 1.0f;
	constexpr f32 LOWER_SCALE = 1.25f;
	constexpr f32 SHOWN_SCALE = 1.5f; // as --ui-scale sets it beside a saved one
	HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_UIScaleSetting = SAVED_SCALE;
	ui::ApplyScaledStyle(headless.m_Ui, ImGui::GetStyle(), SHOWN_SCALE);
	DrawEditorFrame(*workspace);
	RunFromPalette(*workspace, "UI Scale Increase");
	CHECK(workspace->m_UIScaleSetting > SHOWN_SCALE);

	// the saved scale chosen again is a choice too: the host applies it, although the setting has not changed
	workspace->m_UIScaleSetting = LOWER_SCALE;
	const u32 choiceCount = workspace->m_UIScaleChoiceCount;
	RunFromPalette(*workspace, "UI Scale Decrease");
	CHECK(workspace->m_UIScaleSetting == doctest::Approx(LOWER_SCALE));
	CHECK(workspace->m_UIScaleChoiceCount > choiceCount);
}

TEST_CASE("AUIScaleThatIsNoNumberIsNotTaken")
{
	constexpr f32 SCALE_TYPED = 1.25f;
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_IsPreferencesOpen = true;
	auto frame = [&]
	{
		DrawEditorFrame(*workspace);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	ImGuiWindow* window = ImGui::FindWindowByName("Preferences");
	REQUIRE(window != nullptr);
	const ItemMap items = ScanWindow(frame, *window, VIEWER_SCAN_STEP_X);
	ImVec2 position;
	REQUIRE(FindItem(items, window->GetID("##ui_scale"), position));
	TypeIntoField(frame, position, "1.25");
	CHECK(std::fabs(workspace->m_UIScaleSetting - SCALE_TYPED) <= VALUE_TOLERANCE);
	TypeIntoField(frame, position, "nan");
	CHECK(std::fabs(workspace->m_UIScaleSetting - SCALE_TYPED) <= VALUE_TOLERANCE);

	// Reset stores no scale, so that the editor follows the display again, also on a display that is not at 100 %
	ImVec2 resetButton;
	REQUIRE(FindItem(items, window->GetID("Reset"), resetButton));
	ClickAt(frame, resetButton);
	CHECK(workspace->m_UIScaleSetting == 0.0f);
}

// --ui-scale puts another scale on screen than the saved one: a step starts from what is shown.
TEST_CASE("AUIScaleStepStartsFromTheScaleOnScreen")
{
	constexpr f32 SAVED_SCALE = 2.0f;
	constexpr f32 COMMAND_STEP = 0.25f;
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_UIScaleSetting = SAVED_SCALE;
	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;
	std::snprintf(workspace->m_PaletteQuery, sizeof(workspace->m_PaletteQuery), "%s", "View: UI Scale Increase");
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
	DrawEditorFrame(*workspace);
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
	DrawEditorFrame(*workspace);

	CHECK(std::fabs(workspace->m_UIScaleSetting - (ui::UIScale() + COMMAND_STEP)) <= VALUE_TOLERANCE);
}

// Opens the colour picker of the input in `probe.m_InspectorSocket` and returns the place of one of its numbers. `row` and
// `field` are Dear ImGui's names of the number: "##rgb" or "##hsv", and "##X", "##Y" or "##Z".
template <typename Frame>
static ImVec2 OpenNumberOfPicker(Frame& frame, const ed::WidgetProbe& probe, const char* row, const char* field)
{
	const ui::Vec2 swatch = ui::RectCenter(probe.m_InspectorSocketRect);
	ClickAt(frame, ImVec2(swatch.x, swatch.y));
	const ImVector<ImGuiPopupData>& popups = ImGui::GetCurrentContext()->OpenPopupStack;
	REQUIRE(popups.Size == 1);
	const ImGuiWindow* const picker = popups[0].Window;
	REQUIRE(picker != nullptr);
	const ItemMap items = ScanWindow(frame, *picker, VIEWER_SCAN_STEP_X);
	ImVec2 number;
	const ImGuiID numbers = ImHashStr(row, 0, ImHashStr("##picker", 0, picker->ID));
	REQUIRE(FindItem(items, ImHashStr(field, 0, numbers), number));

	return number;
}

// The colour of an input that starts as `start`, after one number of its picker in the Inspector was dragged sideways.
// `row` and `field` as for OpenNumberOfPicker.
static ui::ColorRGBA DragNumberOfPicker(const ui::ColorRGBA& start, const char* row, const char* field, f32 dragPixels)
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::IDocument& document = *workspace->m_Document;
	const std::vector<ed::NodeType>& types = document.NodeTypes();
	const auto type = std::ranges::find_if
	(
		types,
		[](const ed::NodeType& candidate)
		{
			return std::string_view(candidate.m_Name) == "Invert";
		}
	);

	REQUIRE(type != types.end());
	const u32 node = document.AddNode(static_cast<u32>(type - types.begin()), {});
	REQUIRE(node != ui::INVALID_INDEX);
	const ui::GraphView before = document.View();
	const ui::NodeRow& nodeRow = before.m_Nodes[node];
	const u32 socket = nodeRow.m_FirstSocket + nodeRow.m_OutputCount + 1; // the inputs are Fac and Color
	REQUIRE(before.m_Sockets[socket].m_Type == ui::SocketType::COLOR);
	document.SetSocketColor(socket, start);

	workspace->m_Canvas.m_IsNodeSelected.Resize(static_cast<u32>(before.m_Nodes.size()));
	workspace->m_Canvas.m_IsNodeSelected.Set(node);
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	probe->m_InspectorSocket = socket;
	workspace->m_Probe = probe.get();
	auto frame = [&]
	{
		DrawEditorFrame(*workspace);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	const ImVec2 number = OpenNumberOfPicker(frame, *probe, row, field);
	DragFromTo(frame, number, ImVec2(number.x + dragPixels, number.y));
	workspace->m_Probe = nullptr;

	return document.View().m_Sockets[socket].m_Color;
}

// An emission colour is often far above 1: a drag of one number in the picker keeps the others and its own size.
TEST_CASE("TheColourPickerKeepsAColourAboveOne")
{
	constexpr f32 BRIGHT = 6.0f;
	constexpr f32 DRAG_PIXELS = 12.0f;
	constexpr ui::ColorRGBA START =
	{
		.r = BRIGHT,
		.g = BRIGHT,
		.b = BRIGHT,
		.a = 1.0f,
	};

	const ui::ColorRGBA color = DragNumberOfPicker(START, "##rgb", "##X", DRAG_PIXELS);
	CHECK(color.r > BRIGHT);
	CHECK(color.g == BRIGHT);
	CHECK(color.b == BRIGHT);
}

// The picker has no upper limit for an emission colour, but it stops at 0: light has no negative amount.
TEST_CASE("TheColourPickerStopsAtZero")
{
	constexpr f32 FAR_PIXELS = 40.0f; // about 0.16 at the picker's 1/255 for each pixel
	constexpr f32 DARK = 0.05f;
	constexpr ui::ColorRGBA DARK_GREY =
	{
		.r = DARK,
		.g = DARK,
		.b = DARK,
		.a = 1.0f,
	};

	const ui::ColorRGBA dragged = DragNumberOfPicker(DARK_GREY, "##rgb", "##X", -FAR_PIXELS);
	CHECK(dragged.r == 0.0f);
	CHECK(dragged.g == DARK);

	// a saturation above 1 stands for channels below 0
	constexpr ui::ColorRGBA NEARLY_PURE_RED =
	{
		.r = 1.0f,
		.g = DARK,
		.b = DARK,
		.a = 1.0f,
	};

	const ui::ColorRGBA saturated = DragNumberOfPicker(NEARLY_PURE_RED, "##hsv", "##Y", FAR_PIXELS);
	CHECK(saturated.r > DARK);
	CHECK(saturated.g == 0.0f);
	CHECK(saturated.b == 0.0f);

	constexpr ui::ColorRGBA BRIGHT_RED =
	{
		.r = 6.0f,
		.g = DARK,
		.b = DARK,
		.a = 1.0f,
	};

	const ui::ColorRGBA bright = DragNumberOfPicker(BRIGHT_RED, "##rgb", "##Y", -FAR_PIXELS);
	CHECK(bright.r == 6.0f);
	CHECK(bright.g == 0.0f);
}

// Past its ends the saturation changes nothing more: below 0 it would brighten the colour and turn its hue round, above 1 pull
// the hue to the nearest pure colour.
TEST_CASE("TheSaturationOfTheColourPickerStopsAtItsEnds")
{
	constexpr f32 FAR_PIXELS = 100.0f; // about 0.4 past the end
	constexpr f32 HALF = 0.5f;
	constexpr f32 ORANGE_TOLERANCE = 0.01f;
	constexpr ui::ColorRGBA GREY =
	{
		.r = HALF,
		.g = HALF,
		.b = HALF,
		.a = 1.0f,
	};

	const ui::ColorRGBA grey = DragNumberOfPicker(GREY, "##hsv", "##Y", -FAR_PIXELS);
	CHECK(grey == GREY);

	constexpr ui::ColorRGBA ORANGE =
	{
		.r = 1.0f,
		.g = HALF,
		.b = 0.0f,
		.a = 1.0f,
	};

	const ui::ColorRGBA orange = DragNumberOfPicker(ORANGE, "##hsv", "##Y", FAR_PIXELS);
	CHECK(orange.r == doctest::Approx(ORANGE.r).epsilon(ORANGE_TOLERANCE));
	CHECK(orange.g == doctest::Approx(ORANGE.g).epsilon(ORANGE_TOLERANCE));
	CHECK(orange.b == 0.0f);
}

TEST_CASE("PerformanceHUDGrowsWithTheUIScale")
{
	const HeadlessUI headless;
	ed::PerformancePanel panel;
	panel.m_IsHUDVisible = true;
	FillHistory(panel, ed::PERFORMANCE_HISTORY_FRAMES);
	const ImGuiStyle baseline = ImGui::GetStyle();

	auto hudWidthAt = [&](f32 scale)
	{
		ImGuiStyle& style = ImGui::GetStyle();
		style = baseline;
		ui::ApplyScaledStyle(ui::GetCurrentContext(), style, scale);

		for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
		{
			ImGui::NewFrame();
			ed::DrawPerformanceHUD(panel);
			ImGui::Render();
		}

		return ImGui::FindWindowByName("Performance HUD")->Size.x;
	};

	const f32 single = hudWidthAt(1.0f);
	const f32 doubled = hudWidthAt(2.0f);
	CHECK(single > 0.0f);
	// Auto-sizing rounds each measured window edge to a pixel.
	constexpr f32 HUD_WIDTH_ROUNDING_PIXELS = 2.0f;
	CHECK(std::fabs(doubled - 2.0f * single) <= HUD_WIDTH_ROUNDING_PIXELS);
	hudWidthAt(1.0f);
}

// The drag goes on while an undo by key selects the node whose edit it reverts: the field must not resize that one.
TEST_CASE("AHeldWidthFieldLetsGoWhenAnUndoShowsAnotherNode")
{
	constexpr f32 WIDENED = 300.0f;
	constexpr f32 DRAG_PIXELS = 40.0f;
	const HeadlessUI headless;
	ImGuiIO& io = ImGui::GetIO();
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::IDocument& document = *workspace->m_Document;
	const u32 widened = AddSelectedNode(*workspace, "Mix Color");
	const u32 held = AddSelectedNode(*workspace, "Mix Color");
	const f32 before = document.View().m_Nodes[widened].m_Width;
	document.SetNodeWidth(widened, WIDENED);
	document.EndCoalescing();
	workspace->m_Canvas.m_IsNodeSelected.Assign(static_cast<u32>(document.View().m_Nodes.size()), false);
	workspace->m_Canvas.m_IsNodeSelected.Set(held);
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	workspace->m_Probe = probe.get();
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	const ui::WidgetRow* row = ui::FindWidgetRow(workspace->m_Widgets, "Inspector/Field/Width");
	REQUIRE(row != nullptr);
	REQUIRE(row->m_IsVisible);
	const ui::Vec2 center = ui::RectCenter(row->m_Rect);
	io.AddMousePosEvent(center.x, center.y);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	REQUIRE(ImGui::GetActiveID() != 0);

	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	TapEditorKey(*workspace, ImGuiKey_Z);
	io.AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
	REQUIRE(document.View().m_Nodes[widened].m_Width == before);
	io.AddMousePosEvent(center.x + DRAG_PIXELS, center.y);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	DrawEditorFrame(*workspace);
	CHECK(document.View().m_Nodes[widened].m_Width == before);
	workspace->m_Probe = nullptr;
}

// The same with a number of the colour picker, which is a window of its own: Ctrl+Z brings a deleted node back and selects it.
TEST_CASE("AHeldNumberOfTheColourPickerLetsGoWhenAnUndoShowsAnotherNode")
{
	constexpr f32 DRAG_PIXELS = 40.0f;
	constexpr ui::ColorRGBA RESTORED_COLOR =
	{
		.r = 0.25f,
		.g = 0.5f,
		.b = 0.75f,
		.a = 1.0f,
	};

	const HeadlessUI headless;
	ImGuiIO& io = ImGui::GetIO();
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::IDocument& document = *workspace->m_Document;
	const u32 deleted = AddSelectedNode(*workspace, "Invert");
	const ui::NodeRow first = document.View().m_Nodes[deleted];
	const u32 socket = first.m_FirstSocket + first.m_OutputCount + 1; // the inputs are Fac and Color
	REQUIRE(document.View().m_Sockets[socket].m_Type == ui::SocketType::COLOR);
	document.SetSocketColor(socket, RESTORED_COLOR);
	document.EndCoalescing();
	AddSelectedNode(*workspace, "Invert");

	ui::SelectionBitset nodes;
	nodes.Resize(static_cast<u32>(document.View().m_Nodes.size()));
	nodes.Set(deleted);
	document.DeleteSelection(nodes, {});
	REQUIRE(document.View().m_Nodes.size() == 1);
	workspace->m_Canvas.m_IsNodeSelected.Assign(1, false);
	workspace->m_Canvas.m_IsNodeSelected.Set(0);

	// the remaining node now has the index of the deleted one, and its input the socket number of the deleted node's input
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	probe->m_InspectorSocket = socket;
	workspace->m_Probe = probe.get();
	auto frame = [&]
	{
		DrawEditorFrame(*workspace);
	};

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		frame();
	}

	const ImVec2 number = OpenNumberOfPicker(frame, *probe, "##rgb", "##X");
	io.AddMousePosEvent(number.x, number.y);
	frame();
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	frame();
	REQUIRE(ImGui::GetActiveID() != 0);

	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	TapEditorKey(*workspace, ImGuiKey_Z);
	io.AddKeyEvent(ImGuiMod_Ctrl, false);
	frame();
	REQUIRE(document.View().m_Nodes.size() == 2);
	REQUIRE(document.View().m_Sockets[socket].m_Color == RESTORED_COLOR);
	io.AddMousePosEvent(number.x + DRAG_PIXELS, number.y);
	frame();
	frame();
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	frame();
	CHECK(document.View().m_Sockets[socket].m_Color == RESTORED_COLOR);
	workspace->m_Probe = nullptr;
}

namespace
{
	// The first input of `node` that is a number and has another number `distance` sockets after it, as a socket of the view.
	u32 FindNumberInputBeforeANumber(const ui::GraphView& view, u32 node, u32 distance)
	{
		const ui::NodeRow& row = view.m_Nodes[node];
		const u32 first = row.m_FirstSocket + row.m_OutputCount;

		for (u32 socket = first; socket + distance < first + row.m_InputCount; ++socket)
		{
			const bool isNumber = view.m_Sockets[socket].m_Type == ui::SocketType::FLOAT;
			const bool isNumberAfter = view.m_Sockets[socket + distance].m_Type == ui::SocketType::FLOAT;

			if (isNumber && isNumberAfter)
			{
				return socket;
			}
		}

		return ui::INVALID_INDEX;
	}
} // namespace

// A redo that deletes a node placed before the inspected one moves the sockets of the view. The drag stays on its input.
TEST_CASE("AHeldNumberStaysOnItsInputWhenARedoDeletesAnotherNode")
{
	constexpr f32 DRAG_PIXELS = 40.0f;
	const HeadlessUI headless;
	ImGuiIO& io = ImGui::GetIO();
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	ed::IDocument& document = *workspace->m_Document;
	const u32 deleted = AddSelectedNode(*workspace, "Value");
	const u32 inspected = AddSelectedNode(*workspace, "Principled BSDF");
	const ui::NodeRow deletedRow = document.View().m_Nodes[deleted];
	const u32 removedSocketCount = deletedRow.m_OutputCount + deletedRow.m_InputCount;
	REQUIRE(removedSocketCount > 0);

	ui::SelectionBitset nodes;
	nodes.Resize(static_cast<u32>(document.View().m_Nodes.size()));
	nodes.Set(deleted);
	document.DeleteSelection(nodes, {});
	REQUIRE(document.Undo());
	REQUIRE(document.View().m_Nodes.size() == 2);
	workspace->m_Canvas.m_IsNodeSelected.Assign(2, false);
	workspace->m_Canvas.m_IsNodeSelected.Set(inspected);

	const u32 held = FindNumberInputBeforeANumber(document.View(), inspected, removedSocketCount);
	REQUIRE(held != ui::INVALID_INDEX);
	const std::vector<ui::SocketRow> before(document.View().m_Sockets.begin(), document.View().m_Sockets.end());
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	probe->m_InspectorSocket = held;
	workspace->m_Probe = probe.get();

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawEditorFrame(*workspace);
	}

	const ui::Vec2 center = ui::RectCenter(probe->m_InspectorSocketRect);
	io.AddMousePosEvent(center.x, center.y);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	REQUIRE(ImGui::GetActiveID() != 0);

	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	TapEditorKey(*workspace, ImGuiKey_Y);
	io.AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
	REQUIRE(document.View().m_Nodes.size() == 1);
	io.AddMousePosEvent(center.x + DRAG_PIXELS, center.y);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	DrawEditorFrame(*workspace);

	const ui::GraphView after = document.View();
	REQUIRE(after.m_Sockets.size() + removedSocketCount == before.size());

	for (u32 socket = 0; socket < after.m_Sockets.size(); ++socket)
	{
		const u32 earlier = socket + removedSocketCount;
		const bool isSame = after.m_Sockets[socket].m_Value == before[earlier].m_Value;
		CHECK_MESSAGE(isSame == (earlier != held), after.m_Sockets[socket].m_Name);
	}

	workspace->m_Probe = nullptr;
}

TEST_CASE("PreferencesNameTheVersion")
{
	const HeadlessUI headless;
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	workspace->m_IsPreferencesOpen = true;
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	workspace->m_Probe = probe.get();

	for (u32 settle = 0; settle < FIRST_FRAMES; ++settle)
	{
		DrawEditorFrame(*workspace);
	}

	CHECK(ui::FindWidgetRow(workspace->m_Widgets, "Workspace/TextDisabled/Version") != nullptr);
	workspace->m_Probe = nullptr;
}

namespace
{
	// A finger's press at `start`, a move by `delta` in a few frames, and the release.
	void TouchEditor(ed::Workspace& workspace, ImVec2 start, ImVec2 delta)
	{
		constexpr u32 MOVE_FRAMES = 8;
		ImGuiIO& io = ImGui::GetIO();
		io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
		io.AddMousePosEvent(start.x, start.y);
		DrawEditorFrame(workspace);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		DrawEditorFrame(workspace);

		for (u32 frame = 1; frame <= MOVE_FRAMES; ++frame)
		{
			const f32 part = static_cast<f32>(frame) / static_cast<f32>(MOVE_FRAMES);
			io.AddMousePosEvent(start.x + delta.x * part, start.y + delta.y * part);
			DrawEditorFrame(workspace);
		}

		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		DrawEditorFrame(workspace);
		DrawEditorFrame(workspace);
	}

	// A phone screen in pixels, with the display's scale and the scale the user picked (NO_UI_SCALE: none).
	struct PhoneScreen
	{
		const char* m_Name;
		ed::WindowSize m_Size;
		f32 m_DisplayScale;
		f32 m_ChosenScale;
	};

	constexpr PhoneScreen PHONE_SCREENS[] =
	{
		{
			"Pixel 6 Pro landscape",
			{ 3120, 1440 },
			3.5f,
			ed::NO_UI_SCALE,
		},
		{
			"Pixel 6 Pro portrait",
			{ 1440, 3120 },
			3.5f,
			ed::NO_UI_SCALE,
		},
		{
			"small phone landscape",
			{ 1280, 720 },
			2.0f,
			ed::NO_UI_SCALE,
		},
		{
			"Pixel 6 Pro landscape, the display's scale chosen",
			{ 3120, 1440 },
			3.5f,
			3.5f,
		},
	};

	struct MainMenu
	{
		const char* m_Name; // in the widget table
		const char* m_LastRow;
	};

	constexpr MainMenu MAIN_MENUS[] =
	{
		{ "Workspace/BeginMenu/File", "Workspace/MenuItem/Quit" },
		{ "Workspace/BeginMenu/Edit", "Workspace/MenuItem/Preferences..." },
		{ "Workspace/BeginMenu/View", "Workspace/MenuItem/Reset panel layout" },
		{ "Workspace/BeginMenu/Node", "Workspace/MenuItem/Frame selection" },
		{ "Workspace/BeginMenu/Help", "Workspace/BeginMenu/Tours" },
	};

	f32 UseScreen(HeadlessUI& headless, const PhoneScreen& screen)
	{
		const f32 scale = ed::ResolveUIScale(screen.m_ChosenScale, false, screen.m_DisplayScale, 1.0f, screen.m_Size);
		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize = ImVec2(static_cast<f32>(screen.m_Size.m_Width), static_cast<f32>(screen.m_Size.m_Height));
		io.DeltaTime = 1.0f / EDITOR_FRAMES_PER_SECOND;
		ui::ApplyScaledStyle(headless.m_Ui, ImGui::GetStyle(), scale);

		return scale;
	}
} // namespace

TEST_CASE("EveryMainMenuOfAPhoneFitsOrScrollsToItsLastRowByFinger")
{
	for (const PhoneScreen& screen : PHONE_SCREENS)
	{
		for (const MainMenu& menu : MAIN_MENUS)
		{
			HeadlessUI headless;
			const f32 scale = UseScreen(headless, screen);
			const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
			const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
			StartWorkspace(*workspace, "empty");
			workspace->m_Probe = probe.get();
			DrawEditorFrame(*workspace);
			CAPTURE(screen.m_Name);
			CAPTURE(menu.m_Name);

			const ui::WidgetRow* const title = ui::FindWidgetRow(workspace->m_Widgets, menu.m_Name);
			REQUIRE(title != nullptr);
			CHECK(title->m_Rect.max.x <= ImGui::GetIO().DisplaySize.x);
			const ui::Vec2 titleCenter = ui::RectCenter(title->m_Rect);
			TouchEditor(*workspace, ImVec2(titleCenter.x, titleCenter.y), ImVec2(0.0f, 0.0f));
			DrawEditorFrame(*workspace);

			const ImGuiContext& context = *ImGui::GetCurrentContext();
			REQUIRE(context.OpenPopupStack.Size == 1);
			const ImGuiWindow* const popup = context.OpenPopupStack[0].Window;
			REQUIRE(popup != nullptr);
			const std::string measured = std::string(screen.m_Name) + ", " + menu.m_Name + ": scale " +
				std::to_string(scale) +
				", menu " + std::to_string(popup->Size.y) + " px, rows " +
				std::to_string(popup->ContentSize.y) +
				" px, screen " + std::to_string(ImGui::GetIO().DisplaySize.y);

			MESSAGE(measured);
			CHECK(popup->Pos.y >= 0.0f);
			CHECK(popup->Pos.y + popup->Size.y <= ImGui::GetIO().DisplaySize.y);

			// a scale the screen was fitted to needs no scrolling
			if (screen.m_ChosenScale == ed::NO_UI_SCALE)
			{
				CHECK(popup->ScrollMax.y == 0.0f);
			}

			const ImVec2 middle = ImVec2(popup->Pos.x + popup->Size.x * 0.5f, popup->Pos.y + popup->Size.y * 0.8f);

			if (popup->ScrollMax.y > 0.0f)
			{
				TouchEditor(*workspace, middle, ImVec2(0.0f, -popup->Size.y * 0.7f));
				TouchEditor(*workspace, middle, ImVec2(0.0f, -popup->Size.y * 0.7f));
				CHECK(popup->Scroll.y == popup->ScrollMax.y);
			}

			CHECK(context.OpenPopupStack.Size >= 1);
			CHECK(workspace->m_PendingDiscard == ed::DiscardAction::NONE);
			const ui::WidgetRow* const last = ui::FindWidgetRow(workspace->m_Widgets, menu.m_LastRow);
			REQUIRE(last != nullptr);
			CHECK(last->m_IsVisible);
			workspace->m_Probe = nullptr;
		}
	}
}

TEST_CASE("APhoneStartsWithTheWholeMaterialInView")
{
	HeadlessUI headless;
	UseScreen(headless, PHONE_SCREENS[0]);
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	ed::InitializeWorkspace
	(
		*workspace,
		{
			.m_Scene = "material",
			.m_IsScripted = true,
			.m_ShouldShowWholeGraph = true,
		},
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ui::CanvasState& canvas = workspace->m_Canvas;
	REQUIRE(!workspace->m_Document->View().m_Nodes.empty());
	CHECK(ui::ContainsRect(ui::VisibleWorldRect(canvas.m_View, canvas.m_ScreenSize), canvas.m_Bounds));
}

// ---- how the panels are laid out ------------------------------------------------------------------------------------

namespace
{
	constexpr f32 LAYOUT_WIDTH = 1280.0f; // a window of 1920 pixels at the usual scale of 150 %
	constexpr f32 LAYOUT_HEIGHT = 800.0f;
	constexpr f32 PIXEL_TOLERANCE = 1.0f;

	// The editor's own sizes and distances, in a window of the usual size.
	void UseEditorLayout()
	{
		ui::ApplyStyle(ImGui::GetStyle());
		ImGui::GetIO().DisplaySize = ImVec2(LAYOUT_WIDTH, LAYOUT_HEIGHT);
	}

	// The box around everything of one colour that a window drew inside `area`.
	ImRect ColoredBox(const ImGuiWindow& window, const ui::Rect& area, u32 color)
	{
		ImRect box(FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX);

		for (const ImDrawVert& vertex : window.DrawList->VtxBuffer)
		{
			const bool isInArea = ui::ContainsPoint(area, ui::Vec2{ .x = vertex.pos.x, .y = vertex.pos.y });

			if (vertex.col == color && isInArea)
			{
				box.Add(vertex.pos);
			}
		}

		return box;
	}
} // namespace

TEST_CASE("TheSquareOfALibraryCategoryStandsClearOfTheArrow")
{
	const HeadlessUI headless;
	UseEditorLayout();
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");
	const std::unique_ptr<ed::WidgetProbe> probe = std::make_unique<ed::WidgetProbe>();
	workspace->m_Probe = probe.get();
	DrawEditorFrame(*workspace);

	const ui::NodeCategory category = ui::NodeCategory::INPUT;
	const std::string headerName = std::string("Workspace/TreeNodeEx/") + ui::NodeCategoryName(category);
	const ui::WidgetRow* const header = ui::FindWidgetRow(workspace->m_Widgets, headerName);
	REQUIRE(header != nullptr);
	const ImGuiWindow* const library = FindWindowByPrefix("Library/##library_list");
	REQUIRE(library != nullptr);
	const ImRect square = ColoredBox(*library, header->m_Rect, ui::NodeCategoryColor(category));
	const f32 arrowRight = header->m_Rect.min.x + ImGui::GetStyle().FramePadding.x + ImGui::GetFontSize();
	CHECK(square.Min.x > arrowRight + ImGui::GetStyle().ItemInnerSpacing.x * 0.5f);
	CHECK(std::abs(square.GetCenter().y - ui::RectCenter(header->m_Rect).y) <= PIXEL_TOLERANCE);
	workspace->m_Probe = nullptr;
}

TEST_CASE("AnOutlinerNameStandsLevelWithItsCheckbox")
{
	const HeadlessUI headless;
	UseEditorLayout();
	OutlinerFixture fixture;
	BuildOutlinerFixture(fixture);
	ui::WidgetTable widgets;
	fixture.m_Panel.m_Widgets = &widgets;

	for (u32 frame = 0; frame < FIRST_FRAMES; ++frame)
	{
		ui::BeginWidgetFrame(widgets, true);
		DrawOutlinerFrame(fixture.m_Panel);
	}

	const ui::WidgetRow* const name = ui::FindWidgetRow(widgets, "OutlinerPanel/TreeNodeEx/arm");
	REQUIRE(name != nullptr);
	REQUIRE(fixture.m_Panel.m_RowRects.size() == 2);
	const ed::OutlinerRowRect& row = fixture.m_Panel.m_RowRects[1];
	CHECK(std::abs(ui::RectCenter(name->m_Rect).y - row.m_VisibilityY) <= PIXEL_TOLERANCE);
	CHECK(std::abs((row.m_MinY + row.m_MaxY) * 0.5f - row.m_VisibilityY) <= PIXEL_TOLERANCE);
}

TEST_CASE("EveryTabBesideTheLogIsInViewInTheDefaultLayout")
{
	const HeadlessUI headless;
	UseEditorLayout();
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");

	const ImGuiWindow* const log = ImGui::FindWindowByName("Log");
	REQUIRE(log != nullptr);
	REQUIRE(log->DockNode != nullptr);
	const ImGuiTabBar* const tabs = log->DockNode->TabBar;
	REQUIRE(tabs != nullptr);
	CHECK(tabs->Tabs.Size == 6);
	CHECK(!tabs->ScrollButtonEnabled);
	CHECK(tabs->WidthAllTabs <= tabs->BarRect.GetWidth() + PIXEL_TOLERANCE);
}

TEST_CASE("TheSelectedTabBesideTheLogIsInViewInASmallWindow")
{
	const HeadlessUI headless;
	UseEditorLayout();
	ImGui::GetIO().DisplaySize = ImVec2(900.0f, 700.0f); // too narrow for every tab
	const std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
	StartWorkspace(*workspace, "empty");

	const ImGuiWindow* const log = ImGui::FindWindowByName("Log");
	REQUIRE(log != nullptr);
	REQUIRE(log->DockNode != nullptr);
	ImGuiTabBar* const tabs = log->DockNode->TabBar;
	REQUIRE(tabs != nullptr);
	CHECK(tabs->ScrollButtonEnabled);
	const ImGuiTabItem* const selected = ImGui::TabBarFindTabByID(tabs, tabs->SelectedTabId);
	REQUIRE(selected != nullptr);
	CHECK(selected->Offset + PIXEL_TOLERANCE >= tabs->ScrollingAnim);
	CHECK(selected->Offset + selected->Width <= tabs->ScrollingAnim + tabs->BarRect.GetWidth() + PIXEL_TOLERANCE);
}

TEST_CASE("TheTextureTableOfANarrowFrameGraphCutsNoColumn")
{
	const HeadlessUI headless;
	UseEditorLayout();
	ed::FrameGraphPanel panel;
	ed::SetFrameGraph(panel, ed::MakeDemoFrameGraph(), false);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(440.0f, 420.0f));
		ed::DrawFrameGraphPanel(panel);
		ImGui::Render();
	}

	ImGuiWindow* const window = ImGui::FindWindowByName("Frame Graph");
	REQUIRE(window != nullptr);
	const ImGuiTable* const table = ImGui::TableFindByID(window->GetID("##fg_resources"));
	REQUIRE(table != nullptr);

	for (const ImGuiTableColumn& column : table->Columns)
	{
		CHECK(column.WidthGiven + PIXEL_TOLERANCE >= column.WidthAuto);
	}
}

TEST_CASE("TheNamesBesideTheModelViewerFieldsFitInANarrowDock")
{
	const HeadlessUI headless;
	UseEditorLayout();
	ed::ModelViewerPanel panel;
	ui::WidgetTable widgets;
	panel.m_Widgets = &widgets;

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		ui::BeginWidgetFrame(widgets, true);
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(440.0f, 220.0f));
		ed::DrawModelViewerPanel(panel);
		ImGui::Render();
	}

	const ImGuiWindow* const controls = FindWindowByPrefix("Model Viewer/controls");
	REQUIRE(controls != nullptr);

	for (const char* const name :
		 { "InputText/Environment folder", "SliderFloat/Environment rotation", "SliderFloat/Exposure" })
	{
		const std::string row = std::string("ModelViewerPanel/") + name;
		CAPTURE(row);
		const ui::WidgetRow* const field = ui::FindWidgetRow(widgets, row.c_str());
		REQUIRE(field != nullptr);
		CHECK(field->m_Rect.max.x <= controls->InnerClipRect.Max.x + PIXEL_TOLERANCE);
	}
}

TEST_CASE("AFrameGraphInALowDockKeepsRowsOfItsTexturesInView")
{
	const HeadlessUI headless;
	UseEditorLayout();

	// below 150 the title, the header of the buffers and the scrollbar leave no room for three rows
	for (const f32 height : { 150.0f, 200.0f, 260.0f, 320.0f })
	{
		CAPTURE(height);
		ed::FrameGraphPanel panel;
		ed::SetFrameGraph(panel, ed::MakeDemoFrameGraph(), false);

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			ImGui::NewFrame();
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::SetNextWindowSize(ImVec2(440.0f, height));
			ed::DrawFrameGraphPanel(panel);
			ImGui::Render();
		}

		ImGuiWindow* const window = ImGui::FindWindowByName("Frame Graph");
		REQUIRE(window != nullptr);
		const ImGuiWindow* const canvas = FindWindowByPrefix("Frame Graph/##fg_canvas");
		REQUIRE(canvas != nullptr);
		constexpr f32 READABLE_GRAPH_HEIGHT = 64.0f;
		CHECK(canvas->Size.y >= READABLE_GRAPH_HEIGHT);

		// a panel too low for both shows the table after scrolling down
		ImGui::SetScrollY(window, window->ScrollMax.y);

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			ImGui::NewFrame();
			ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
			ImGui::SetNextWindowSize(ImVec2(440.0f, height));
			ed::DrawFrameGraphPanel(panel);
			ImGui::Render();
		}

		const ImGuiTable* const table = ImGui::TableFindByID(window->GetID("##fg_resources"));
		REQUIRE(table != nullptr);
		constexpr f32 ROWS_IN_VIEW = 3.0f; // the names of the columns and two textures
		CHECK(table->InnerClipRect.GetHeight() >= ROWS_IN_VIEW * ImGui::GetTextLineHeightWithSpacing());
	}
}
