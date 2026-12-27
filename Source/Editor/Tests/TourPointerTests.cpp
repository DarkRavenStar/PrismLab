// Source/Editor/Tests/TourPointerTests.cpp
// The tour's virtual pointer (Editor/Tour.h TourPointer) in headless editor frames: a step with a pointer command is shown,
// frames run until the pointer is idle, and the effect of the input it fed Dear ImGui is checked: a menu path, a command run
// through the palette, typed text, a key press, a drag on a card's value field, and a target that is not on screen.

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>

#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/Document.h"
#include "Editor/Tour.h"
#include "Editor/Workspace.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"
#include "UI/Theme.h"
#include "UI/WidgetTable.h"

namespace
{
	constexpr f32 DISPLAY_WIDTH = 1600.0f;
	constexpr f32 DISPLAY_HEIGHT = 900.0f;
	constexpr f32 FRAMES_PER_SECOND = 60.0f;
	// the dock layout and a new window take some frames to appear
	constexpr u32 SETTLE_FRAMES = 6;
	// no pointer command of these tests needs more (a glide is at most 90 frames, a find gives up after 60)
	constexpr u32 MAX_STEP_FRAMES = 1000;
	// long enough for a drag of these tests to play to its end
	constexpr u32 REPLAY_FRAMES = 300;
	// how far the value drag moves to the right, in pixels at UI scale 1
	constexpr f32 VALUE_DRAG_PIXELS = 80.0f;
	// the node type of the Library whose input the value tests drag
	constexpr const char* VALUE_NODE_TYPE = "Value";
	constexpr const char* VALUE_INPUT_NAME = "Value";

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

	// An editor without a window or a renderer backend, with a tour that the test fills and steps.
	struct HeadlessEditor
	{
		HeadlessEditor()
		{
			m_Context = ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
			io.DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT);
			u8* pixels = nullptr;
			int width = 0;
			int height = 0;
			// headless: build the atlas ourselves
			io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
			ui::SetCurrentContext(&m_Ui);

			m_Workspace = std::make_unique<editor::Workspace>();
			const editor::WorkspaceOptions options = { .m_Scene = "empty", .m_IsScripted = true };
			const app::EngineContext engine = { .m_Registry = &Registry() };
			editor::InitializeWorkspace(*m_Workspace, options, engine);
		}

		~HeadlessEditor()
		{
			m_Workspace.reset();
			ui::SetCurrentContext(nullptr);
			ImGui::DestroyContext(m_Context);
		}

		HeadlessEditor(const HeadlessEditor&) = delete;
		HeadlessEditor& operator=(const HeadlessEditor&) = delete;

		ImGuiContext* m_Context = nullptr;
		ui::Context m_Ui;
		std::unique_ptr<editor::Workspace> m_Workspace;
	};

	// One frame as the editor host runs it: the pointer's input first, then the editor.
	void RunFrame(HeadlessEditor& headless)
	{
		ImGuiIO& io = ImGui::GetIO();
		editor::TourPointerBeforeFrame(*headless.m_Workspace, io);
		ImGui::NewFrame();
		editor::DrawWorkspace(*headless.m_Workspace, FRAMES_PER_SECOND);
		ImGui::Render();
	}

	void RunFrames(HeadlessEditor& headless, u32 count)
	{
		for (u32 frame = 0; frame < count; ++frame)
		{
			RunFrame(headless);
		}
	}

	editor::TourStep AddValueNodeStep()
	{
		return
		{
			.m_Title = "Add a value",
			.m_Text = "",
			.m_Command = editor::TourCommand::ADD_NODE,
			.m_NodeType = VALUE_NODE_TYPE,
		};
	}

	// Starts a tour of `file` on the editor's document and shows its introduction.
	void StartTourFile(HeadlessEditor& headless, const editor::TourFile& file)
	{
		editor::Workspace& workspace = *headless.m_Workspace;
		RunFrames(headless, SETTLE_FRAMES);
		const editor::TourStatus status = editor::StartTour(workspace.m_Tour, file, false);
		REQUIRE(status == editor::TourStatus::READY);
		editor::BeginTour(workspace.m_Tour, *workspace.m_Document);
		RunFrames(headless, SETTLE_FRAMES);
	}

	// Shows the next step and runs frames until its pointer command has played; false when it never ends.
	bool PlayNextStep(HeadlessEditor& headless)
	{
		editor::Workspace& workspace = *headless.m_Workspace;
		REQUIRE(editor::TourNext(workspace.m_Tour, *workspace.m_Document));

		for (u32 frame = 0; frame < MAX_STEP_FRAMES; ++frame)
		{
			RunFrame(headless);

			if (editor::IsTourPointerIdle(workspace.m_TourPointer, workspace.m_Tour))
			{
				// the input of the last frame is drawn in the frames after it
				RunFrames(headless, SETTLE_FRAMES);

				return true;
			}
		}

		return false;
	}

	// The value of the unlinked input `name` of the first node of the document.
	f32 FirstNodeInput(const editor::Workspace& workspace, const char* name)
	{
		const ui::GraphView view = workspace.m_Document->View();
		REQUIRE(view.m_Nodes.size() == 1);
		const ui::NodeRow& node = view.m_Nodes[0];
		const u32 first = node.m_FirstSocket + node.m_OutputCount;

		for (u32 socket = first; socket < first + node.m_InputCount; ++socket)
		{
			if (std::string(view.m_Sockets[socket].m_Name) == name)
			{
				return view.m_Sockets[socket].m_Value;
			}
		}

		FAIL("the node has no input called " << name);

		return 0.0f;
	}
} // namespace

TEST_CASE("TourPointerClicksThroughAMenuPath")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "menu",
		.m_Description = "",
		.m_Steps =
		{
			{
				.m_Title = "Grid",
				.m_Text = "",
				.m_Command = editor::TourCommand::CLICK,
				.m_Target = "Workspace/BeginMenu/View > Workspace/MenuItem/Grid",
			},
		},
	};

	StartTourFile(*headless, file);
	const bool wasShowingGrid = headless->m_Workspace->m_CanvasOptions.m_ShowGrid;

	REQUIRE(PlayNextStep(*headless));
	CHECK(headless->m_Workspace->m_CanvasOptions.m_ShowGrid != wasShowingGrid);
	CHECK(headless->m_Workspace->m_Tour.m_Error.empty());
}

TEST_CASE("TourPointerRunsAPaletteCommandAndPressesAKey")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "keys",
		.m_Description = "",
		.m_Steps =
		{
			{
				.m_Title = "Minimap",
				.m_Text = "",
				.m_Command = editor::TourCommand::RUN_COMMAND,
				.m_TypedText = "Toggle minimap",
			},
			{
				.m_Title = "Shortcuts",
				.m_Text = "",
				.m_Command = editor::TourCommand::PRESS_KEY,
				.m_Key = "F1",
			},
		},
	};

	StartTourFile(*headless, file);
	const bool wasShowingMinimap = headless->m_Workspace->m_CanvasOptions.m_ShowMinimap;

	REQUIRE(PlayNextStep(*headless));
	CHECK(headless->m_Workspace->m_CanvasOptions.m_ShowMinimap != wasShowingMinimap);

	REQUIRE(PlayNextStep(*headless));
	CHECK(headless->m_Workspace->m_IsShortcutsWindowOpen);
}

TEST_CASE("TourPointerDoesNotRepeatAStepAfterAnotherTourWasTurnedDown")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "one click",
		.m_Description = "",
		.m_Steps =
		{
			{
				.m_Title = "Grid",
				.m_Text = "",
				.m_Command = editor::TourCommand::CLICK,
				.m_Target = "Workspace/BeginMenu/View > Workspace/MenuItem/Grid",
			},
			{
				.m_Title = "The end",
				.m_Text = "",
			},
		},
	};

	StartTourFile(*headless, file);
	editor::Workspace& workspace = *headless->m_Workspace;
	const bool wasShowingGrid = workspace.m_CanvasOptions.m_ShowGrid;
	REQUIRE(PlayNextStep(*headless));
	REQUIRE(workspace.m_CanvasOptions.m_ShowGrid != wasShowingGrid);

	// another tour is chosen, and its question about the unsaved changes is answered with Cancel
	REQUIRE(editor::StartTour(workspace.m_Tour, file, true) == editor::TourStatus::NEEDS_SAVE_DECISION);
	RunFrame(*headless);
	editor::AnswerSaveDecision(workspace.m_Tour, false);
	REQUIRE(workspace.m_Tour.m_Status == editor::TourStatus::RUNNING);
	RunFrame(*headless);
	CHECK(editor::IsTourPointerIdle(workspace.m_TourPointer, workspace.m_Tour));

	RunFrames(*headless, MAX_STEP_FRAMES);
	CHECK(workspace.m_CanvasOptions.m_ShowGrid != wasShowingGrid);
}

TEST_CASE("TourPointerTypesIntoTheLibraryFilter")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "type",
		.m_Description = "",
		.m_Steps =
		{
			{
				.m_Title = "Filter",
				.m_Text = "",
				.m_Command = editor::TourCommand::TYPE_TEXT,
				.m_Target = "Workspace/InputTextWithHint/##library_filter",
				.m_TypedText = "noise",
			},
		},
	};

	StartTourFile(*headless, file);

	REQUIRE(PlayNextStep(*headless));
	CHECK(std::string(headless->m_Workspace->m_LibraryFilter) == "noise");
}

TEST_CASE("TourPointerDragsACardValueField")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "drag",
		.m_Description = "",
		.m_Steps =
		{
			AddValueNodeStep(),
			{
				.m_Title = "Drag the value",
				.m_Text = "",
				.m_Command = editor::TourCommand::DRAG,
				.m_Target = std::string("value:0:") + VALUE_INPUT_NAME,
				.m_DragOffset = { VALUE_DRAG_PIXELS, 0.0f },
			},
		},
	};

	StartTourFile(*headless, file);
	REQUIRE(PlayNextStep(*headless));
	const f32 before = FirstNodeInput(*headless->m_Workspace, VALUE_INPUT_NAME);

	REQUIRE(PlayNextStep(*headless));
	CHECK(FirstNodeInput(*headless->m_Workspace, VALUE_INPUT_NAME) > before);
	CHECK(headless->m_Workspace->m_Tour.m_Error.empty());
	// every button the pointer pressed is up again
	CHECK(headless->m_Workspace->m_TourPointer.m_HeldButton == -1);
}

// A card zoomed out this far draws no values, and a drag there would move the card.
TEST_CASE("TourPointerFindsNoValueFieldOnAFarCard")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "far drag",
		.m_Description = "",
		.m_Steps =
		{
			AddValueNodeStep(),
			{
				.m_Title = "Drag the value",
				.m_Text = "",
				.m_Command = editor::TourCommand::DRAG,
				.m_Target = std::string("value:0:") + VALUE_INPUT_NAME,
				.m_DragOffset = { VALUE_DRAG_PIXELS, 0.0f },
			},
		},
	};

	StartTourFile(*headless, file);
	REQUIRE(PlayNextStep(*headless));
	editor::Workspace& workspace = *headless->m_Workspace;
	const f32 before = FirstNodeInput(workspace, VALUE_INPUT_NAME);
	const ui::Vec2 position = workspace.m_Document->View().m_Nodes[0].m_Position;
	workspace.m_Canvas.m_View.m_Zoom = ui::CANVAS_LOD_LOW_ZOOM * 0.5f;

	REQUIRE(PlayNextStep(*headless));
	CHECK(workspace.m_Tour.m_Error.find("not in view") != std::string::npos);
	CHECK(FirstNodeInput(workspace, VALUE_INPUT_NAME) == before);
	CHECK(workspace.m_Document->View().m_Nodes[0].m_Position.x == position.x);
}

// The value changes from the first pixels of the drag on; the button is then held for a while.
TEST_CASE("TheTourWindowDoesNotTakeItsOwnDragForAnEditOfTheUser")
{
	constexpr i32 HOLD_FRAMES = 30;
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "held drag",
		.m_Description = "",
		.m_Steps =
		{
			AddValueNodeStep(),
			{
				.m_Title = "Drag the value",
				.m_Text = "",
				.m_Command = editor::TourCommand::DRAG,
				.m_Target = std::string("value:0:") + VALUE_INPUT_NAME,
				.m_DragOffset = { VALUE_DRAG_PIXELS, 0.0f },
				.m_HoldFrames = HOLD_FRAMES,
			},
		},
	};

	StartTourFile(*headless, file);
	REQUIRE(PlayNextStep(*headless));
	editor::Workspace& workspace = *headless->m_Workspace;
	const f32 before = FirstNodeInput(workspace, VALUE_INPUT_NAME);
	REQUIRE(editor::TourNext(workspace.m_Tour, *workspace.m_Document));
	u32 framesWithBack = 0;
	u32 framesWithReturn = 0;
	bool isIdle = false;

	for (u32 frame = 0; frame < MAX_STEP_FRAMES && !isIdle; ++frame)
	{
		RunFrame(*headless);
		framesWithBack += ui::FindWidgetRow(workspace.m_Widgets, "Workspace/Button/Back") != nullptr ? 1u : 0u;
		framesWithReturn += ui::FindWidgetRow(workspace.m_Widgets, "Workspace/Button/Return to the tour") != nullptr ? 1u : 0u;
		isIdle = editor::IsTourPointerIdle(workspace.m_TourPointer, workspace.m_Tour);
	}

	CHECK(isIdle);
	CHECK(FirstNodeInput(workspace, VALUE_INPUT_NAME) > before);
	CHECK(framesWithBack > 0);
	CHECK(framesWithReturn == 0);
}

TEST_CASE("BackAndNextShowThePointerEditOfAStepWithoutMakingItAgain")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	editor::Workspace& workspace = *headless->m_Workspace;
	const editor::TourFile file =
	{
		.m_Name = "drag and back",
		.m_Description = "",
		.m_Steps =
		{
			AddValueNodeStep(),
			{
				.m_Title = "Drag the value",
				.m_Text = "",
				.m_Command = editor::TourCommand::DRAG,
				.m_Target = std::string("value:0:") + VALUE_INPUT_NAME,
				.m_DragOffset = { VALUE_DRAG_PIXELS, 0.0f },
			},
			{ .m_Title = "Only text", .m_Text = "" },
		},
	};

	StartTourFile(*headless, file);
	REQUIRE(PlayNextStep(*headless));
	const f32 before = FirstNodeInput(workspace, VALUE_INPUT_NAME);
	REQUIRE(PlayNextStep(*headless));
	const f32 dragged = FirstNodeInput(workspace, VALUE_INPUT_NAME);
	REQUIRE(dragged > before);
	REQUIRE(PlayNextStep(*headless));
	const std::size_t stateCount = workspace.m_Document->History()->m_Steps.size();

	// back on the step of the drag: its edit is there and is not made a second time
	REQUIRE(editor::TourBack(workspace.m_Tour, *workspace.m_Document));
	RunFrames(*headless, REPLAY_FRAMES);
	CHECK(FirstNodeInput(workspace, VALUE_INPUT_NAME) == dragged);

	REQUIRE(editor::TourBack(workspace.m_Tour, *workspace.m_Document));
	RunFrames(*headless, REPLAY_FRAMES);
	CHECK(FirstNodeInput(workspace, VALUE_INPUT_NAME) == before);

	// forward again: the same states, no new ones
	REQUIRE(PlayNextStep(*headless));
	CHECK(FirstNodeInput(workspace, VALUE_INPUT_NAME) == dragged);
	CHECK(workspace.m_Document->History()->m_Steps.size() == stateCount);
	CHECK_FALSE(editor::IsTourOffPath(workspace.m_Tour, *workspace.m_Document));
}

TEST_CASE("TourPointerReportsATargetThatIsNotOnScreen")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "missing",
		.m_Description = "",
		.m_Steps =
		{
			{
				.m_Title = "Nothing there",
				.m_Text = "",
				.m_Command = editor::TourCommand::CLICK,
				.m_Target = "Workspace/Button/No such button",
			},
		},
	};

	StartTourFile(*headless, file);

	REQUIRE(PlayNextStep(*headless));
	CHECK(headless->m_Workspace->m_Tour.m_Error.find("No such button") != std::string::npos);
}

// A missing drag target must be reported: otherwise the drag looks like a click, and the tour step like a success.
TEST_CASE("TourPointerReportsADragTargetThatIsNotOnScreen")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	const editor::TourFile file =
	{
		.m_Name = "missing drag target",
		.m_Description = "",
		.m_Steps =
		{
			AddValueNodeStep(),
			{
				.m_Title = "Drag onto nothing",
				.m_Text = "",
				.m_Command = editor::TourCommand::DRAG,
				.m_Target = std::string("value:0:") + VALUE_INPUT_NAME,
				.m_DragTarget = "Workspace/Button/No such button",
			},
		},
	};

	StartTourFile(*headless, file);
	REQUIRE(PlayNextStep(*headless));
	const f32 before = FirstNodeInput(*headless->m_Workspace, VALUE_INPUT_NAME);

	REQUIRE(PlayNextStep(*headless));
	CHECK(headless->m_Workspace->m_Tour.m_Error.find("No such button") != std::string::npos);
	CHECK(headless->m_Workspace->m_TourPointer.m_HeldButton == -1);
	CHECK(FirstNodeInput(*headless->m_Workspace, VALUE_INPUT_NAME) == before);
}

TEST_CASE("TourPointerReportsAnExpectedWindowThatWasClosed")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	editor::Workspace& workspace = *headless->m_Workspace;
	editor::TourStep openShortcuts;
	openShortcuts.m_Title = "Shortcuts";
	openShortcuts.m_Command = editor::TourCommand::PRESS_KEY;
	openShortcuts.m_Key = "F1";
	openShortcuts.m_Expect = "window:Keyboard shortcuts";
	editor::TourStep other = openShortcuts;
	other.m_Key = "Home";
	const editor::TourFile file =
	{
		.m_Name = "expect",
		.m_Description = "",
		.m_Steps = { openShortcuts, other },
	};

	const auto hasWarning = [&workspace]()
	{
		return std::any_of
		(
			workspace.m_Log.begin(),
			workspace.m_Log.end(),
			[](const auto& line)
			{
				return std::string(line.m_Text).find("is not on screen") != std::string::npos;
			}
		);
	};

	StartTourFile(*headless, file);
	REQUIRE(PlayNextStep(*headless));
	REQUIRE(workspace.m_IsShortcutsWindowOpen);
	CHECK(!hasWarning());

	// the window is known to Dear ImGui after it was closed
	workspace.m_IsShortcutsWindowOpen = false;
	RunFrames(*headless, SETTLE_FRAMES);
	REQUIRE(PlayNextStep(*headless));
	REQUIRE(!workspace.m_IsShortcutsWindowOpen);
	CHECK(hasWarning());
}

TEST_CASE("TheFirstStepOfATourOpensItsPanelAgainAfterBack")
{
	const std::unique_ptr<HeadlessEditor> headless = std::make_unique<HeadlessEditor>();
	editor::Workspace& workspace = *headless->m_Workspace;
	editor::TourStep openHistory;
	openHistory.m_Title = "History";
	openHistory.m_OpenPanel = "history";
	const editor::TourFile file =
	{
		.m_Name = "panel",
		.m_Description = "",
		.m_Steps = { openHistory, AddValueNodeStep() },
	};

	const auto isHistoryFocused = []()
	{
		const ImGuiWindow* const focused = ImGui::GetCurrentContext()->NavWindow;

		return focused != nullptr && std::string_view(focused->Name) == "History";
	};

	StartTourFile(*headless, file);
	REQUIRE(PlayNextStep(*headless));
	CHECK(isHistoryFocused());
	REQUIRE(editor::TourBack(workspace.m_Tour, *workspace.m_Document));
	RunFrames(*headless, SETTLE_FRAMES);
	ImGui::SetWindowFocus("Log");
	RunFrames(*headless, SETTLE_FRAMES);
	REQUIRE(!isHistoryFocused());
	REQUIRE(PlayNextStep(*headless));
	CHECK(isHistoryFocused());
}
