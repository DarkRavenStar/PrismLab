// Source/Editor/Tests/HistoryTourTests.cpp
// Headless tests of the documents' undo tree and of the guided tour.
//
// History, on both document backends (engine::graph and plain arrays):
//   - An edit after an undo keeps the undone branch.
//   - A jump across branches restores the exact view.
//   - Saving marks the state.
//
// Tour:
//   - The bundled tour runs on a fresh document step by step.
//   - Each Next is one undoable step, Back goes to the state before, Next again replays instead of growing new branches.
//   - Its undo / branch / jump steps leave the tree it describes.
//   - The unsaved-work guard asks before a tour.
//
// Guards:
//   - An edit between steps is detected and can be left as a branch.
//
// Every bundled tour (Help > Tours):
//   - Reads, plays to its end and back without an error in a whole editor frame, applying its panel setups.
//   - The brushed copper tour builds the same graph as Examples/01_BrushedCopper.mtlx.
//
// Tour commands and file check:
//   - SET_VALUE writes typed values (float, int, bool, vector, colour) and refuses a type the input does not have.
//   - The file check refuses bad values, highlights and panel setups.
//
// Also here, for the headless editor frames:
//   - A node move a canvas reports with a refused insert.
//   - The viewport's double click.
//   - The menu items of recent files.
//   - The Inspector's reset button of a vector input.

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "imgui_internal.h"

#include "Editor/Document.h"
#include "Editor/DocumentFile.h"
#include "Editor/DocumentSave.h"
#include "Editor/GraphDocument.h"
#include "Editor/HistoryPanel.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MaterialXFile.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Tour.h"
#include "Editor/Workspace.h"
#include "Material/NodeCatalog.h"
#include "Reflect/Registry.h"
#include "Scene/Scene.h"
#include "UI/Canvas.h"
#include "UI/Theme.h"
#include "UI/Tooltip.h"
#include "UI/WidgetTable.h"
#include "Undo/HistoryRows.h"
#include "Undo/UndoHistory.h"
#include "Undo/UndoRows.h"

TEST_CASE("TourRejectsNonFiniteNodePositions")
{
	const char* texts[] =
	{
		R"({"m_Steps":[{"m_Command":"ADD_NODE","m_Position":[null,0]}]})",
		R"({"m_Steps":[{"m_Command":"ADD_NODE"},{"m_Command":"MOVE_NODE","m_Node":0,"m_Position":[0,null]}]})",
	};

	for (const char* text : texts)
	{
		reflect::Registry registry = reflect::MakeRegistry();
		editor::RegisterEditorReflection(registry);
		editor::TourFile file;
		std::string error;
		CHECK_FALSE(editor::ReadTourText(registry, text, file, &error));
		CHECK(error.find("m_Position") != std::string::npos);
	}
}

TEST_CASE("WorkspaceLogKeepsLongMessages")
{
	const auto workspace = std::make_unique<editor::Workspace>();
	const std::string path(512, 'p');
	editor::LogToWorkspace(*workspace, editor::LogLevel::WARN, "Open %s: %s", path.c_str(), "reason");
	REQUIRE(workspace->m_Log.size() == 1);
	CHECK(workspace->m_Log.back().m_Text == "Open " + path + ": reason");
}

namespace
{
	// GraphDocument (engine::graph), MockDocument (plain arrays)
	constexpr bool BACKENDS[] =
	{
		true,
		false,
	};
	constexpr u32 BASICS_STEP_COUNT = 13;
	constexpr u32 BASICS_NODE_COUNT = 4;
	constexpr u32 BASICS_LINK_COUNT = 3;
	constexpr u32 SURFACE_NODE = 2; // tour node number of the OpenPbrSurface
	constexpr u32 STEP_GLOSSY = 8; // specular_roughness 0.15
	constexpr u32 STEP_JUMP = 11; // back to step 8's state
	constexpr f32 DEFAULT_ROUGHNESS = 0.3f;
	constexpr f32 GLOSSY_ROUGHNESS = 0.15f;
	constexpr f32 ROUGH_ROUGHNESS = 0.8f;
	constexpr f32 DISPLAY_WIDTH = 1600.0f;
	constexpr f32 DISPLAY_HEIGHT = 900.0f;
	constexpr f32 FRAMES_PER_SECOND = 60.0f;
	// the dock layout and the tour window take some frames to appear
	constexpr u32 SETTLE_FRAMES = 6;
	// two seconds at Dear ImGui's default frame time, past its hover delay
	constexpr u32 TOOLTIP_HOVER_FRAMES = 120;
	// the shortest headless run: the frames after which the startup options are applied
	constexpr u32 STARTUP_RUN_FRAMES = 3;
	// a link index far past the links of the documents of these tests
	constexpr u32 MISSING_LINK = 1000;
	// how far past the last node of a document the node numbers that no longer exist start
	constexpr u32 MISSING_NODE_OFFSET = 5;
	// a socket number no node has, put into the Inspector's list to tell a list that was kept from one that was computed again
	constexpr u32 RESETTABLE_MARKER = 100000;
	constexpr u32 SCRATCH_SERIAL = 3; // the document serial of the Inspector's list tests
	// the values of StressPanel::m_DisplayMode (the panel has no enum for them)
	constexpr i32 STRESS_DISPLAY_MAP = 0;
	constexpr i32 STRESS_DISPLAY_3D = 1;

	const reflect::Registry& Registry()
	{
		static reflect::Registry registry = []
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

	// An ImGui context without a window or a renderer backend, for the tests that draw editor frames. Declare it before
	// the workspace, so that it outlives it.
	struct HeadlessUI
	{
		HeadlessUI()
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

	// One frame of the whole editor without a renderer backend.
	void DrawEditorFrame(editor::Workspace& workspace)
	{
		ImGui::NewFrame();
		editor::DrawWorkspace(workspace, FRAMES_PER_SECOND);
		ImGui::Render();
	}

	ImGuiWindow* FindWindowNamed(const char* part)
	{
		for (ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
		{
			if (std::strstr(window->Name, part) != nullptr && window->WasActive)
			{
				return window;
			}
		}

		return nullptr;
	}

	// A finger pressed at `start`, moved up by `distance` pixels over a few frames, then lifted.
	void SwipeUpFrom(editor::Workspace& workspace, ImVec2 start, f32 distance)
	{
		constexpr u32 MOVE_FRAMES = 4;
		ImGuiIO& io = ImGui::GetIO();
		io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
		io.AddMousePosEvent(start.x, start.y);
		DrawEditorFrame(workspace);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		DrawEditorFrame(workspace);

		for (u32 frame = 1; frame <= MOVE_FRAMES; ++frame)
		{
			io.AddMousePosEvent(start.x, start.y - distance * static_cast<f32>(frame) / static_cast<f32>(MOVE_FRAMES));
			DrawEditorFrame(workspace);
		}

		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		DrawEditorFrame(workspace);
		DrawEditorFrame(workspace);
	}

	void SwipeUp(editor::Workspace& workspace, const ImGuiWindow& list, f32 distance)
	{
		SwipeUpFrom(workspace, list.InnerRect.GetCenter(), distance);
	}

	// The bundled tour `fileStem`, read and checked; an empty file (with the reason printed) when it cannot be read.
	editor::TourFile LoadBundledTour(const char* fileStem)
	{
		editor::TourFile file;
		std::string error;
		const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + fileStem + editor::TOUR_FILE_EXTENSION;

		if (!editor::ReadTourFile(Registry(), path.c_str(), file, &error))
		{
			std::fprintf(stderr, "tour %s: %s\n", fileStem, error.c_str());
		}

		return file;
	}

	// What a graph is, independent of node order and keys: the node titles, the links as "node.output > node.input", and
	// the value of every unlinked input as "node.input" -> text.
	struct GraphSummary
	{
		std::multiset<std::string> m_Nodes;
		std::multiset<std::string> m_Links;
		std::map<std::string, std::string> m_Inputs;
	};

	// "title.socket" of view socket `socket`.
	std::string SocketPath(const ui::GraphView& view, u32 socket)
	{
		for (const ui::NodeRow& node : view.m_Nodes)
		{
			if (socket >= node.m_FirstSocket && socket < node.m_FirstSocket + node.m_OutputCount + node.m_InputCount)
			{
				return std::string(node.m_Title) + "." + view.m_Sockets[socket].m_Name;
			}
		}

		return "?";
	}

	std::string ValueText(const ui::SocketRow& row)
	{
		char text[96];

		if (row.m_Type == ui::SocketType::COLOR)
		{
			std::snprintf
			(
				text,
				sizeof(text),
				"color %.4f %.4f %.4f",
				static_cast<double>(row.m_Color.r),
				static_cast<double>(row.m_Color.g),
				static_cast<double>(row.m_Color.b)
			);
		}
		else if (row.m_Type == ui::SocketType::VECTOR)
		{
			std::snprintf
			(
				text,
				sizeof(text),
				"vector %.4f %.4f %.4f",
				static_cast<double>(row.m_Vector[0]),
				static_cast<double>(row.m_Vector[1]),
				static_cast<double>(row.m_Vector[2])
			);
		}
		else
		{
			std::snprintf(text, sizeof(text), "%.4f", static_cast<double>(row.m_Value));
		}

		return text;
	}

	GraphSummary Summarize(const editor::IDocument& document)
	{
		GraphSummary summary;
		const ui::GraphView view = document.View();
		std::vector<u8> isLinked(view.m_Sockets.size(), 0);

		for (const ui::LinkRow& link : view.m_Links)
		{
			summary.m_Links.insert(SocketPath(view, link.m_FromSocket) + " > " + SocketPath(view, link.m_ToSocket));

			isLinked[link.m_ToSocket] = 1;
		}

		for (const ui::NodeRow& node : view.m_Nodes)
		{
			summary.m_Nodes.insert(node.m_Title);
			const u32 firstInput = node.m_FirstSocket + node.m_OutputCount;

			for (u32 socket = firstInput; socket < firstInput + node.m_InputCount; ++socket)
			{
				if (isLinked[socket] == 0 && view.m_Sockets[socket].m_HasValue)
				{
					summary.m_Inputs[SocketPath(view, socket)] = ValueText(view.m_Sockets[socket]);
				}
			}
		}

		return summary;
	}

	// View index of the first node of catalogue type `type`, or INVALID_INDEX.
	u32 FirstNodeOfType(const editor::IDocument& document, u32 type)
	{
		for (u32 node = 0; node < document.View().m_Nodes.size(); ++node)
		{
			if (document.NodeTypeIndex(node) == type)
			{
				return node;
			}
		}

		return ui::INVALID_INDEX;
	}

	// View index of input `name` of view node `node`, or INVALID_INDEX.
	u32 InputSocket(const editor::IDocument& document, u32 node, const char* name)
	{
		const ui::GraphView view = document.View();
		const ui::NodeRow& row = view.m_Nodes[node];

		for (u32 i = row.m_FirstSocket + row.m_OutputCount; i < row.m_FirstSocket + row.m_OutputCount + row.m_InputCount; ++i)
		{
			if (std::strcmp(view.m_Sockets[i].m_Name, name) == 0)
			{
				return i;
			}
		}

		return ui::INVALID_INDEX;
	}

	editor::TourFile LoadBasicsTour()
	{
		return LoadBundledTour("NodeEditorBasics");
	}

	// Value of the input called `name` of view node `node`.
	f32 InputValue(const editor::IDocument& document, u32 node, const char* name)
	{
		const ui::GraphView view = document.View();
		const ui::NodeRow& row = view.m_Nodes[node];

		for (u32 i = row.m_FirstSocket + row.m_OutputCount; i < row.m_FirstSocket + row.m_OutputCount + row.m_InputCount; ++i)
		{
			if (std::strcmp(view.m_Sockets[i].m_Name, name) == 0)
			{
				return view.m_Sockets[i].m_Value;
			}
		}

		return -1.0f;
	}

	u32 TypeIndex(const editor::IDocument& document, const char* name)
	{
		for (u32 i = 0; i < document.NodeTypes().size(); ++i)
		{
			if (std::strcmp(document.NodeTypes()[i].m_Name, name) == 0)
			{
				return i;
			}
		}

		return ui::INVALID_INDEX;
	}

	// Positions of every node: the part of the view the tests compare after jumps.
	std::vector<ui::Vec2> Positions(const editor::IDocument& document)
	{
		std::vector<ui::Vec2> positions;

		for (const ui::NodeRow& row : document.View().m_Nodes)
		{
			positions.push_back(row.m_Position);
		}

		return positions;
	}

	bool HasLink(const ui::GraphView& view, u32 outputSocket, u32 inputSocket)
	{
		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_FromSocket == outputSocket && link.m_ToSocket == inputSocket)
			{
				return true;
			}
		}

		return false;
	}

	bool SamePositions(const std::vector<ui::Vec2>& a, const std::vector<ui::Vec2>& b)
	{
		if (a.size() != b.size())
		{
			return false;
		}

		for (std::size_t i = 0; i < a.size(); ++i)
		{
			if (a[i].x != b[i].x || a[i].y != b[i].y)
			{
				return false;
			}
		}

		return true;
	}

	// What one frame with a window that holds a single path menu item showed.
	struct PathItemFrame
	{
		bool m_IsChosen = false;
		// drawn by the item: four per visible character while nothing highlights it
		int m_AddedVertexCount = 0;
		ImVec2 m_ItemCorner;
		f32 m_ItemRight = 0.0f;
	};

	PathItemFrame DrawPathItemFrame(const char* path)
	{
		PathItemFrame frame;
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
		ImGui::Begin("Paths", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
		const int vertexCountBefore = ImGui::GetWindowDrawList()->VtxBuffer.Size;
		frame.m_IsChosen = editor::DrawPathMenuItem(path);
		frame.m_AddedVertexCount = ImGui::GetWindowDrawList()->VtxBuffer.Size - vertexCountBefore;
		frame.m_ItemCorner = ImGui::GetItemRectMin();
		frame.m_ItemRight = ImGui::GetItemRectMax().x;
		ImGui::End();
		ImGui::Render();

		return frame;
	}

	// A document whose node insert fails after it has moved the node, as when a half-done step cannot be taken back.
	class HalfInsertingDocument final : public editor::GraphDocument
	{
	public:
		HalfInsertingDocument()
			: editor::GraphDocument("half insert") {}

		bool InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta) override
		{
			editor::GraphDocument::MoveSelection(std::span<const u32>(&insert.m_Node, 1), {}, delta);

			return false;
		}
	};

	// What the canvas reports when `node` is dragged by `delta` and dropped on a link, here one the document does not
	// have, so that it refuses the insert.
	ui::CanvasEvents RefusedInsertEvents(u32 node, ui::Vec2 delta)
	{
		ui::CanvasEvents events;
		events.m_MovedNodes = { node };
		events.m_MoveDelta = delta;
		events.m_NodeInsert =
		{
			.m_Link = MISSING_LINK,
			.m_Node = node,
			.m_InputSocket = 0,
			.m_OutputSocket = 0,
		};

		return events;
	}
} // namespace

TEST_CASE("ARefusedNodeInsertIsLoggedAndTheNodeMovesOnce")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		workspace->m_Document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(workspace->m_Document != nullptr);
		const u32 value = TypeIndex(*workspace->m_Document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		const u32 node = workspace->m_Document->AddNode(value, { .x = 0.0f, .y = 0.0f });

		editor::ApplyNodeMove(*workspace, RefusedInsertEvents(node, { .x = 40.0f, .y = 20.0f }));
		const ui::Vec2 expectedPosition = { .x = 40.0f, .y = 20.0f };
		CHECK(workspace->m_Document->View().m_Nodes[node].m_Position == expectedPosition);
		REQUIRE(workspace->m_Log.size() == 1);
		CHECK(workspace->m_Log[0].m_Level == editor::LogLevel::WARN);
	}
}

TEST_CASE("ANodeMovedByARefusedInsertIsNotMovedAgain")
{
	std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	workspace->m_Document = std::make_unique<HalfInsertingDocument>();
	const u32 node = workspace->m_Document->AddNode(0, { .x = 0.0f, .y = 0.0f });

	editor::ApplyNodeMove(*workspace, RefusedInsertEvents(node, { .x = 40.0f, .y = 20.0f }));
	const ui::Vec2 expectedPosition = { .x = 40.0f, .y = 20.0f };
	CHECK(workspace->m_Document->View().m_Nodes[node].m_Position == expectedPosition);
}

TEST_CASE("AnAddedLinkIsMadeAndLoggedFromAFreshView")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		workspace->m_Document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(workspace->m_Document != nullptr);
		const u32 value = TypeIndex(*workspace->m_Document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		const u32 source = workspace->m_Document->AddNode(value, { .x = 0.0f, .y = 0.0f });
		const u32 target = workspace->m_Document->AddNode(value, { .x = 600.0f, .y = 0.0f });
		const ui::GraphView added = workspace->m_Document->View();
		const u32 sourceOutput = added.m_Nodes[source].m_FirstSocket;
		const u32 targetInput = added.m_Nodes[target].m_FirstSocket + added.m_Nodes[target].m_OutputCount;
		ui::CanvasEvents events;
		events.m_AddedLinks =
		{
			{ .m_FromSocket = sourceOutput, .m_ToSocket = targetInput },
		};

		editor::ApplyAddedLinks(*workspace, events);
		CHECK(HasLink(workspace->m_Document->View(), sourceOutput, targetInput));
		REQUIRE(workspace->m_Log.size() == 1);
		CHECK(workspace->m_Log[0].m_Level == editor::LogLevel::INFO);
		CHECK(workspace->m_Log[0].m_Text.find("Connected ") == 0);
	}
}

TEST_CASE("AnAddedLinkThatWouldCloseALoopIsRefusedWithThatReason")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		workspace->m_Document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(workspace->m_Document != nullptr);
		const u32 value = TypeIndex(*workspace->m_Document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		const u32 first = workspace->m_Document->AddNode(value, { .x = 0.0f, .y = 0.0f });
		const u32 second = workspace->m_Document->AddNode(value, { .x = 600.0f, .y = 0.0f });
		const ui::GraphView added = workspace->m_Document->View();
		const u32 firstOutput = added.m_Nodes[first].m_FirstSocket;
		const u32 firstInput = firstOutput + added.m_Nodes[first].m_OutputCount;
		const u32 secondOutput = added.m_Nodes[second].m_FirstSocket;
		const u32 secondInput = secondOutput + added.m_Nodes[second].m_OutputCount;
		REQUIRE(workspace->m_Document->Connect(firstOutput, secondInput));
		ui::CanvasEvents events;
		events.m_AddedLinks =
		{
			{ .m_FromSocket = secondOutput, .m_ToSocket = firstInput },
		};

		editor::ApplyAddedLinks(*workspace, events);
		CHECK(workspace->m_Document->View().m_Links.size() == 1);
		REQUIRE(workspace->m_Log.size() == 1);
		CHECK(workspace->m_Log[0].m_Level == editor::LogLevel::WARN);
		CHECK(workspace->m_Log[0].m_Text.find("loop") != std::string::npos);
	}
}

TEST_CASE("AnAddedLinkToASocketThatIsGoneIsRefusedWithAWarning")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		workspace->m_Document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(workspace->m_Document != nullptr);
		const u32 value = TypeIndex(*workspace->m_Document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		const u32 source = workspace->m_Document->AddNode(value, { .x = 0.0f, .y = 0.0f });
		const u32 gone = static_cast<u32>(workspace->m_Document->View().m_Sockets.size()) + 5;
		ui::CanvasEvents events;
		events.m_AddedLinks =
		{
			{
				.m_FromSocket = workspace->m_Document->View().m_Nodes[source].m_FirstSocket,
				.m_ToSocket = gone,
			},
		};

		editor::ApplyAddedLinks(*workspace, events);
		CHECK(workspace->m_Document->View().m_Links.empty());
		REQUIRE(workspace->m_Log.size() == 1);
		CHECK(workspace->m_Log[0].m_Level == editor::LogLevel::WARN);
	}
}

// A missing node must not clear the active flag of every node or record a step (a revision).
TEST_CASE("ANewActiveNodeThatDoesNotExistChangesNothingAndRecordsNoStep")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		workspace->m_Document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(workspace->m_Document != nullptr);
		editor::IDocument& document = *workspace->m_Document;
		const u32 value = TypeIndex(document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		const u32 first = document.AddNode(value, { .x = 0.0f, .y = 0.0f });
		const u32 second = document.AddNode(value, { .x = 300.0f, .y = 0.0f });
		document.SetActiveNode(first);
		REQUIRE((document.View().m_Nodes[first].m_Flags & ui::NODE_ACTIVE) != 0);
		const u32 revisionBefore = document.Revision();
		const u32 missingNode = static_cast<u32>(document.View().m_Nodes.size()) + MISSING_NODE_OFFSET;

		editor::ApplyNewActiveNode(*workspace, missingNode);
		CHECK(document.Revision() == revisionBefore);
		CHECK((document.View().m_Nodes[first].m_Flags & ui::NODE_ACTIVE) != 0);
		CHECK(workspace->m_Log.empty());

		// a node that exists becomes the active one, and the log says which
		editor::ApplyNewActiveNode(*workspace, second);
		CHECK(document.Revision() != revisionBefore);
		CHECK((document.View().m_Nodes[second].m_Flags & ui::NODE_ACTIVE) != 0);
		CHECK((document.View().m_Nodes[first].m_Flags & ui::NODE_ACTIVE) == 0);
		REQUIRE(workspace->m_Log.size() == 1);
		CHECK(workspace->m_Log[0].m_Text.find("Preview shows ") == 0);
	}
}

namespace
{
	// True when the marker the test put into the Inspector's resettable list is still there: the list was not computed again.
	bool HasResettableMarker(const editor::PanelScratch& scratch)
	{
		return std::find(scratch.m_ResettableInputs.begin(), scratch.m_ResettableInputs.end(), RESETTABLE_MARKER) !=
			scratch.m_ResettableInputs.end();
	}

	// A document of the empty scene with two Value nodes (node 0 and node 1); the same steps give the same revision.
	std::unique_ptr<editor::IDocument> MakeTwoValueNodes(bool useGraph)
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 value = TypeIndex(*document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		document->AddNode(value, { .x = 0.0f, .y = 0.0f });
		document->AddNode(value, { .x = 300.0f, .y = 0.0f });

		return document;
	}
} // namespace

// Without the key (document, revision, node) the lists are either computed every frame or never again after an edit.
TEST_CASE("TheInspectorKeepsItsResettableListsUntilTheDocumentTheRevisionOrTheNodeChanges")
{
	for (bool useGraph : BACKENDS)
	{
		const std::unique_ptr<editor::IDocument> document = MakeTwoValueNodes(useGraph);
		editor::PanelScratch scratch;
		editor::RefreshResettableInputs(*document, SCRATCH_SERIAL, document->View(), 0, scratch);
		REQUIRE(scratch.m_HasResettableInputs);
		CHECK(!HasResettableMarker(scratch));

		// the same key: the lists of the last call stay (a marker added to them is still there)
		scratch.m_ResettableInputs.push_back(RESETTABLE_MARKER);
		scratch.m_SocketsToReset.push_back(RESETTABLE_MARKER);
		editor::RefreshResettableInputs(*document, SCRATCH_SERIAL, document->View(), 0, scratch);
		CHECK(HasResettableMarker(scratch));
		CHECK(scratch.m_SocketsToReset.empty());

		// another node
		editor::RefreshResettableInputs(*document, SCRATCH_SERIAL, document->View(), 1, scratch);
		CHECK(!HasResettableMarker(scratch));

		// another document serial
		scratch.m_ResettableInputs.push_back(RESETTABLE_MARKER);
		editor::RefreshResettableInputs(*document, SCRATCH_SERIAL + 1, document->View(), 1, scratch);
		CHECK(!HasResettableMarker(scratch));

		// an edit moves the revision
		scratch.m_ResettableInputs.push_back(RESETTABLE_MARKER);
		const u32 revisionBefore = document->Revision();
		document->SetActiveNode(0);
		REQUIRE(document->Revision() != revisionBefore);
		editor::RefreshResettableInputs(*document, SCRATCH_SERIAL + 1, document->View(), 1, scratch);
		CHECK(!HasResettableMarker(scratch));
	}
}

// A document swapped in without a serial bump, with the same revision and node, must not reuse the lists of the old one.
TEST_CASE("TheInspectorComputesItsResettableListsAgainForAnotherDocumentAtTheSameRevision")
{
	for (bool useGraph : BACKENDS)
	{
		const std::unique_ptr<editor::IDocument> before = MakeTwoValueNodes(useGraph);
		const std::unique_ptr<editor::IDocument> after = MakeTwoValueNodes(useGraph);
		REQUIRE(before->Revision() == after->Revision());
		editor::PanelScratch scratch;
		editor::RefreshResettableInputs(*before, SCRATCH_SERIAL, before->View(), 0, scratch);
		scratch.m_ResettableInputs.push_back(RESETTABLE_MARKER);

		editor::RefreshResettableInputs(*after, SCRATCH_SERIAL, after->View(), 0, scratch);
		CHECK(!HasResettableMarker(scratch));
		CHECK(scratch.m_ResettableDocument == after.get());
	}
}

TEST_CASE("ADoubleClickOnTheViewportReachesThePreviewInput")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const editor::ViewportSlot& slot = workspace->m_Viewport;
	const ui::Vec2 point = slot.m_PanelOrigin + ui::Vec2{ .x = 120.0f, .y = 80.0f };
	ImGuiIO& io = ImGui::GetIO();
	io.AddMousePosEvent(point.x, point.y);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	REQUIRE(slot.m_Input.m_IsHovered);

	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	CHECK(!slot.m_Input.m_WasDoubleClicked);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	CHECK(slot.m_Input.m_WasDoubleClicked);
}

TEST_CASE("ARecentPathWithTwoHashSignsIsShownWholeAndCanBeChosen")
{
	const HeadlessUI headless;
	const char* const path = "folder/##draft.prismdoc"; // no spaces: every character is drawn
	DrawPathItemFrame(path);
	const PathItemFrame shown = DrawPathItemFrame(path);
	CHECK(shown.m_AddedVertexCount == static_cast<int>(std::strlen(path)) * 4);

	ImGuiIO& io = ImGui::GetIO();
	io.AddMousePosEvent(shown.m_ItemCorner.x + 4.0f, shown.m_ItemCorner.y + 4.0f);
	DrawPathItemFrame(path);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawPathItemFrame(path);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	CHECK(DrawPathItemFrame(path).m_IsChosen);
}

// A menu is at most as wide as the main window; a longer line would lose its end, the file's name.
TEST_CASE("ARecentFileWithALongPathShowsTheWholePath")
{
	constexpr u32 FOLDER_LENGTH = 400;
	const HeadlessUI headless;
	const std::string path = std::string(FOLDER_LENGTH, 'a') + "/draft.prismdoc"; // no spaces: every character is drawn
	DrawPathItemFrame(path.c_str());
	const PathItemFrame shown = DrawPathItemFrame(path.c_str());
	CHECK(shown.m_AddedVertexCount == static_cast<int>(path.size()) * 4);
	CHECK(shown.m_ItemRight <= DISPLAY_WIDTH);
}

TEST_CASE("DocumentsKeepTheUndoneBranchAndJumpAcrossIt")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE((document != nullptr && document->History() != nullptr));
		const u32 value = TypeIndex(*document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		const u32 first = document->AddNode(value, { .x = 0.0f, .y = 0.0f });
		document->AddNode(value, { .x = 300.0f, .y = 0.0f });
		const u32 twoNodes = document->History()->m_Current;
		const u32 node = first;
		document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 50.0f, .y = 0.0f });
		const u32 moved = document->History()->m_Current;
		const std::vector<ui::Vec2> movedPositions = Positions(*document);
		REQUIRE(document->Undo());
		CHECK(document->History()->m_Current == twoNodes);
		// a second branch from "two nodes"
		document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 80.0f });

		const u32 branch = document->History()->m_Current;
		const std::vector<ui::Vec2> branchPositions = Positions(*document);
		CHECK(branch != moved);
		CHECK(undo::ChildCount(*document->History(), twoNodes) == 2);
		CHECK(!document->CanRedo());

		REQUIRE(document->JumpToStep(moved));
		CHECK(SamePositions(Positions(*document), movedPositions));
		REQUIRE(document->JumpToStep(branch));
		CHECK(SamePositions(Positions(*document), branchPositions));
		REQUIRE(document->JumpToStep(undo::ROOT_STEP));
		CHECK(document->View().m_Nodes.empty());
		REQUIRE(document->JumpToStep(moved)); // the nodes come back, on the first branch
		CHECK(SamePositions(Positions(*document), movedPositions));
		CHECK(!document->JumpToStep(undo::StepCount(*document->History())));
	}
}

TEST_CASE("TheViewNamesTheDocumentRevision")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("material", useGraph);
		REQUIRE(document != nullptr);
		const u32 node = 0;
		document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });
		const u32 edited = document->View().m_Revision;
		CHECK(edited == document->Revision());
		REQUIRE(document->Undo());
		// the same rows and counts, but an index kept across this may not be trusted
		REQUIRE(document->Redo());

		CHECK(document->View().m_Revision != edited);
		CHECK(document->View().m_Revision == document->Revision());
	}
}

TEST_CASE("RemovingSeveralLinksIsOneUndoStep")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("material", useGraph);
		REQUIRE(document != nullptr);
		const std::size_t linkCount = document->View().m_Links.size();
		REQUIRE(linkCount > 2);
		const u32 links[] = { 1, 2 };

		document->DisconnectLinks(links);
		CHECK(document->View().m_Links.size() == linkCount - 2);
		REQUIRE(document->Undo());
		CHECK(document->View().m_Links.size() == linkCount);
		CHECK(!document->CanUndo());
	}
}

TEST_CASE("PuttingANodeIntoALinkIsOneUndoStep")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 value = TypeIndex(*document, "Value");
		const u32 math = TypeIndex(*document, "Math");
		REQUIRE(value != ui::INVALID_INDEX);
		REQUIRE(math != ui::INVALID_INDEX);
		const u32 source = document->AddNode(value, { .x = 0.0f, .y = 0.0f });
		const u32 target = document->AddNode(value, { .x = 600.0f, .y = 0.0f });
		const u32 inserted = document->AddNode(math, { .x = 300.0f, .y = 300.0f });
		const ui::GraphView added = document->View();
		const u32 sourceOutput = added.m_Nodes[source].m_FirstSocket;
		const u32 targetInput = added.m_Nodes[target].m_FirstSocket + added.m_Nodes[target].m_OutputCount;
		const ui::LinkInsert insert =
		{
			.m_Link = 0,
			.m_Node = inserted,
			.m_InputSocket = added.m_Nodes[inserted].m_FirstSocket + added.m_Nodes[inserted].m_OutputCount,
			.m_OutputSocket = added.m_Nodes[inserted].m_FirstSocket,
		};

		REQUIRE(document->Connect(sourceOutput, targetInput));
		const std::vector<ui::Vec2> before = Positions(*document);

		REQUIRE(document->InsertNodeInLink(insert, { 0.0f, -300.0f }));
		const ui::GraphView view = document->View();
		const ui::Vec2 expectedPosition = { .x = 300.0f, .y = 0.0f };
		CHECK(view.m_Nodes[inserted].m_Position == expectedPosition);
		CHECK(view.m_Links.size() == 2);
		CHECK(HasLink(view, sourceOutput, insert.m_InputSocket));
		CHECK(HasLink(view, insert.m_OutputSocket, targetInput));

		REQUIRE(document->Undo());
		CHECK(SamePositions(Positions(*document), before));
		CHECK(document->View().m_Links.size() == 1);
		CHECK(HasLink(document->View(), sourceOutput, targetInput));
	}
}

TEST_CASE("ARefusedNodeInsertChangesNothing")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		const u32 value = TypeIndex(*document, "Value");
		const u32 emission = TypeIndex(*document, "Emission");
		REQUIRE(value != ui::INVALID_INDEX);
		REQUIRE(emission != ui::INVALID_INDEX);
		const u32 source = document->AddNode(value, { .x = 0.0f, .y = 0.0f });
		const u32 target = document->AddNode(value, { .x = 600.0f, .y = 0.0f });
		const u32 inserted = document->AddNode(emission, { .x = 300.0f, .y = 300.0f });
		const ui::GraphView added = document->View();
		const u32 sourceOutput = added.m_Nodes[source].m_FirstSocket;
		const u32 targetInput = added.m_Nodes[target].m_FirstSocket + added.m_Nodes[target].m_OutputCount;
		// The float link can feed Strength, but the shader output cannot feed the float input after it.
		const ui::LinkInsert insert =
		{
			.m_Link = 0,
			.m_Node = inserted,
			.m_InputSocket = added.m_Nodes[inserted].m_FirstSocket + added.m_Nodes[inserted].m_OutputCount + 1,
			.m_OutputSocket = added.m_Nodes[inserted].m_FirstSocket,
		};

		REQUIRE(document->Connect(sourceOutput, targetInput));
		const std::vector<ui::Vec2> before = Positions(*document);

		CHECK(!document->InsertNodeInLink(insert, { 0.0f, -300.0f }));
		CHECK(SamePositions(Positions(*document), before));
		CHECK(document->View().m_Links.size() == 1);
		CHECK(HasLink(document->View(), sourceOutput, targetInput));
		CHECK(std::strcmp(document->UndoLabel(), "Connect") == 0);
	}
}

TEST_CASE("SavedStateTracksTheTreeNotTheEditCount")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("material", useGraph);
		REQUIRE(document != nullptr);
		CHECK(!document->IsModified()); // a built scene starts saved
		const u32 node = 0;
		document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });
		CHECK(document->IsModified());
		document->MarkSaved();
		CHECK(!document->IsModified());
		REQUIRE(document->Undo());
		CHECK(document->IsModified());
		REQUIRE(document->Redo());
		CHECK(!document->IsModified());
	}
}

TEST_CASE("TourFileReadsAndChecksItsSteps")
{
	const editor::TourFile file = LoadBasicsTour();
	REQUIRE(file.m_Steps.size() == BASICS_STEP_COUNT);
	CHECK(file.m_Scene == "material_empty");
	CHECK(file.m_Steps[1].m_Command == editor::TourCommand::ADD_NODE);
	CHECK
	(
		(file.m_Steps[STEP_JUMP].m_Command == editor::TourCommand::JUMP_TO_STEP &&
			file.m_Steps[STEP_JUMP].m_TourStep == static_cast<i32>(STEP_GLOSSY))
	);

	// A step that names a node no earlier step added is refused with the step in the message.
	editor::TourFile broken = file;
	broken.m_Steps[3].m_ToNode = 9;
	std::string error;
	CHECK(!editor::ReadTourText(Registry(), editor::WriteTourText(Registry(), broken), broken, &error));
	CHECK(error.find("step 3") != std::string::npos);
	// The writer and the reader agree: the text written from the file reads back into the same steps.
	editor::TourFile again;
	REQUIRE(editor::ReadTourText(Registry(), editor::WriteTourText(Registry(), file), again, &error));
	CHECK((again.m_Steps.size() == file.m_Steps.size() && again.m_Steps[5].m_Input == "base_color"));
}

TEST_CASE("TourRunsOnAFreshDocumentAndBuildsTheTreeItDescribes")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const editor::TourFile file = LoadBasicsTour();
	REQUIRE(!file.m_Steps.empty());
	editor::TourRun run;
	REQUIRE(editor::StartTour(run, file, false) == editor::TourStatus::READY);
	std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
	REQUIRE(document != nullptr);
	REQUIRE(document->Material() != nullptr);
	editor::BeginTour(run, *document);
	CHECK((run.m_Status == editor::TourStatus::RUNNING && editor::ShownTourStep(run) == nullptr));

	for (u32 step = 0; step <= STEP_GLOSSY; ++step)
	{
		REQUIRE(editor::TourNext(run, *document));
		CHECK(run.m_ShownStep == step);
	}

	CHECK(document->View().m_Nodes.size() == BASICS_NODE_COUNT);
	CHECK(document->View().m_Links.size() == BASICS_LINK_COUNT);
	document->Update();
	CHECK(document->Material()->m_IsOk);
	CHECK(!document->Material()->m_Hlsl.empty());
	const u32 surface = editor::TourNodeViewIndex(run, *document, static_cast<i32>(SURFACE_NODE));
	REQUIRE(surface != editor::NO_TOUR_INDEX);
	CHECK(InputValue(*document, surface, "specular_roughness") == GLOSSY_ROUGHNESS);
	REQUIRE(editor::TourNext(run, *document)); // UNDO
	CHECK(InputValue(*document, surface, "specular_roughness") == DEFAULT_ROUGHNESS);
	REQUIRE(editor::TourNext(run, *document)); // a new branch
	CHECK(InputValue(*document, surface, "specular_roughness") == ROUGH_ROUGHNESS);
	const undo::UndoHistory& history = *document->History();
	const u32 beforeGlossy = undo::FindStepByID(history, run.m_StateBefore[STEP_GLOSSY]);
	CHECK(undo::ChildCount(history, beforeGlossy) == 2); // two values made from one state
	REQUIRE(editor::TourNext(run, *document)); // jump to the first branch
	CHECK(InputValue(*document, surface, "specular_roughness") == GLOSSY_ROUGHNESS);
	CHECK(history.m_Current == undo::FindStepByID(history, run.m_StateAfter[STEP_GLOSSY]));
	REQUIRE(editor::TourNext(run, *document)); // the last step: text only
	CHECK(run.m_Status == editor::TourStatus::FINISHED);
	CHECK(!editor::TourNext(run, *document));

	// Back walks the same states in reverse; Next then replays them without new steps.
	const u32 stepCount = undo::StepCount(history);
	REQUIRE(editor::TourBack(run, *document)); // before "Your turn": still the jumped-to state
	REQUIRE(editor::TourBack(run, *document)); // before the jump: specular_roughness 0.8
	CHECK(InputValue(*document, surface, "specular_roughness") == ROUGH_ROUGHNESS);

	while (editor::TourBack(run, *document))
	{
	}

	CHECK((editor::ShownTourStep(run) == nullptr && document->View().m_Nodes.empty()));

	for (u32 step = 0; step < BASICS_STEP_COUNT; ++step)
	{
		REQUIRE(editor::TourNext(run, *document));
	}

	CHECK(undo::StepCount(history) == stepCount);
	const u32 replayedSurface = editor::TourNodeViewIndex(run, *document, static_cast<i32>(SURFACE_NODE));
	REQUIRE(replayedSurface != editor::NO_TOUR_INDEX);
	CHECK(InputValue(*document, replayedSurface, "specular_roughness") == GLOSSY_ROUGHNESS);
	CHECK(run.m_Error.empty());
}

TEST_CASE("TourAsksBeforeReplacingUnsavedWork")
{
	const editor::TourFile file = LoadBasicsTour();
	std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("material", true);
	REQUIRE(document != nullptr);
	editor::TourRun run;
	CHECK(editor::StartTour(run, file, document->IsModified()) == editor::TourStatus::READY); // nothing to lose
	const u32 node = 0;
	document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });
	REQUIRE(document->IsModified());
	CHECK(editor::StartTour(run, file, document->IsModified()) == editor::TourStatus::NEEDS_SAVE_DECISION);
	// cancel: no tour, the document untouched
	CHECK(editor::AnswerSaveDecision(run, false) == editor::TourStatus::IDLE);

	CHECK(document->IsModified());
	CHECK(editor::StartTour(run, file, document->IsModified()) == editor::TourStatus::NEEDS_SAVE_DECISION);
	document->MarkSaved(); // what a successful save does
	CHECK(editor::AnswerSaveDecision(run, true) == editor::TourStatus::READY);
	CHECK(!document->IsModified());
}

TEST_CASE("ATourWaitingForASaveStartsOnlyOnThatSave")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	workspace->m_Engine.m_Registry = &Registry();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + "NodeEditorBasics" + editor::TOUR_FILE_EXTENSION;
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	workspace->m_Document->MarkSaved();
	workspace->m_Document->EndCoalescing();
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 10.0f });

	REQUIRE(workspace->m_Document->IsModified());

	// The save dialog is cancelled, then Undo goes back to the state saved earlier: the document must stay.
	REQUIRE(editor::StartTourFromPath(*workspace, path.c_str()));
	editor::SaveBeforeTour(*workspace);
	CHECK(workspace->m_FileRequest == editor::FileRequest::SAVE_DOCUMENT);
	editor::FinishTourAfterSave(*workspace);
	CHECK(workspace->m_IsTourWaitingForSave);
	REQUIRE(workspace->m_Document->Undo());
	REQUIRE(!workspace->m_Document->IsModified());
	editor::FinishTourAfterSave(*workspace);
	CHECK(workspace->m_Tour.m_Status == editor::TourStatus::IDLE);
	CHECK(!workspace->m_IsTourStartPending);
	CHECK(!workspace->m_IsTourWaitingForSave);
	CHECK(workspace->m_Document->CanRedo());

	// A save of the state the document is in starts the tour.
	REQUIRE(workspace->m_Document->Redo());
	REQUIRE(editor::StartTourFromPath(*workspace, path.c_str()));
	editor::SaveBeforeTour(*workspace);
	editor::FinishTourAfterSave(*workspace);
	workspace->m_Document->MarkSaved(); // what a successful save does
	editor::FinishTourAfterSave(*workspace);
	CHECK(workspace->m_Tour.m_Status == editor::TourStatus::READY);
	CHECK(workspace->m_IsTourStartPending);
	CHECK(!workspace->m_IsTourWaitingForSave);
}

TEST_CASE("CancellingASecondTourKeepsTheFirst")
{
	const editor::TourFile file = LoadBasicsTour();
	REQUIRE(!file.m_Steps.empty());
	editor::TourFile second = file;
	second.m_Name = "second";
	editor::TourRun run;
	REQUIRE(editor::StartTour(run, file, false) == editor::TourStatus::READY);
	std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
	REQUIRE(document != nullptr);
	editor::BeginTour(run, *document);
	REQUIRE(editor::TourNext(run, *document));
	REQUIRE(editor::TourNext(run, *document));

	REQUIRE(editor::StartTour(run, second, true) == editor::TourStatus::NEEDS_SAVE_DECISION);
	// asked for again before an answer
	REQUIRE(editor::StartTour(run, second, true) == editor::TourStatus::NEEDS_SAVE_DECISION);

	CHECK(editor::AnswerSaveDecision(run, false) == editor::TourStatus::RUNNING);
	CHECK(run.m_File.m_Name == file.m_Name);
	CHECK(run.m_ShownStep == 1);
	CHECK(editor::TourNext(run, *document));

	REQUIRE(editor::StartTour(run, second, true) == editor::TourStatus::NEEDS_SAVE_DECISION);
	CHECK(editor::AnswerSaveDecision(run, true) == editor::TourStatus::READY);
	CHECK(run.m_File.m_Name == second.m_Name);
	CHECK(run.m_ShownStep == editor::NO_TOUR_INDEX);
}

TEST_CASE("ReplacingTheDocumentStopsABegunTour")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::LoadScene(*workspace, "empty");
	constexpr editor::TourStatus BEGUN[] =
	{
		editor::TourStatus::RUNNING,
		editor::TourStatus::FINISHED,
		editor::TourStatus::NEEDS_SAVE_DECISION,
	};

	for (const editor::TourStatus status : BEGUN)
	{
		workspace->m_Tour.m_Status = status;
		workspace->m_IsTourWaitingForSave = true;
		editor::LoadScene(*workspace, "showcase");
		CHECK(workspace->m_Tour.m_Status == editor::TourStatus::IDLE);
		CHECK(!workspace->m_IsTourWaitingForSave);
	}

	// not begun: the load is the tour's own fresh document
	workspace->m_Tour.m_Status = editor::TourStatus::READY;
	editor::LoadScene(*workspace, "empty");
	CHECK(workspace->m_Tour.m_Status == editor::TourStatus::READY);
}

// Close ends the run, which frees its steps, in the middle of the frame that still has the highlight to draw.
TEST_CASE("TheFrameThatClosesATourOnItsLastStepDrawsNoHighlight")
{
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

	const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + "NodeEditorBasics" + editor::TOUR_FILE_EXTENSION;
	REQUIRE(editor::StartTourFromPath(*workspace, path.c_str()));
	DrawEditorFrame(*workspace); // begins the tour on its fresh document
	REQUIRE(workspace->m_Tour.m_Status == editor::TourStatus::RUNNING);
	CHECK(workspace->m_Document->Material() != nullptr);

	while (workspace->m_Tour.m_Status == editor::TourStatus::RUNNING)
	{
		REQUIRE(editor::TourNext(workspace->m_Tour, *workspace->m_Document));
	}

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	// the last step outlines the canvas
	REQUIRE(ImGui::GetForegroundDrawList(ImGui::GetMainViewport())->VtxBuffer.Size > 0);

	ImGuiWindow* tourWindow = ImGui::FindWindowByName("Tour");
	REQUIRE(tourWindow != nullptr);
	ImGui::ActivateItemByID(tourWindow->GetID("Close"));
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_Tour.m_Status == editor::TourStatus::IDLE);
	CHECK(ImGui::GetForegroundDrawList(ImGui::GetMainViewport())->VtxBuffer.Size == 0);
}

namespace
{
	// In a small window the Tour window can lie on the card that the step is about.
	void CheckTourWindowCanBeMoved(editor::Workspace& workspace)
	{
		ImGuiWindow* const tourWindow = ImGui::FindWindowByName("Tour");
		REQUIRE(tourWindow != nullptr);
		const ImVec2 placed = tourWindow->Pos;
		const ImVec2 moved(placed.x - 60.0f, placed.y + 40.0f);
		ImGui::SetWindowPos(tourWindow, moved); // what a drag of the title bar does

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			DrawEditorFrame(workspace);
		}

		CHECK(tourWindow->Pos.x == moved.x);
		CHECK(tourWindow->Pos.y == moved.y);

		// a new size of the editor puts it back into its corner: the old place may be outside
		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize.x -= 100.0f;

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			DrawEditorFrame(workspace);
		}

		CHECK(tourWindow->Pos.x != moved.x);
		CHECK(tourWindow->Pos.y == placed.y);
		io.DisplaySize.x += 100.0f;
	}
} // namespace

TEST_CASE("TheTourWindowStaysWhereTheUserMovedIt")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

	const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + "NodeEditorBasics" + editor::TOUR_FILE_EXTENSION;
	REQUIRE(editor::StartTourFromPath(*workspace, path.c_str()));

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	CheckTourWindowCanBeMoved(*workspace);
}

TEST_CASE("TheTitleBarCloseDropsATourThatWaitsForASave")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material" }, { .m_Registry = &Registry() });
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + "NodeEditorBasics" + editor::TOUR_FILE_EXTENSION;
	REQUIRE(editor::StartTourFromPath(*workspace, path.c_str()));
	editor::SaveBeforeTour(*workspace);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	ImGuiWindow* tourWindow = ImGui::FindWindowByName("Tour");
	REQUIRE(tourWindow != nullptr);
	ImGui::ActivateItemByID(tourWindow->GetID("#CLOSE"));
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_Tour.m_Status == editor::TourStatus::IDLE);
	CHECK(!workspace->m_IsTourWaitingForSave);
	CHECK(workspace->m_Document->IsModified());
}

namespace
{
	// Starts `file` on its fresh document and draws until the tour window stands.
	void StartTourInEditor(editor::Workspace& workspace, const editor::TourFile& file)
	{
		editor::StartTour(workspace.m_Tour, file, false);
		workspace.m_IsTourStartPending = true;

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			DrawEditorFrame(workspace);
		}
	}

	// Presses the Start or Next button of the tour window and draws the frames that follow.
	void PressTourButton(editor::Workspace& workspace, const char* label)
	{
		const u32 shownBefore = workspace.m_Tour.m_ShownStep;
		ImGuiWindow* const tourWindow = ImGui::FindWindowByName("Tour");
		REQUIRE(tourWindow != nullptr);
		ImGui::ActivateItemByID(tourWindow->GetID(label));

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			DrawEditorFrame(workspace);
		}

		REQUIRE_MESSAGE(workspace.m_Tour.m_ShownStep != shownBefore, workspace.m_Tour.m_Error);
	}

	bool IsNodeInView(const editor::Workspace& workspace, u32 node)
	{
		const ui::CanvasState& canvas = workspace.m_Canvas;
		const ui::Rect visible = ui::VisibleWorldRect(canvas.m_View, canvas.m_ScreenSize);

		return ui::ContainsRect(visible, canvas.m_NodeLayouts[node].m_Rect);
	}
} // namespace

// "The active node's settings show in the Inspector": the Inspector shows the selected node, so the step selects it.
TEST_CASE("ATourStepThatMakesANodeActiveSelectsIt")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

	editor::TourFile file;
	file.m_Steps.resize(3);
	file.m_Steps[0].m_Command = editor::TourCommand::ADD_NODE;
	file.m_Steps[0].m_NodeType = "Value";
	file.m_Steps[1].m_Command = editor::TourCommand::SET_ACTIVE;
	file.m_Steps[1].m_Node = 0;
	StartTourInEditor(*workspace, file);
	PressTourButton(*workspace, "Start");
	CHECK(ui::SelectedNodeCount(workspace->m_Canvas) == 0);
	PressTourButton(*workspace, "Next");
	const u32 node = editor::TourNodeViewIndex(workspace->m_Tour, *workspace->m_Document, 0);
	REQUIRE(node != editor::NO_TOUR_INDEX);
	CHECK(ui::SelectedNodeCount(workspace->m_Canvas) == 1);
	CHECK(workspace->m_Canvas.m_IsNodeSelected.Test(node));

	// the user follows the text, then presses the only button that is left: the step's node is selected again
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 120.0f });
	REQUIRE(editor::IsTourOffPath(workspace->m_Tour, *workspace->m_Document));
	DrawEditorFrame(*workspace);
	ImGui::ActivateItemByID(ImGui::FindWindowByName("Tour")->GetID("Return to the tour"));

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(!editor::IsTourOffPath(workspace->m_Tour, *workspace->m_Document));
	CHECK(ui::SelectedNodeCount(workspace->m_Canvas) == 1);
	PressTourButton(*workspace, "Next"); // a text step starts with nothing selected
	CHECK(ui::SelectedNodeCount(workspace->m_Canvas) == 0);
}

// The fresh graph of a tour is empty, so it keeps the pan and zoom of the graph before it.
TEST_CASE("ATourStepMovesTheGraphToANodeThatIsOutOfView")
{
	constexpr f32 FAR_AWAY = 4000.0f;
	constexpr f32 TINY_ZOOM = 0.2f;
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

	editor::TourFile file;
	file.m_Steps.resize(3);

	for (editor::TourStep& step : file.m_Steps)
	{
		step.m_Command = editor::TourCommand::ADD_NODE;
		step.m_NodeType = "Value";
	}

	file.m_Steps[1].m_Position[0] = 40.0f;
	StartTourInEditor(*workspace, file);
	ui::CanvasState& canvas = workspace->m_Canvas;
	canvas.m_View = ui::CenterViewOn(canvas.m_View, canvas.m_ScreenSize, { .x = FAR_AWAY, .y = FAR_AWAY });
	PressTourButton(*workspace, "Start");
	CHECK(IsNodeInView(*workspace, 0));

	// a node that is in view moves nothing
	const ui::Vec2 panBefore = canvas.m_View.m_Pan;
	PressTourButton(*workspace, "Next");
	REQUIRE(IsNodeInView(*workspace, 1));
	CHECK((canvas.m_View.m_Pan.x == panBefore.x && canvas.m_View.m_Pan.y == panBefore.y));

	// in view, but too small to read
	canvas.m_View.m_Zoom = TINY_ZOOM;
	canvas.m_View = ui::CenterViewOn(canvas.m_View, canvas.m_ScreenSize, {});
	PressTourButton(*workspace, "Next");
	CHECK(IsNodeInView(*workspace, 2));
	CHECK(canvas.m_View.m_Zoom > 2.0f * TINY_ZOOM);
}

// --tour FILE --tour-steps N shows step N as the buttons do: its node selected and in view.
TEST_CASE("ATourThatStartsAtAStepShowsTheNodeOfThatStep")
{
	constexpr i32 STEP_COUNT = 9; // the ninth step of the tour makes its node 2 the active one
	constexpr u32 ACTIVE_TOUR_NODE = 2;
	const HeadlessUI headless;
	const std::string tourPath = std::string(PRISMLAB_TOUR_FOLDER) + "AllFeatures" + editor::TOUR_FILE_EXTENSION;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace
	(
		*workspace,
		{
			.m_Scene = "empty",
			.m_TourPath = tourPath.c_str(),
			.m_TourStepCount = STEP_COUNT,
			.m_IsScripted = true,
		},
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const editor::TourStep* step = editor::ShownTourStep(workspace->m_Tour);
	REQUIRE_MESSAGE(step != nullptr, workspace->m_Tour.m_Error);
	REQUIRE(step->m_Command == editor::TourCommand::SET_ACTIVE);
	const u32 node = editor::TourNodeViewIndex(workspace->m_Tour, *workspace->m_Document, ACTIVE_TOUR_NODE);
	REQUIRE(node != editor::NO_TOUR_INDEX);
	CHECK(ui::SelectedNodeCount(workspace->m_Canvas) == 1);
	CHECK(workspace->m_Canvas.m_IsNodeSelected.Test(node));
	CHECK(IsNodeInView(*workspace, node));
}

TEST_CASE("TheMenuHighlightOutlinesTheMenuBar")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

	editor::TourFile file;
	file.m_Scene = "empty";
	file.m_Steps.resize(1);
	file.m_Steps[0].m_Highlight = "menu";
	editor::StartTour(workspace->m_Tour, file, false);
	workspace->m_IsTourStartPending = true;
	DrawEditorFrame(*workspace); // begins the tour on its fresh document
	REQUIRE(editor::TourNext(workspace->m_Tour, *workspace->m_Document));

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	CHECK(ImGui::GetForegroundDrawList(ImGui::GetMainViewport())->VtxBuffer.Size > 0);
}

namespace
{
	// Rests the pointer on the first state of the History panel and tells whether its tooltip is drawn.
	bool IsHistoryRowTooltipDrawn(const undo::UndoHistory& history, bool areTooltipsShown)
	{
		const std::unique_ptr<ui::WidgetTable> widgets = std::make_unique<ui::WidgetTable>();
		undo::HistoryLayout layout;
		bool isDrawn = false;
		ui::SetTooltipsShown(areTooltipsShown);

		for (u32 frame = 0; frame < TOOLTIP_HOVER_FRAMES; ++frame)
		{
			const ui::WidgetRow* row = ui::FindWidgetRow(*widgets, "HistoryPanel/Selectable/state 0");

			if (row != nullptr)
			{
				const ui::Vec2 centre = (row->m_Rect.min + row->m_Rect.max) * 0.5f;
				ImGui::GetIO().AddMousePosEvent(centre.x, centre.y);
			}

			ui::BeginWidgetFrame(*widgets, true);
			ImGui::NewFrame();
			// large enough for the list of states, which fills what the buttons leave
			ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH * 0.5f, DISPLAY_HEIGHT * 0.5f));
			ImGui::Begin("History test");
			editor::DrawHistoryPanel(history, layout, widgets.get());
			ImGui::End();
			// Dear ImGui names its first tooltip window so.
			const ImGuiWindow* tooltip = ImGui::FindWindowByName("##Tooltip_00");
			isDrawn = tooltip != nullptr && tooltip->Active;
			ImGui::Render();
		}

		ui::SetTooltipsShown(true);

		return isDrawn;
	}
} // namespace

TEST_CASE("TheTooltipSwitchHidesTheTooltipOfAHistoryState")
{
	const HeadlessUI headless;
	const undo::UndoHistory history = undo::CreateHistory();
	CHECK_FALSE(IsHistoryRowTooltipDrawn(history, false));
	CHECK(IsHistoryRowTooltipDrawn(history, true));
}

TEST_CASE("EditsMadeWhileTypingAreOneUndoStep")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	char text[16] = "";
	bool shouldFocus = true;
	// An editor frame beside a text field that has the keyboard, as the hex field of a colour picker does.
	const auto drawTypingFrame = [&]
	{
		ImGui::NewFrame();
		ImGui::Begin("Typing");

		if (shouldFocus)
		{
			ImGui::SetKeyboardFocusHere();
			shouldFocus = false;
		}

		ImGui::InputText("hex", text, sizeof(text));
		ImGui::End();
		editor::DrawWorkspace(*workspace, FRAMES_PER_SECOND);
		ImGui::Render();
	};

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		drawTypingFrame();
	}

	REQUIRE(ImGui::GetIO().WantTextInput);

	editor::IDocument& document = *workspace->m_Document;
	const undo::UndoHistory& history = *document.History();
	const u32 before = undo::StepCount(history);
	document.SetSocketColor
	(
		0,
		{
			.r = 0.1f,
			.g = 0.2f,
			.b = 0.3f,
			.a = 1.0f,
		}
	);

	drawTypingFrame();
	document.SetSocketColor
	(
		0,
		{
			.r = 0.4f,
			.g = 0.2f,
			.b = 0.3f,
			.a = 1.0f,
		}
	);

	drawTypingFrame();
	CHECK(undo::StepCount(history) == before + 1);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace); // the field is gone
	}

	REQUIRE(!ImGui::GetIO().WantTextInput);
	document.SetSocketColor
	(
		0,
		{
			.r = 0.5f,
			.g = 0.2f,
			.b = 0.3f,
			.a = 1.0f,
		}
	);

	DrawEditorFrame(*workspace);
	document.SetSocketColor
	(
		0,
		{
			.r = 0.6f,
			.g = 0.2f,
			.b = 0.3f,
			.a = 1.0f,
		}
	);

	DrawEditorFrame(*workspace);
	CHECK(undo::StepCount(history) == before + 3);
}

TEST_CASE("TheResetButtonOfAVectorInputStandsBesideAllItsFields")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	editor::IDocument& document = *workspace->m_Document;
	const u32 node = document.AddNode(TypeIndex(document, "Mapping"), { .x = 0.0f, .y = 0.0f });
	REQUIRE(node != ui::INVALID_INDEX);
	const ui::NodeRow row = document.View().m_Nodes[node];
	const u32 vectorInput = row.m_FirstSocket + row.m_OutputCount + row.m_InputCount - 1;
	REQUIRE(document.View().m_Sockets[vectorInput].m_Type == ui::SocketType::VECTOR);
	document.SetSocketComponent(vectorInput, 0, 2.0f);
	workspace->m_Canvas.m_IsNodeSelected = { 1 };
	editor::WidgetProbe probe;
	workspace->m_Probe = &probe;

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	// "Reset all inputs" is one row high.
	f32 rowHeight = 0.0f;
	f32 vectorButtonHeight = 0.0f;

	for (const editor::ResetButtonRect& button : probe.m_ResetButtonRects)
	{
		const f32 height = button.m_Rect.max.y - button.m_Rect.min.y;

		if (button.m_Socket == ui::INVALID_INDEX)
		{
			rowHeight = height;
		}
		else if (button.m_Socket == vectorInput)
		{
			vectorButtonHeight = height;
		}
	}

	REQUIRE(rowHeight > 0.0f);
	CHECK(vectorButtonHeight >= static_cast<f32>(ui::MAX_VECTOR_COMPONENTS) * rowHeight);
}

TEST_CASE("ModifiedDocumentAsksBeforeItIsDiscarded")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	// Nothing unsaved: every request runs at once.
	CHECK(editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	CHECK(workspace->m_IsQuitRequested);
	workspace->m_IsQuitRequested = false;

	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	const editor::IDocument* const edited = workspace->m_Document.get();
	const u32 editedRevision = edited->Revision();
	// Unsaved changes: the request waits and nothing else changes, also after Cancel.
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::OPEN_DOCUMENT, ""));
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::IMPORT_MATERIALX, ""));
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::NEW_SCENE, "empty"));
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NEW_SCENE);
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::CANCEL);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NONE);
	CHECK(!workspace->m_IsQuitRequested);
	CHECK(workspace->m_PendingScene.empty());
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
	CHECK(workspace->m_Document.get() == edited);
	CHECK((edited->Revision() == editedRevision && edited->IsModified()));
	// A showcase scene cannot be saved: Save does nothing and the question stays.
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::NEW_SCENE, "empty"));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::SAVE);
	CHECK((workspace->m_PendingDiscard == editor::DiscardAction::NEW_SCENE &&
		!workspace->m_IsDiscardWaitingForSave));

	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::DISCARD);
	CHECK(workspace->m_PendingScene == "empty");
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NONE);
	// The allowed request holds for the state it was allowed for, not for a later edit made while a dialog is open.
	CHECK(editor::IsReplacementStillAllowed(*workspace, editor::DiscardAction::OPEN_DOCUMENT));
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 10.0f });

	CHECK(!editor::IsReplacementStillAllowed(*workspace, editor::DiscardAction::OPEN_DOCUMENT));
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::OPEN_DOCUMENT);
	// A saved document needs no answer any more.
	workspace->m_IsDiscardWaitingForSave = true;
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::OPEN_DOCUMENT); // still unsaved
	workspace->m_Document->MarkSaved();
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NONE);
	CHECK(workspace->m_FileRequest == editor::FileRequest::OPEN_DOCUMENT);
}

TEST_CASE("ControlNAsksBeforeItReplacesAModifiedDocument")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "showcase" }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_N, true);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NEW_SCENE);
	CHECK(workspace->m_PendingDiscardTarget == editor::NEW_DOCUMENT_SCENE);
}

TEST_CASE("ControlNAsksWhenAnUndoOfTheSameFrameModifiesTheDocument")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "showcase" }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });
	workspace->m_Document->MarkSaved();
	const editor::IDocument* const document = workspace->m_Document.get();

	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_N, true);
	io.AddKeyEvent(ImGuiKey_Z, true);
	DrawEditorFrame(*workspace);
	REQUIRE(workspace->m_Document->IsModified()); // both keys worked in one frame
	DrawEditorFrame(*workspace);

	CHECK(workspace->m_Document.get() == document);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NEW_SCENE);
	CHECK(workspace->m_PendingDiscardTarget == editor::NEW_DOCUMENT_SCENE);
}

TEST_CASE("ControlShiftSAsksForAFileNameAlsoWhenSaveHasOne")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = editor::NEW_DOCUMENT_SCENE }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(editor::CanSaveDocument(*workspace));
	workspace->m_DocumentPath = "save_as_tests.prismdoc"; // Save would write here without asking
	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	io.AddKeyEvent(ImGuiMod_Shift, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_S, true);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_FileRequest == editor::FileRequest::SAVE_DOCUMENT);
}

TEST_CASE("F1OpensTheKeyboardShortcutsWindow")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(!workspace->m_IsShortcutsWindowOpen);
	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiKey_F1, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_F1, false);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_IsShortcutsWindowOpen);
	CHECK(ImGui::FindWindowByName("Keyboard shortcuts") != nullptr);
}

TEST_CASE("EveryCommandWithAShortcutIsInTheKeyboardShortcutRows")
{
	const std::vector<editor::ShortcutRow> listed = editor::KeyboardShortcutRows();
	u32 shortcutCount = 0;

	for (const editor::ShortcutRow& command : editor::CommandShortcutRows())
	{
		if (command.m_Keys.empty())
		{
			continue;
		}

		++shortcutCount;
		const auto isSameRow = [&command](const editor::ShortcutRow& row)
		{
			return row.m_Area == command.m_Area && row.m_Keys == command.m_Keys && row.m_Action == command.m_Action;
		};

		INFO(std::string(command.m_Action));
		CHECK(std::ranges::any_of(listed, isSameRow));
	}

	CHECK(shortcutCount > 0);
	// the rows of one area stand together
	CHECK(std::ranges::is_sorted(listed, {}, &editor::ShortcutRow::m_Area));
}

TEST_CASE("TourCommandNamesFollowTheBundledTourMenuNames")
{
	// The command table repeats the menu names of Tour.h: a renamed tour with an old command name fails here.
	constexpr std::string_view AREA = "Help";
	constexpr std::string_view ACTION_PREFIX = "Tour - ";
	const std::vector<editor::ShortcutRow> commands = editor::CommandShortcutRows();
	const auto lowered = [](std::string_view text)
	{
		std::string result(text);

		for (char& character : result)
		{
			character = static_cast<char>(std::tolower(static_cast<u8>(character)));
		}

		return result;
	};

	for (const editor::BundledTour& tour : editor::BUNDLED_TOURS)
	{
		const std::string expected = lowered(std::string(ACTION_PREFIX) + tour.m_MenuName);
		const auto isTourCommand = [&](const editor::ShortcutRow& row)
		{
			return row.m_Area == AREA && lowered(row.m_Action) == expected;
		};

		INFO(tour.m_MenuName);
		CHECK(std::ranges::any_of(commands, isTourCommand));
	}
}

TEST_CASE("QuitAsksAboutUnsavedOutlinerEdits")
{
	constexpr const char* SCENE_PATH = "quit_tests_scene.json";
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	editor::OutlinerPanel& outliner = workspace->m_OutlinerPanel;
	outliner.m_Registry = &Registry();
	std::snprintf(outliner.m_ScenePath, sizeof(outliner.m_ScenePath), "%s", SCENE_PATH);
	editor::OutlinerAddNode(outliner, {}, "unsaved");
	REQUIRE(!workspace->m_Document->IsModified());
	// A new document leaves the Outliner scene alone: nothing to ask.
	CHECK(editor::RequestDiscard(*workspace, editor::DiscardAction::NEW_SCENE, "empty"));
	// A quit loses it: the question comes, and Cancel keeps everything.
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	CHECK(!workspace->m_IsQuitRequested);
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::CANCEL);
	CHECK(outliner.m_HasUnsavedEdits);
	// Save writes the scene without a file dialog, and then the quit runs.
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::SAVE);
	CHECK(!outliner.m_HasUnsavedEdits);
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_IsQuitRequested);
	workspace->m_IsQuitRequested = false;
	// With an unsaved document that cannot be saved too, Save writes the scene and the question stays.
	editor::OutlinerAddNode(outliner, {}, "again");
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::SAVE);
	editor::FinishDiscardAfterSave(*workspace);
	CHECK(!outliner.m_HasUnsavedEdits);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	CHECK(!workspace->m_IsQuitRequested);
	std::remove(SCENE_PATH);
}

TEST_CASE("ALateSaveDialogAnswerDoesNotWriteAnotherDocument")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "empty"));
	const u32 serial = workspace->m_DocumentSerial;
	CHECK(editor::IsSaveStillAllowed(*workspace, serial));
	// A request made while a dialog is open waits for it.
	workspace->m_FileRequest = editor::FileRequest::OPEN_DOCUMENT;
	CHECK(editor::TakeFileRequest(*workspace, true) == editor::FileRequest::NONE);
	CHECK(workspace->m_FileRequest == editor::FileRequest::OPEN_DOCUMENT);
	CHECK(editor::TakeFileRequest(*workspace, false) == editor::FileRequest::OPEN_DOCUMENT);
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
	// Another document: a waiting save is dropped, and the open dialog's answer writes nothing.
	workspace->m_FileRequest = editor::FileRequest::SAVE_DOCUMENT;
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	CHECK(workspace->m_FileRequest == editor::FileRequest::NONE);
	CHECK(!editor::IsSaveStillAllowed(*workspace, serial));
}

TEST_CASE("AQuitQuestionSurvivesANewDocumentThatWasAllowedBefore")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "showcase" }, { .m_Registry = &Registry() });
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	// Open was allowed, and the window is closed while its file dialog is up.
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::OPEN_DOCUMENT, ""));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::DISCARD);
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	CHECK(!editor::IsReplacementStillAllowed(*workspace, editor::DiscardAction::OPEN_DOCUMENT));
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	// A new scene was allowed, and the window is closed before the frame that would load it.
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::CANCEL);
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::NEW_SCENE, "empty"));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::DISCARD);
	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	const u32 serial = workspace->m_DocumentSerial;
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_DocumentSerial == serial);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::QUIT);
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::CANCEL);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_DocumentSerial == serial + 1);
}

TEST_CASE("AnAllowedReplacementDoesNotCoverAnotherDocument")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	CHECK(!editor::RequestDiscard(*workspace, editor::DiscardAction::OPEN_DOCUMENT, ""));
	editor::AnswerDiscardQuestion(*workspace, editor::DiscardAnswer::DISCARD);
	CHECK(editor::IsReplacementStillAllowed(*workspace, editor::DiscardAction::OPEN_DOCUMENT));
	// While the dialog is open another document arrives, and the same edit brings it to the allowed revision.
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	REQUIRE(workspace->m_Document->IsModified());
	REQUIRE(workspace->m_Document->Revision() == workspace->m_DiscardAllowedRevision);
	CHECK(!editor::IsReplacementStillAllowed(*workspace, editor::DiscardAction::OPEN_DOCUMENT));
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::OPEN_DOCUMENT);
}

TEST_CASE("ScriptedRunsNeverAskBeforeDiscarding")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	workspace->m_Options.m_IsScripted = true;
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	REQUIRE(workspace->m_Document->IsModified());
	CHECK(editor::RequestDiscard(*workspace, editor::DiscardAction::QUIT, ""));
	CHECK(workspace->m_IsQuitRequested);
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NONE);
}

TEST_CASE("DeleteIsAvailableForSelectedFramesAlone")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	const ui::GraphView view = workspace->m_Document->View();
	REQUIRE((!view.m_Nodes.empty() && !view.m_Frames.empty()));
	workspace->m_Canvas.m_IsNodeSelected.Assign(static_cast<u32>(view.m_Nodes.size()), false);
	workspace->m_Canvas.m_IsFrameSelected.Assign(static_cast<u32>(view.m_Frames.size()), false);
	CHECK(!editor::CanDeleteSelection(*workspace));
	workspace->m_Canvas.m_IsFrameSelected.Set(0);
	CHECK(editor::CanDeleteSelection(*workspace));
	workspace->m_Canvas.m_IsFrameSelected.Clear(0);
	workspace->m_Canvas.m_IsNodeSelected.Set(0);
	CHECK(editor::CanDeleteSelection(*workspace));
}

TEST_CASE("ARightClickOnACardThatIsDeletedInTheSameFrameOpensNoMenu")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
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
	const size_t nodeCount = workspace->m_Document->View().m_Nodes.size();

	ImGuiIO& io = ImGui::GetIO();
	io.AddMousePosEvent(pointer.x, pointer.y);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_X, true);
	io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
	DrawEditorFrame(*workspace);

	REQUIRE(workspace->m_Document->View().m_Nodes.size() < nodeCount);
	REQUIRE(!ImGui::IsMouseDown(ImGuiMouseButton_Right)); // the key and the button came in one frame
	CHECK(ImGui::GetCurrentContext()->OpenPopupStack.Size == 0);
}

TEST_CASE("DeleteIsAvailableForASelectedLinkAlone")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	const ui::GraphView view = workspace->m_Document->View();
	REQUIRE(!view.m_Links.empty());
	workspace->m_Canvas.m_IsNodeSelected.Assign(static_cast<u32>(view.m_Nodes.size()), false);
	workspace->m_Canvas.m_IsFrameSelected.Assign(static_cast<u32>(view.m_Frames.size()), false);

	ui::SelectLink(workspace->m_Canvas, view, 0);
	CHECK(editor::CanDeleteSelection(*workspace));
}

TEST_CASE("TheContextMenuGoesStaleWhenTheDocumentChanges")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	// what opening the menu stores
	workspace->m_ContextMenuRevision = workspace->m_Document->Revision();

	CHECK(editor::IsContextMenuCurrent(*workspace));
	REQUIRE(workspace->m_Document->Undo());
	CHECK(!editor::IsContextMenuCurrent(*workspace));
}

TEST_CASE("TheNodeSearchClosesWhenTheSocketItStartedAtMayHaveMoved")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	workspace->m_IsSearchOpen = true;
	workspace->m_WasSearchJustOpened = true;
	workspace->m_SearchRevision = workspace->m_Document->Revision();
	workspace->m_SearchFromSocket = workspace->m_Document->View().m_Nodes[0].m_FirstSocket;

	for (u32 frame = 0; frame < 3; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(workspace->m_IsSearchOpen);

	workspace->m_Document->AddNode(0, workspace->m_GraphCenterWorld);
	DrawEditorFrame(*workspace);

	CHECK(!workspace->m_IsSearchOpen);

	// also when the graph changes between the drop that opens the search and its first picture
	workspace->m_IsSearchOpen = true;
	workspace->m_WasSearchJustOpened = true;
	workspace->m_SearchRevision = workspace->m_Document->Revision();
	workspace->m_Document->AddNode(0, workspace->m_GraphCenterWorld);
	DrawEditorFrame(*workspace);

	CHECK(!workspace->m_IsSearchOpen);
}

TEST_CASE("TheBackKeyClosesAnOpenToolWindowBeforeItQuits")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	bool* const openFlags[] =
	{
		&workspace->m_IsSearchOpen,
		&workspace->m_IsPaletteOpen,
		&workspace->m_IsShortcutsWindowOpen,
		&workspace->m_IsPreferencesOpen,
	};

	for (bool* const isOpen : openFlags)
	{
		workspace->m_IsQuitRequested = false;
		*isOpen = true;
		DrawEditorFrame(*workspace);
		REQUIRE(*isOpen);
		editor::GoBack(*workspace);
		CHECK(!*isOpen);
		CHECK(!workspace->m_IsQuitRequested);
		*isOpen = false;
		DrawEditorFrame(*workspace);
	}

	// one press closes one window
	workspace->m_IsPreferencesOpen = true;
	workspace->m_IsShortcutsWindowOpen = true;
	editor::GoBack(*workspace);
	CHECK(workspace->m_IsPreferencesOpen != workspace->m_IsShortcutsWindowOpen);
	editor::GoBack(*workspace);
	CHECK(!workspace->m_IsPreferencesOpen);
	CHECK(!workspace->m_IsShortcutsWindowOpen);

	workspace->m_IsQuitRequested = false;
	editor::GoBack(*workspace);
	CHECK(workspace->m_IsQuitRequested);
}

TEST_CASE("AnUndoChangeFromADamagedFileCannotOverwriteARowPointer")
{
	editor::GraphDocument document("damaged undo");
	REQUIRE(document.AddNode(0, { 0.0f, 0.0f }) != ui::INVALID_INDEX);
	editor::DocumentTables* const tables = const_cast<editor::DocumentTables*>(&document.Tables());
	const u32 slot = 0;
	const ui::NodeRow row = tables->m_Sidecar.m_Nodes[slot];
	ui::NodeRow forged = row;
	forged.m_Title = nullptr;
	// undo writes the first side back
	undo::RecordRowDiff
	(
		tables->m_Graph.m_History,
		&editor::GRAPH_DOCUMENT_CHANGES,
		static_cast<u16>(editor::GraphDocumentOp::NODE_ROW),
		slot,
		"node 0",
		forged,
		row
	);

	CHECK(!document.Undo());
	CHECK(tables->m_Sidecar.m_Nodes[slot].m_Title == row.m_Title);
}

TEST_CASE("StartupOptionsThatNameNothingFailTheRun")
{
	const HeadlessUI headless;
	const auto startupFailure = [](const editor::WorkspaceOptions& options)
	{
		const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		editor::InitializeWorkspace(*workspace, options, { .m_Registry = &Registry() });

		return workspace->m_StartupFailure;
	};

	CHECK(!startupFailure({ .m_OpenPanel = "stressx" }).empty()); // only whole names count
	CHECK(!startupFailure({ .m_OpenPanel = "model-viewer-" }).empty());
	CHECK(!startupFailure({ .m_OpenPanel = "schedule-nothing" }).empty());

	// in a list every name counts, and the message quotes the one that is unknown
	CHECK(startupFailure({ .m_OpenPanel = "history" }).empty());
	CHECK(startupFailure({ .m_OpenPanel = "history,performance" }).empty());
	CHECK(startupFailure({ .m_OpenPanel = "history,nothing" }) == "Unknown panel 'nothing'");

	// A run of three frames, the shortest headless one, applies what was asked for.
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_OpenPanel = "search", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < STARTUP_RUN_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	CHECK(workspace->m_IsStartupApplied);
	CHECK(std::strcmp(workspace->m_SearchQuery, "tex") == 0);
}

TEST_CASE("AShortScreenshotRunDrawsWhatItsOptionsAskedFor")
{
	const HeadlessUI headless;
	constexpr f32 ZOOM = 1.75f;
	const editor::WorkspaceOptions options =
	{
		.m_OpenPanel = "history",
		.m_HasZoom = true,
		.m_Zoom = ZOOM,
		.m_IsScripted = true,
	};

	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, options, { .m_Registry = &Registry() });

	for (u32 frame = 1; frame < editor::StartupFrameCount(options); ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	CHECK(workspace->m_Canvas.m_View.m_Zoom == ZOOM); // before the last frame, which the picture shows
	DrawEditorFrame(*workspace);
	const ImGuiWindow* history = ImGui::FindWindowByName("History");
	REQUIRE(history != nullptr);
	CHECK(!history->Hidden);
	CHECK(!history->DrawList->VtxBuffer.empty());

	CHECK(editor::StartupFrameCount({}) == 1);
	CHECK(editor::StartupFrameCount({ .m_ImportPath = "a.mtlx" }) < editor::StartupFrameCount({ .m_SelectNodes = "1" }));
}

// The layout of the last run is kept: another tab of the same place may be the shown one.
TEST_CASE("TheOpenOptionBringsAPanelInFrontOfTheTabThatWasShown")
{
	const HeadlessUI headless;
	const auto isShown = [](const char* window)
	{
		const ImGuiWindow* found = ImGui::FindWindowByName(window);

		return found != nullptr && !found->Hidden;
	};

	const auto run = [](const editor::WorkspaceOptions& options)
	{
		const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		editor::InitializeWorkspace(*workspace, options, { .m_Registry = &Registry() });

		for (u32 frame = 0; frame < editor::StartupFrameCount(options); ++frame)
		{
			DrawEditorFrame(*workspace);
		}
	};

	run({ .m_OpenPanel = "framegraph", .m_IsScripted = true });
	CHECK(isShown("Frame Graph"));
	REQUIRE_FALSE(isShown("Performance"));
	run({ .m_OpenPanel = "performance", .m_IsScripted = true });
	CHECK(isShown("Performance"));
}

TEST_CASE("TheOpenOptionTakesAPanelAndAPopupTogether")
{
	const HeadlessUI headless;
	// the popup is named first: it must still be open after the panel has come to the front
	const editor::WorkspaceOptions options = { .m_OpenPanel = "palette,history", .m_IsScripted = true };

	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, options, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < editor::StartupFrameCount(options); ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* history = ImGui::FindWindowByName("History");
	REQUIRE(history != nullptr);
	CHECK(!history->Hidden);
	CHECK(workspace->m_IsPaletteOpen);
}

// --tour, --tour-steps and --open together: the option names the panel, although the step points at one in the same place.
TEST_CASE("TheOpenOptionWinsOverThePanelOfAStartupTour")
{
	constexpr i32 HISTORY_STEP_COUNT = 11; // the step that points at the History panel
	const HeadlessUI headless;
	const std::string tourPath = std::string(PRISMLAB_TOUR_FOLDER) + "NodeEditorBasics" + editor::TOUR_FILE_EXTENSION;
	const editor::WorkspaceOptions options =
	{
		.m_OpenPanel = "framegraph",
		.m_TourPath = tourPath.c_str(),
		.m_TourStepCount = HISTORY_STEP_COUNT,
		.m_IsScripted = true,
	};

	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, options, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < editor::StartupFrameCount(options); ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* frameGraph = ImGui::FindWindowByName("Frame Graph");
	REQUIRE(frameGraph != nullptr);
	CHECK(!frameGraph->Hidden);
}

TEST_CASE("ATourStepOpensTheCollapsedPanelItPointsAt")
{
	constexpr i32 HISTORY_STEP_COUNT = 11; // the step that points at the History panel
	const HeadlessUI headless;
	const std::string tourPath = std::string(PRISMLAB_TOUR_FOLDER) + "NodeEditorBasics" + editor::TOUR_FILE_EXTENSION;
	const editor::WorkspaceOptions options =
	{
		.m_TourPath = tourPath.c_str(),
		.m_TourStepCount = HISTORY_STEP_COUNT - 1,
		.m_IsScripted = true,
	};

	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, options, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < editor::StartupFrameCount(options); ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	ImGuiWindow* history = ImGui::FindWindowByName("History");
	REQUIRE(history != nullptr);
	ImGui::DockContextProcessUndockWindow(ImGui::GetCurrentContext(), history);
	DrawEditorFrame(*workspace);
	ImGui::SetWindowCollapsed("History", true);
	DrawEditorFrame(*workspace);
	REQUIRE(history->Collapsed);

	REQUIRE(editor::TourNext(workspace->m_Tour, *workspace->m_Document));
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	CHECK_FALSE(history->Collapsed);
}

// --import FILE.mtlx imports the file on the first frame (a recording shows the example live); a file that does not import
// fails the run instead of showing another document.
TEST_CASE("TheStartupImportOpensAMaterialXExample")
{
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());
	const std::string example = std::string(PRISMLAB_EXAMPLES_FOLDER) + "01_BrushedCopper.mtlx";
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace
	(
		*workspace,
		{
			.m_Scene = "empty",
			.m_ImportPath = example.c_str(),
			.m_IsScripted = true,
		},
		{ .m_Registry = &Registry() }
	);

	DrawEditorFrame(*workspace); // frame 0
	DrawEditorFrame(*workspace); // frame 1 imports
	CHECK(workspace->m_StartupFailure.empty());
	CHECK(!workspace->m_Document->View().m_Nodes.empty());

	const std::unique_ptr<editor::Workspace> missing = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace
	(
		*missing,
		{
			.m_Scene = "empty",
			.m_ImportPath = "no_such_file.mtlx",
			.m_IsScripted = true,
		},
		{ .m_Registry = &Registry() }
	);

	DrawEditorFrame(*missing);
	DrawEditorFrame(*missing);
	CHECK(!missing->m_StartupFailure.empty());
}

TEST_CASE("TheStartupDocumentOpensASavedDocumentAndRefusesInvalidFiles")
{
	const HeadlessUI headless;
	const u64 ticks = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
	const std::filesystem::path folder =
		std::filesystem::temp_directory_path() / ("prismlab_document_test_" + std::to_string(ticks));

	std::error_code error;
	REQUIRE(std::filesystem::create_directory(folder, error));
	const std::string savedPath = (folder / "saved.prismdoc").string();
	const std::string invalidPath = (folder / "invalid.prismdoc").string();
	const std::string missingPath = (folder / "missing.prismdoc").string();

	const std::unique_ptr<editor::Workspace> source = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*source, { .m_Scene = "pbr" }, { .m_Registry = &Registry() });
	const std::size_t savedNodeCount = source->m_Document->View().m_Nodes.size();
	REQUIRE(editor::SaveDocumentToPath(*source, savedPath.c_str()));

	const std::unique_ptr<editor::Workspace> opened = std::make_unique<editor::Workspace>();
	const editor::WorkspaceOptions openOptions =
	{
		.m_Scene = "empty",
		.m_DocumentPath = savedPath.c_str(),
		.m_IsScripted = true,
	};

	editor::InitializeWorkspace(*opened, openOptions, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < editor::StartupFrameCount(openOptions); ++frame)
	{
		DrawEditorFrame(*opened);
	}

	CHECK(opened->m_StartupFailure.empty());
	CHECK(opened->m_Document->View().m_Nodes.size() == savedNodeCount);

	{
		std::ofstream invalid(invalidPath);
		invalid << "not a prism document";
	}
	const auto checkFailure = [&](const std::string& path)
	{
		const std::unique_ptr<editor::Workspace> failed = std::make_unique<editor::Workspace>();
		const editor::WorkspaceOptions options =
		{
			.m_Scene = "empty",
			.m_DocumentPath = path.c_str(),
			.m_IsScripted = true,
		};

		editor::InitializeWorkspace(*failed, options, { .m_Registry = &Registry() });

		for (u32 frame = 0; frame < editor::StartupFrameCount(options); ++frame)
		{
			DrawEditorFrame(*failed);
		}

		CHECK_FALSE(failed->m_StartupFailure.empty());
	};

	checkFailure(missingPath);
	checkFailure(invalidPath);

	std::filesystem::remove_all(folder, error);
}

namespace
{
	// An empty folder under the temporary folder, removed with the object.
	struct StartupDocumentFolder
	{
		explicit StartupDocumentFolder(const char* name)
		{
			const u64 ticks = static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
			const std::string folderName = std::string("prismlab_startup_") + name + std::to_string(ticks);
			m_Path = std::filesystem::temp_directory_path() / folderName;
			std::error_code error;
			m_IsCreated = std::filesystem::create_directory(m_Path, error);
		}

		~StartupDocumentFolder()
		{
			std::error_code error;
			std::filesystem::remove_all(m_Path, error);
		}

		StartupDocumentFolder(const StartupDocumentFolder&) = delete;
		StartupDocumentFolder& operator=(const StartupDocumentFolder&) = delete;

		std::string File(const char* name) const
		{
			return (m_Path / name).string();
		}

		std::filesystem::path m_Path;
		bool m_IsCreated = false;
	};

	// Starts a workspace like the editor does for these options and draws the frames of its startup.
	std::unique_ptr<editor::Workspace> RunStartup(const editor::WorkspaceOptions& options)
	{
		std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		editor::InitializeWorkspace(*workspace, options, { .m_Registry = &Registry() });

		for (u32 frame = 0; frame < editor::StartupFrameCount(options); ++frame)
		{
			DrawEditorFrame(*workspace);
		}

		return workspace;
	}

	// Saves the scene `scene` as a document at `path`.
	bool SaveSceneAsDocument(const char* scene, const char* path)
	{
		const std::unique_ptr<editor::Workspace> source = std::make_unique<editor::Workspace>();
		editor::InitializeWorkspace(*source, { .m_Scene = scene }, { .m_Registry = &Registry() });

		return editor::SaveDocumentToPath(*source, path);
	}
} // namespace

// A document that opens, but with a warning (here: a link the type rule refuses is left out), fails a scripted run.
TEST_CASE("TheStartupDocumentThatOpensWithAWarningFailsTheScriptedRun")
{
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());
	const StartupDocumentFolder folder("warning");
	REQUIRE(folder.m_IsCreated);

	// TextureCoordinate gives a vec2 and the "a" input (the second one) of MixColor takes a colour: the file is valid, the
	// graph refuses the link
	editor::DocumentFile file;
	file.m_Nodes.resize(2);
	file.m_Nodes[0].m_Type = "TextureCoordinate";
	file.m_Nodes[1].m_Type = "MixColor";
	file.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 1,
		}
	);

	const std::string path = folder.File("refused_link.prismdoc");

	{
		std::ofstream out(path, std::ios::binary);
		out << editor::WriteDocumentText(Registry(), file);
	}

	const std::unique_ptr<editor::Workspace> scripted = RunStartup
	(
		{
			.m_Scene = "empty",
			.m_DocumentPath = path.c_str(),
			.m_IsScripted = true,
		}
	);

	CHECK(scripted->m_Document->View().m_Nodes.size() == 2); // it did open
	CHECK(scripted->m_Document->View().m_Links.empty());
	CHECK(scripted->m_StartupFailure.find("link(s) were left out") != std::string::npos);
}

// A failure the workspace already has (an unknown --open panel) is not erased by a document that opens cleanly.
TEST_CASE("TheStartupDocumentKeepsTheFailureOfAnUnknownPanel")
{
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());
	const StartupDocumentFolder folder("panel");
	REQUIRE(folder.m_IsCreated);
	const std::string path = folder.File("good.prismdoc");
	REQUIRE(SaveSceneAsDocument("pbr", path.c_str()));

	const std::unique_ptr<editor::Workspace> workspace = RunStartup
	(
		{
			.m_Scene = "empty",
			.m_OpenPanel = "no-such-panel",
			.m_DocumentPath = path.c_str(),
			.m_IsScripted = true,
		}
	);

	CHECK(!workspace->m_Document->View().m_Nodes.empty()); // the document opened
	CHECK(workspace->m_StartupFailure.starts_with("Unknown panel"));
}

// A document whose material does not compile fails a scripted run; a window opens it as usual.
TEST_CASE("TheStartupDocumentWhoseMaterialDoesNotCompileFailsOnlyTheScriptedRun")
{
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());
	const StartupDocumentFolder folder("compile");
	REQUIRE(folder.m_IsCreated);
	const std::string path = folder.File("broken.prismdoc");
	REQUIRE(SaveSceneAsDocument("pbr_error", path.c_str()));

	const std::unique_ptr<editor::Workspace> scripted = RunStartup
	(
		{
			.m_Scene = "empty",
			.m_DocumentPath = path.c_str(),
			.m_IsScripted = true,
		}
	);

	REQUIRE(scripted->m_Document->Material() != nullptr);
	CHECK(scripted->m_Document->Material()->m_ErrorCount > 0);
	CHECK(scripted->m_StartupFailure.starts_with("Material does not compile"));

	const std::unique_ptr<editor::Workspace> window = RunStartup
	(
		{
			.m_Scene = "empty",
			.m_DocumentPath = path.c_str(),
			.m_IsScripted = false,
		}
	);

	REQUIRE(window->m_Document->Material() != nullptr);
	CHECK(window->m_Document->Material()->m_ErrorCount > 0); // it opened, with its errors in the Log
	CHECK(window->m_StartupFailure.empty());

	// a document that compiles stays a success
	const std::string goodPath = folder.File("good.prismdoc");
	REQUIRE(SaveSceneAsDocument("pbr", goodPath.c_str()));

	const std::unique_ptr<editor::Workspace> good = RunStartup
	(
		{
			.m_Scene = "empty",
			.m_DocumentPath = goodPath.c_str(),
			.m_IsScripted = true,
		}
	);

	CHECK(good->m_StartupFailure.empty());
}

TEST_CASE("UnknownStartupSceneFallsBackToMaterial")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "no-such-scene" }, { .m_Registry = &Registry() });
	REQUIRE(workspace->m_Document != nullptr);
	const std::unique_ptr<editor::Workspace> expected = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*expected, "material"));
	CHECK(workspace->m_Document->View().m_Nodes.size() == expected->m_Document->View().m_Nodes.size());

	CHECK(workspace->m_Document->View().m_Links.size() == expected->m_Document->View().m_Links.size());
}

TEST_CASE("LoadingAnUnknownSceneKeepsTheDocument")
{
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "empty"));
	const editor::IDocument* const before = workspace->m_Document.get();
	CHECK(!editor::LoadScene(*workspace, "no-such-scene"));
	CHECK(workspace->m_Document.get() == before);
}

TEST_CASE("ATourStepFindsNoNodeThatWasUndone")
{
	editor::TourFile file;
	file.m_Steps.resize(4);
	file.m_Steps[0].m_Command = editor::TourCommand::ADD_NODE;
	file.m_Steps[0].m_NodeType = "Value";
	file.m_Steps[1].m_Command = editor::TourCommand::UNDO;
	file.m_Steps[2].m_Command = editor::TourCommand::ADD_NODE;
	file.m_Steps[2].m_NodeType = "Value";
	file.m_Steps[2].m_Position[0] = 300.0f;
	file.m_Steps[3].m_Command = editor::TourCommand::MOVE_NODE;
	file.m_Steps[3].m_Node = 0; // the undone one
	file.m_Steps[3].m_Position[1] = 80.0f;

	for (bool useGraph : BACKENDS)
	{
		editor::TourRun run;
		editor::StartTour(run, file, false);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		editor::BeginTour(run, *document);
		REQUIRE(editor::TourNext(run, *document));
		CHECK(editor::TourNodeViewIndex(run, *document, 0) == 0);
		REQUIRE(editor::TourNext(run, *document));
		CHECK(editor::TourNodeViewIndex(run, *document, 0) == editor::NO_TOUR_INDEX);
		REQUIRE(editor::TourNext(run, *document));
		// the new node took its view index, not its place
		CHECK(editor::TourNodeViewIndex(run, *document, 0) == editor::NO_TOUR_INDEX);

		CHECK(editor::TourNodeViewIndex(run, *document, 1) == 0);
		const std::vector<ui::Vec2> before = Positions(*document);
		CHECK(!editor::TourNext(run, *document));
		CHECK(!run.m_Error.empty());
		CHECK(SamePositions(Positions(*document), before));
	}
}

TEST_CASE("EditsBetweenTourStepsStayAsABranch")
{
	const editor::TourFile file = LoadBasicsTour();
	editor::TourRun run;
	editor::StartTour(run, file, false);
	std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
	REQUIRE(document != nullptr);
	editor::BeginTour(run, *document);
	REQUIRE(editor::TourNext(run, *document));
	REQUIRE(editor::TourNext(run, *document)); // one node added
	CHECK(!editor::IsTourOffPath(run, *document));
	const u32 node = editor::TourNodeViewIndex(run, *document, 0);
	REQUIRE(node != editor::NO_TOUR_INDEX);
	// the user plays with the graph
	document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 120.0f });

	const u32 userState = document->History()->m_Current;
	CHECK(editor::IsTourOffPath(run, *document));
	REQUIRE(editor::ReturnToTour(run, *document));
	CHECK(!editor::IsTourOffPath(run, *document));
	CHECK((document->History()->m_Current != userState &&
		userState < undo::StepCount(*document->History()))); // kept

	REQUIRE(editor::TourNext(run, *document));
	CHECK(document->View().m_Nodes.size() == 2);
}

// A Redo step makes the tour's own edit again, also after an edit of the user became the branch undone last.
TEST_CASE("ATourRedoFollowsTheTourAfterAnEditOfTheUser")
{
	editor::TourFile file;
	file.m_Scene = "empty";
	file.m_Steps.resize(4);
	file.m_Steps[0].m_Command = editor::TourCommand::ADD_NODE;
	file.m_Steps[0].m_NodeType = "Value";
	file.m_Steps[1].m_Command = editor::TourCommand::ADD_NODE;
	file.m_Steps[1].m_NodeType = "Value";
	file.m_Steps[2].m_Command = editor::TourCommand::UNDO;
	file.m_Steps[3].m_Command = editor::TourCommand::REDO;

	editor::TourRun run;
	editor::StartTour(run, file, false);
	std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
	REQUIRE(document != nullptr);
	editor::BeginTour(run, *document);

	for (u32 step = 0; step < 3; ++step)
	{
		REQUIRE_MESSAGE(editor::TourNext(run, *document), run.m_Error);
	}

	const u32 node = editor::TourNodeViewIndex(run, *document, 0);
	REQUIRE(node != editor::NO_TOUR_INDEX);
	document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 120.0f });
	REQUIRE(editor::IsTourOffPath(run, *document));
	REQUIRE(editor::ReturnToTour(run, *document));
	REQUIRE_MESSAGE(editor::TourNext(run, *document), run.m_Error);
	CHECK(document->View().m_Nodes.size() == 2); // the second node again, not the move of the first
	CHECK(run.m_StateAfter[3] == run.m_StateAfter[1]);
}

TEST_CASE("EnterChoosesFromWhatWasTypedInTheSameFrame")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	ImGuiIO& io = ImGui::GetIO();
	io.ConfigInputTrickleEventQueue = false; // the text and Enter come in one frame
	const bool isMinimapShown = workspace->m_CanvasOptions.m_ShowMinimap;
	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	io.AddInputCharactersUTF8("minimap");
	io.AddKeyEvent(ImGuiKey_Enter, true);
	DrawEditorFrame(*workspace);
	CHECK(!workspace->m_IsPaletteOpen);
	CHECK(workspace->m_CanvasOptions.m_ShowMinimap != isMinimapShown);
	io.AddKeyEvent(ImGuiKey_Enter, false);
	DrawEditorFrame(*workspace);

	const size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	workspace->m_IsSearchOpen = true;
	workspace->m_WasSearchJustOpened = true;
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	io.AddInputCharactersUTF8("noise");
	io.AddKeyEvent(ImGuiKey_Enter, true);
	DrawEditorFrame(*workspace);
	const ui::GraphView view = workspace->m_Document->View();
	REQUIRE(view.m_Nodes.size() == nodeCount + 1);
	const std::string addedTitle = view.m_Nodes.back().m_Title;
	CAPTURE(addedTitle);
	CHECK(addedTitle.find("Noise") != std::string::npos);
}

TEST_CASE("ControlPOpensAndEscapeClosesTheCommandPalette")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(!workspace->m_IsPaletteOpen);
	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_P, true);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_IsPaletteOpen);
	io.AddKeyEvent(ImGuiKey_P, false);
	io.AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_Escape, true);
	DrawEditorFrame(*workspace);
	CHECK(!workspace->m_IsPaletteOpen);
	io.AddKeyEvent(ImGuiKey_Escape, false);
	DrawEditorFrame(*workspace);
}

TEST_CASE("EscapeThatClosesTheDiscardQuestionDoesNotDismissTheRecoveryOffer")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material" }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const u32 node = 0;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });
	// assigned, not designated: GCC and clang warn about the members a designated list leaves out
	editor::RecoveryOffer firstOffer;
	firstOffer.m_AutosavePath = "offer_one.autosave";
	editor::RecoveryOffer secondOffer;
	secondOffer.m_AutosavePath = "offer_two.autosave";
	workspace->m_Autosave.m_RecoveryOffers.push_back(firstOffer);
	workspace->m_Autosave.m_RecoveryOffers.push_back(secondOffer);
	REQUIRE(!editor::RequestDiscard(*workspace, editor::DiscardAction::NEW_SCENE, "empty"));

	// the question about the open document is drawn and open
	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(workspace->m_PendingDiscard == editor::DiscardAction::NEW_SCENE);
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
	DrawEditorFrame(*workspace);
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);

	// Escape answered the question; the offers wait for their own turn
	CHECK(workspace->m_PendingDiscard == editor::DiscardAction::NONE);
	CHECK(workspace->m_Autosave.m_RecoveryOffers.size() == 2);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_Autosave.m_RecoveryOffers.size() == 2);
}

TEST_CASE("AStartupTourWithMoreStepsThanItHasEndsWithoutAnError")
{
	const HeadlessUI headless;
	const std::string tourPath = std::string(PRISMLAB_TOUR_FOLDER) + "NodeEditorBasics" + editor::TOUR_FILE_EXTENSION;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace
	(
		*workspace,
		{
			.m_Scene = "empty",
			.m_TourPath = tourPath.c_str(),
			.m_TourStepCount = 1000,
			.m_IsScripted = true,
		},
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	// the tour ran to its end: that is no failure, and the log has no error line without a reason
	CHECK(workspace->m_StartupFailure.empty());
	u32 errorCount = 0;

	for (const editor::LogLine& line : workspace->m_Log)
	{
		errorCount += line.m_Level == editor::LogLevel::ERR ? 1u : 0u;
	}

	CHECK(errorCount == 0);
}

// The number is the one the tour window shows, which counts from 1.
TEST_CASE("AStartupTourNamesTheStepThatFailed")
{
	constexpr const char* TOUR_PATH = "startup_tour_with_a_bad_step.tour.json";
	constexpr std::string_view TOUR_TEXT = R"({ "m_Version": 1, "m_Name": "Bad step", "m_Scene": "empty", "m_Steps": [
		{ "m_Title": "Text only" },
		{ "m_Title": "Bad", "m_Command": "ADD_NODE", "m_NodeType": "No such node" } ] })";
	std::FILE* file = std::fopen(TOUR_PATH, "wb");
	REQUIRE(file != nullptr);
	const std::size_t written = std::fwrite(TOUR_TEXT.data(), 1, TOUR_TEXT.size(), file);
	std::fclose(file);
	REQUIRE(written == TOUR_TEXT.size());

	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace
	(
		*workspace,
		{
			.m_Scene = "empty",
			.m_TourPath = TOUR_PATH,
			.m_TourStepCount = 2,
			.m_IsScripted = true,
		},
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	std::remove(TOUR_PATH);
	CHECK_MESSAGE(workspace->m_StartupFailure.starts_with("Tour step 2: unknown node type"), workspace->m_StartupFailure);
}

TEST_CASE("ControlYRedoesAGraphEdit")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "material", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(!workspace->m_Document->View().m_Nodes.empty());
	const u32 node = 0;
	const ui::Vec2 original = workspace->m_Document->View().m_Nodes[node].m_Position;
	workspace->m_Document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 40.0f, .y = 0.0f });

	const ui::Vec2 moved = workspace->m_Document->View().m_Nodes[node].m_Position;
	REQUIRE(moved.x != original.x);
	REQUIRE(workspace->m_Document->Undo());
	CHECK(workspace->m_Document->View().m_Nodes[node].m_Position.x == original.x);
	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_Y, true);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_Document->View().m_Nodes[node].m_Position.x == moved.x);
	io.AddKeyEvent(ImGuiKey_Y, false);
	io.AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
}

TEST_CASE("EditorGraphFeaturesTourIsBundled")
{
	const bool isBundled = std::any_of
	(
		std::begin(editor::BUNDLED_TOURS),
		std::end(editor::BUNDLED_TOURS),
		[](const editor::BundledTour& bundled) { return std::string_view(bundled.m_FileStem) == "AllFeatures"; }
	);

	CHECK(isBundled);
}

TEST_CASE("EveryBundledTourPlaysToItsEndAndBackInTheEditor")
{
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());

	for (const editor::BundledTour& bundled : editor::BUNDLED_TOURS)
	{
		const std::string tourName = bundled.m_FileStem;
		CAPTURE(tourName);
		const editor::TourFile file = LoadBundledTour(bundled.m_FileStem);
		REQUIRE(!file.m_Steps.empty());
		const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

		const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + bundled.m_FileStem + editor::TOUR_FILE_EXTENSION;
		REQUIRE(editor::StartTourFromPath(*workspace, path.c_str()));
		DrawEditorFrame(*workspace); // begins the tour on a fresh document of its scene
		editor::TourRun& run = workspace->m_Tour;
		REQUIRE(run.m_Status == editor::TourStatus::RUNNING);
		u32 shownSteps = 0;

		while (run.m_Status == editor::TourStatus::RUNNING)
		{
			REQUIRE_MESSAGE(editor::TourNext(run, *workspace->m_Document), run.m_Error);
			DrawEditorFrame(*workspace); // the step's panel setup and highlight
			++shownSteps;
			const editor::TourStep* shown = editor::ShownTourStep(run);
			REQUIRE(shown != nullptr);
			const editor::TourStep& step = *shown;

			if (step.m_OpenPanel == "stress-3d" || step.m_OpenPanel == "stress-viewport")
			{
				const bool wants3D = step.m_OpenPanel == "stress-3d";

				CHECK(workspace->m_StressPanel.m_DisplayMode == (wants3D ? STRESS_DISPLAY_3D : STRESS_DISPLAY_MAP));

				CHECK(workspace->m_StressPanel.m_ShowsInViewport == (step.m_OpenPanel == "stress-viewport"));
			}

			if (step.m_OpenPanel == "model-viewer-graph")
			{
				CHECK(workspace->m_ModelViewerPanel.m_Request.m_UsesGraphMaterial);
				// the step asks the user to put the graph on the model: a graph of another kind has no material for it
				CHECK(workspace->m_Document->Material() != nullptr);
			}

			const editor::TourPanelTarget* panel = editor::FindTourPanelTarget(step.m_Highlight);

			if (panel != nullptr && panel->m_IsFocused)
			{
				// brought to the front: the window the keyboard goes to
				const ImGuiWindow* focused = GImGui->NavWindow;
				CHECK((focused != nullptr && std::strcmp(focused->Name, panel->m_WindowName) == 0));
			}
		}

		CHECK(run.m_Status == editor::TourStatus::FINISHED);
		CHECK(shownSteps == file.m_Steps.size());
		CHECK(run.m_Error.empty());

		while (editor::TourBack(run, *workspace->m_Document))
		{
			DrawEditorFrame(*workspace);
		}

		CHECK(editor::ShownTourStep(run) == nullptr);
		CHECK(run.m_Error.empty());

		// A half-built graph may not compile between steps, so that one error line is allowed; any other error line,
		// however it is worded, fails the run.
		const std::string_view allowedPrefix = "Material does not compile";

		for (const editor::LogLine& line : workspace->m_Log)
		{
			const bool isError = line.m_Level == editor::LogLevel::ERR;
			const bool isAllowed = std::string_view(line.m_Text).substr(0, allowedPrefix.size()) == allowedPrefix;
			const bool isAcceptable = !isError || isAllowed;
			CHECK_MESSAGE(isAcceptable, line.m_Text);
		}
	}
}

// The showcase tour visits every editor panel and uses every graph command, typed values of two types and a branch.
TEST_CASE("TheShowcaseTourVisitsEveryPanelAndEveryGraphCommand")
{
	const editor::TourFile file = LoadBundledTour("CompleteFeatureShowcase");
	REQUIRE(!file.m_Steps.empty());

	for (const editor::TourPanelTarget& panel : editor::TOUR_PANEL_TARGETS)
	{
		const std::string name = panel.m_Name;
		CAPTURE(name);
		const bool isHighlighted = std::any_of
		(
			file.m_Steps.begin(),
			file.m_Steps.end(),
			[&name](const editor::TourStep& step) { return step.m_Highlight == name; }
		);

		CHECK(isHighlighted);
	}

	const auto hasCommand = [&file](editor::TourCommand command)
	{
		return std::any_of
		(
			file.m_Steps.begin(),
			file.m_Steps.end(),
			[command](const editor::TourStep& step) { return step.m_Command == command; }
		);
	};

	constexpr editor::TourCommand GRAPH_COMMANDS[] =
	{
		editor::TourCommand::ADD_NODE,
		editor::TourCommand::CONNECT,
		editor::TourCommand::SET_VALUE,
		editor::TourCommand::MOVE_NODE,
		editor::TourCommand::SET_ACTIVE,
		editor::TourCommand::UNDO,
		editor::TourCommand::REDO,
		editor::TourCommand::JUMP_TO_STEP,
	};

	for (const editor::TourCommand command : GRAPH_COMMANDS)
	{
		CAPTURE(static_cast<u32>(command));
		CHECK(hasCommand(command));
	}

	const auto hasValueType = [&file](editor::TourValueType type)
	{
		return std::any_of
		(
			file.m_Steps.begin(),
			file.m_Steps.end(),
			[type](const editor::TourStep& step)
			{
				return step.m_Command == editor::TourCommand::SET_VALUE && step.m_ValueType == type;
			}
		);
	};

	CHECK(hasValueType(editor::TourValueType::FLOAT));
	CHECK(hasValueType(editor::TourValueType::COLOR3));

	for (const char* setup : editor::TOUR_PANEL_SETUPS)
	{
		const std::string name = setup;
		CAPTURE(name);
		const bool isOpened = std::any_of
		(
			file.m_Steps.begin(),
			file.m_Steps.end(),
			[&name](const editor::TourStep& step) { return step.m_OpenPanel == name; }
		);

		CHECK(isOpened);
	}

	const bool isInTheMenu = std::any_of
	(
		std::begin(editor::BUNDLED_TOURS),
		std::end(editor::BUNDLED_TOURS),
		[](const editor::BundledTour& bundled)
		{
			return std::string_view(bundled.m_FileStem) == "CompleteFeatureShowcase" &&
				std::string_view(bundled.m_MenuName) == "Complete Feature Showcase";
		}
	);

	CHECK(isInTheMenu);
}

namespace
{
	// The example tours and the example each one rebuilds.
	struct ExampleTour
	{
		const char* m_FileStem;
		const char* m_Example; // under Examples/
	};

	constexpr ExampleTour EXAMPLE_TOURS[] =
	{
		{ .m_FileStem = "BrushedCopperPBR", .m_Example = "01_BrushedCopper.mtlx" },
		{ .m_FileStem = "GlossyCarPaintPBR", .m_Example = "02_GlossyCarPaint.mtlx" },
		{ .m_FileStem = "EmissiveEnergyCorePBR", .m_Example = "03_EmissiveEnergyCore.mtlx" },
		{ .m_FileStem = "MatteCeramicPBR", .m_Example = "04_MatteCeramic.mtlx" },
		{
			.m_FileStem = "ProceduralAnodizedMetalPBR",
			.m_Example = "05_ProceduralAnodizedMetal.mtlx",
		},
	};

	// Names of the pairs of node cards of `document` that overlap, as "title / title".
	std::vector<std::string> OverlappingCards(const editor::IDocument& document)
	{
		const ui::GraphView view = document.View();
		const std::vector<u8> isLinked = ui::FindLinkedSockets(view);
		std::vector<std::string> overlaps;

		const auto cardRect = [&](const ui::NodeRow& node)
		{
			const f32 width = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
			const f32 height = ui::NodeCardHeight(view, node, isLinked);

			return std::array<f32, 4>
			{
				node.m_Position.x,
				node.m_Position.y,
				node.m_Position.x + width,
				node.m_Position.y + height,
			};
		};

		for (u32 i = 0; i < view.m_Nodes.size(); ++i)
		{
			const std::array<f32, 4> a = cardRect(view.m_Nodes[i]);

			for (u32 j = i + 1; j < view.m_Nodes.size(); ++j)
			{
				const std::array<f32, 4> b = cardRect(view.m_Nodes[j]);

				if (a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3])
				{
					overlaps.push_back(std::string(view.m_Nodes[i].m_Title) + " / " + view.m_Nodes[j].m_Title);
				}
			}
		}

		return overlaps;
	}
} // namespace

// The cards have a preview picture and, for an unlinked vector input, a row per number: the import counts both.
TEST_CASE("ImportedNodegraphCardsLieOnNoOtherCard")
{
	constexpr i32 FIRST_TENTH = -20; // of a MaterialX position unit, which is one card row
	constexpr i32 LAST_TENTH = 20;
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (i32 tenth = FIRST_TENTH; tenth <= LAST_TENTH; ++tenth)
	{
		const std::string ypos = std::to_string(static_cast<f32>(tenth) / 10.0f);
		const std::string text = std::string("<materialx version=\"1.39\"><nodegraph name=\"g\">") +
			"<normalize name=\"p\" type=\"vector3\" xpos=\"0\" ypos=\"" + ypos + "\">" +
			"<input name=\"in\" type=\"vector3\" value=\"0.2, 0.75, 1.0\" /></normalize>" +
			"<convert name=\"c\" type=\"color3\" xpos=\"2\" ypos=\"" + ypos + "\">" +
			"<input name=\"in\" type=\"vector3\" nodename=\"p\" /></convert>" +
			"<output name=\"out\" type=\"color3\" nodename=\"c\" /></nodegraph>" +
			"<open_pbr_surface name=\"s\" type=\"surfaceshader\" xpos=\"0\" ypos=\"0\">" +
			"<input name=\"base_color\" type=\"color3\" nodegraph=\"g\" output=\"out\" /></open_pbr_surface>" +
			"<surfacematerial name=\"m\" type=\"material\" xpos=\"4\" ypos=\"0\">" +
			"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial></materialx>";

		CAPTURE(ypos);
		REQUIRE(editor::ImportMaterialXText(*workspace, text, "cards"));
		REQUIRE(workspace->m_Document->View().m_Nodes.size() >= 3);

		for (const std::string& overlap : OverlappingCards(*workspace->m_Document))
		{
			FAIL_CHECK("overlapping cards: ", overlap);
		}
	}
}

// Two sources of one mix stand in one column. The second text gives one of them a place that the other would cover.
TEST_CASE("ImportedCardsWithoutPositionsLieOnNoOtherCard")
{
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

	for (const char* const position : { "", " xpos=\"0\" ypos=\"0.9\"" })
	{
		const std::string text = std::string("<materialx version=\"1.39\">") +
			"<constant name=\"a\" type=\"color3\"><input name=\"value\" type=\"color3\" value=\"0.2, 0.7, 1.0\" /></constant>" +
			"<constant name=\"b\" type=\"color3\"" + position + ">" +
			"<input name=\"value\" type=\"color3\" value=\"1.0, 0.7, 0.2\" /></constant>" +
			"<mix name=\"x\" type=\"color3\"><input name=\"fg\" type=\"color3\" nodename=\"a\" />" +
			"<input name=\"bg\" type=\"color3\" nodename=\"b\" />" +
			"<input name=\"mix\" type=\"float\" value=\"0.5\" /></mix>" +
			"<open_pbr_surface name=\"s\" type=\"surfaceshader\">" +
			"<input name=\"base_color\" type=\"color3\" nodename=\"x\" /></open_pbr_surface>" +
			"<surfacematerial name=\"m\" type=\"material\">" +
			"<input name=\"surfaceshader\" type=\"surfaceshader\" nodename=\"s\" /></surfacematerial></materialx>";

		CAPTURE(position);
		REQUIRE(editor::ImportMaterialXText(*workspace, text, "cards"));
		REQUIRE(workspace->m_Document->View().m_Nodes.size() == 5);

		for (const std::string& overlap : OverlappingCards(*workspace->m_Document))
		{
			FAIL_CHECK("overlapping cards: ", overlap);
		}
	}
}

// Each example tour builds the graph File > Import MaterialX makes of its example, compiles it with no errors and
// places no card over another.
TEST_CASE("EveryExampleTourBuildsItsExample")
{
	const HeadlessUI headless;
	REQUIRE(editor::IsMaterialSceneAvailable());

	for (const ExampleTour& tour : EXAMPLE_TOURS)
	{
		const std::string tourName = tour.m_FileStem;
		CAPTURE(tourName);
		const editor::TourFile file = LoadBundledTour(tour.m_FileStem);
		REQUIRE(!file.m_Steps.empty());
		editor::TourRun run;
		REQUIRE(editor::StartTour(run, file, false) == editor::TourStatus::READY);
		std::unique_ptr<editor::IDocument> built = editor::MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
		REQUIRE(built != nullptr);
		editor::BeginTour(run, *built);

		while (run.m_Status == editor::TourStatus::RUNNING)
		{
			REQUIRE_MESSAGE(editor::TourNext(run, *built), run.m_Error);
		}

		built->Update();
		REQUIRE(built->Material() != nullptr);
		CHECK(built->Material()->m_IsOk);
		CHECK(built->Material()->m_ErrorCount == 0);

		for (const std::string& overlap : OverlappingCards(*built))
		{
			FAIL_CHECK("overlapping cards: " << overlap);
		}

		// The example, imported as File > Import MaterialX does it.
		const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
		editor::InitializeWorkspace(*workspace, { .m_Scene = "empty", .m_IsScripted = true }, { .m_Registry = &Registry() });

		const std::string example = std::string(PRISMLAB_EXAMPLES_FOLDER) + tour.m_Example;
		REQUIRE(editor::ImportMaterialXFile(*workspace, example.c_str()));

		for (const std::string& overlap : OverlappingCards(*workspace->m_Document))
		{
			FAIL_CHECK("overlapping cards of the example: " << overlap);
		}

		const GraphSummary expected = Summarize(*workspace->m_Document);
		const GraphSummary actual = Summarize(*built);
		CHECK(actual.m_Nodes == expected.m_Nodes);
		CHECK(actual.m_Links == expected.m_Links);
		CHECK(actual.m_Inputs.size() == expected.m_Inputs.size());

		for (const auto& [input, value] : expected.m_Inputs)
		{
			const auto found = actual.m_Inputs.find(input);
			CHECK_MESSAGE(found != actual.m_Inputs.end(), input);

			if (found != actual.m_Inputs.end())
			{
				CHECK_MESSAGE(found->second == value, input);
			}
		}

		if (tourName == "BrushedCopperPBR")
		{
			// The typed colour step is one undo step and lands exactly.
			CHECK(actual.m_Inputs.at("RGB.color") == "color 0.9200 0.5000 0.3000");
		}
	}
}

TEST_CASE("TourSetValueWritesTypedValuesAndRefusesOtherTypes")
{
	for (const bool useGraph : BACKENDS)
	{
		CAPTURE(useGraph);
		std::unique_ptr<editor::IDocument> document = editor::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		editor::TourFile file;
		file.m_Scene = "empty";
		const char* const types[] = { "Integer", "Boolean Math", "Mapping", "RGB", "Value" };

		for (u32 i = 0; i < std::size(types); ++i)
		{
			editor::TourStep add;
			add.m_Command = editor::TourCommand::ADD_NODE;
			add.m_NodeType = types[i];
			add.m_Position[0] = 300.0f * static_cast<f32>(i);
			file.m_Steps.push_back(add);
		}

		auto setValue = [&file](i32 node, const char* input, editor::TourValueType type, f32 value, f32 x, f32 y, f32 z)
		{
			editor::TourStep step;
			step.m_Command = editor::TourCommand::SET_VALUE;
			step.m_Node = node;
			step.m_Input = input;
			step.m_ValueType = type;
			step.m_Value = value;
			step.m_Vector[0] = x;
			step.m_Vector[1] = y;
			step.m_Vector[2] = z;
			file.m_Steps.push_back(step);
		};

		setValue(0, "Integer", editor::TourValueType::INT, 7.0f, 0.0f, 0.0f, 0.0f);
		setValue(1, "B", editor::TourValueType::BOOL, 1.0f, 0.0f, 0.0f, 0.0f);
		setValue(2, "Location", editor::TourValueType::VECTOR3, 0.0f, 1.0f, -2.0f, 0.5f);
		setValue(3, "Color", editor::TourValueType::COLOR3, 0.0f, 0.92f, 0.5f, 0.3f);
		setValue(4, "Value", editor::TourValueType::FLOAT, 0.25f, 0.0f, 0.0f, 0.0f);
		const u32 typedSteps = static_cast<u32>(file.m_Steps.size());
		// wrong types: a colour into a number, a 2-vector into a 3-vector, a float into a colour
		setValue(4, "Value", editor::TourValueType::COLOR3, 0.0f, 1.0f, 1.0f, 1.0f);
		setValue(2, "Location", editor::TourValueType::VECTOR2, 0.0f, 1.0f, 1.0f, 0.0f);
		setValue(3, "Color", editor::TourValueType::FLOAT, 0.5f, 0.0f, 0.0f, 0.0f);
		std::string error;
		REQUIRE_MESSAGE(editor::ReadTourText(Registry(), editor::WriteTourText(Registry(), file), file, &error), error);

		editor::TourRun run;
		REQUIRE(editor::StartTour(run, file, false) == editor::TourStatus::READY);
		editor::BeginTour(run, *document);

		for (u32 step = 0; step < typedSteps; ++step)
		{
			REQUIRE_MESSAGE(editor::TourNext(run, *document), run.m_Error);
		}

		const ui::GraphView view = document->View();
		const auto socket = [&](i32 node, const char* name)
		{
			const u32 viewNode = editor::TourNodeViewIndex(run, *document, node);
			REQUIRE(viewNode != editor::NO_TOUR_INDEX);
			const u32 viewSocket = InputSocket(*document, viewNode, name);
			REQUIRE(viewSocket != ui::INVALID_INDEX);

			return view.m_Sockets[viewSocket];
		};

		CHECK(socket(0, "Integer").m_Value == 7.0f);
		CHECK(socket(1, "B").m_Value == 1.0f);
		CHECK(socket(2, "Location").m_Vector[0] == 1.0f);
		CHECK(socket(2, "Location").m_Vector[1] == -2.0f);
		CHECK(socket(2, "Location").m_Vector[2] == 0.5f);
		CHECK(socket(3, "Color").m_Color.r == 0.92f);
		CHECK(socket(3, "Color").m_Color.g == 0.5f);
		CHECK(socket(3, "Color").m_Color.b == 0.3f);
		CHECK(socket(4, "Value").m_Value == 0.25f);
		CHECK(FirstNodeOfType(*document, TypeIndex(*document, "Value")) != ui::INVALID_INDEX);

		// Each refusal starts from the same valid tour prefix and must leave its progress and document unchanged.
		for (u32 step = typedSteps; step < file.m_Steps.size(); ++step)
		{
			editor::TourRun refused = run;
			refused.m_File.m_Steps.resize(typedSteps);
			refused.m_File.m_Steps.push_back(file.m_Steps[step]);
			const u32 revision = document->Revision();
			CHECK(!editor::TourNext(refused, *document));
			CHECK(refused.m_Error.find(file.m_Steps[step].m_Input) != std::string::npos);
			CHECK(document->Revision() == revision);
			CHECK(refused.m_ShownStep == run.m_ShownStep);
		}
	}
}

TEST_CASE("TourFileRefusesBadValuesHighlightsAndPanelSetups")
{
	editor::TourFile file;
	file.m_Scene = "empty";
	file.m_Steps.resize(2);
	file.m_Steps[0].m_Command = editor::TourCommand::ADD_NODE;
	file.m_Steps[0].m_NodeType = "Integer";
	file.m_Steps[1].m_Command = editor::TourCommand::SET_VALUE;
	file.m_Steps[1].m_Node = 0;
	file.m_Steps[1].m_Input = "Integer";
	std::string error;

	const auto refuses = [&error](editor::TourFile broken, const char* reason)
	{
		error.clear();
		const bool isRead = editor::ReadTourText(Registry(), editor::WriteTourText(Registry(), broken), broken, &error);

		return !isRead && error.find(reason) != std::string::npos;
	};

	editor::TourFile fractionalInteger = file;
	fractionalInteger.m_Steps[1].m_ValueType = editor::TourValueType::INT;
	fractionalInteger.m_Steps[1].m_Value = 1.5f;
	CHECK(refuses(fractionalInteger, "whole number"));

	editor::TourFile badBool = file;
	badBool.m_Steps[1].m_ValueType = editor::TourValueType::BOOL;
	badBool.m_Steps[1].m_Value = 2.0f;
	CHECK(refuses(badBool, "0 or 1"));

	editor::TourFile unknownPanel = file;
	unknownPanel.m_Steps[1].m_Highlight = "nowhere";
	CHECK(refuses(unknownPanel, "is no panel"));

	editor::TourFile futureNode = file;
	futureNode.m_Steps[0].m_Highlight = "node:1";
	CHECK(refuses(futureNode, "names no added node"));

	editor::TourFile unknownSetup = file;
	unknownSetup.m_Steps[1].m_OpenPanel = "palette";
	CHECK(refuses(unknownSetup, "is no panel setup"));

	// Every panel target and setup is accepted; node:0 on the step that adds node 0 is too.
	editor::TourFile accepted = file;
	accepted.m_Steps[0].m_Highlight = "node:0";

	for (const editor::TourPanelTarget& target : editor::TOUR_PANEL_TARGETS)
	{
		accepted.m_Steps[1].m_Highlight = target.m_Name;
		CHECK_MESSAGE(editor::ReadTourText(Registry(), editor::WriteTourText(Registry(), accepted), accepted, &error), error);
	}

	for (const char* setup : editor::TOUR_PANEL_SETUPS)
	{
		accepted.m_Steps[1].m_OpenPanel = setup;
		CHECK_MESSAGE(editor::ReadTourText(Registry(), editor::WriteTourText(Registry(), accepted), accepted, &error), error);
	}
}

TEST_CASE("ATapThatRollsStillChoosesANodeOfTheSearchAtAPhonesScale")
{
	constexpr f32 PHONE_SCALE = 3.0f;
	constexpr f32 ROLL_PIXELS = 8.0f; // under 3 pixels at UI scale 1
	constexpr f32 HALF_ROW = 14.0f; // of the result list, at UI scale 1
	HeadlessUI headless;
	ui::ApplyScaledStyle(headless.m_Ui, ImGui::GetStyle(), PHONE_SCALE);
	ImGui::GetIO().DisplaySize = ImVec2(DISPLAY_WIDTH * PHONE_SCALE, DISPLAY_HEIGHT * PHONE_SCALE);
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	workspace->m_IsSearchOpen = true;
	workspace->m_WasSearchJustOpened = true;

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* search = FindWindowNamed("##search_results");
	REQUIRE(search != nullptr);
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	// the middle of an even number of rows is between two of them: half a row down is inside one
	const ImVec2 center = search->InnerRect.GetCenter();
	SwipeUpFrom(*workspace, ImVec2(center.x, center.y + ui::Scaled(HALF_ROW)), ROLL_PIXELS);
	CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCount + 1);
}

TEST_CASE("TwoTapsAFingersWidthApartAreADoubleClickAtAPhonesScale")
{
	constexpr f32 PHONE_SCALE = 3.0f;
	constexpr f32 TAP_DISTANCE_PIXELS = 12.0f; // 4 pixels at UI scale 1
	HeadlessUI headless;
	ui::ApplyScaledStyle(headless.m_Ui, ImGui::GetStyle(), PHONE_SCALE);
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	ImGuiIO& io = ImGui::GetIO();
	io.AddMousePosEvent(DISPLAY_WIDTH * 0.5f, DISPLAY_HEIGHT * 0.5f);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	DrawEditorFrame(*workspace);
	io.AddMousePosEvent(DISPLAY_WIDTH * 0.5f + TAP_DISTANCE_PIXELS, DISPLAY_HEIGHT * 0.5f);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	CHECK(io.MouseClickedLastCount[ImGuiMouseButton_Left] == 2);
}

namespace
{
	constexpr f32 LOW_DISPLAY_HEIGHT = 360.0f; // so low that the Inspector and the Library have more rows than room

	// A press at `start`, a move by `delta` in a few frames, and the release.
	void DragFrom(editor::Workspace& workspace, ImVec2 start, ImVec2 delta, ImGuiMouseSource source)
	{
		constexpr u32 MOVE_FRAMES = 8;
		ImGuiIO& io = ImGui::GetIO();
		io.AddMouseSourceEvent(source);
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

	// A finger's press at `start`, a move to `corner` and on to `end`, and the release.
	void DragThrough(editor::Workspace& workspace, ImVec2 start, ImVec2 corner, ImVec2 end)
	{
		constexpr u32 LEG_FRAMES = 6;
		ImGuiIO& io = ImGui::GetIO();
		io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
		io.AddMousePosEvent(start.x, start.y);
		DrawEditorFrame(workspace);
		io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
		DrawEditorFrame(workspace);

		for (u32 frame = 1; frame <= LEG_FRAMES * 2; ++frame)
		{
			const bool isFirstLeg = frame <= LEG_FRAMES;
			const ImVec2 from = isFirstLeg ? start : corner;
			const ImVec2 to = isFirstLeg ? corner : end;
			const u32 step = isFirstLeg ? frame : frame - LEG_FRAMES;
			const f32 part = static_cast<f32>(step) / static_cast<f32>(LEG_FRAMES);
			io.AddMousePosEvent(from.x + (to.x - from.x) * part, from.y + (to.y - from.y) * part);
			DrawEditorFrame(workspace);
		}

		io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
		DrawEditorFrame(workspace);
		DrawEditorFrame(workspace);
	}

	// The middle of the Inspector's row `label`, with the Inspector scrolled to its top.
	ImVec2 CenterOfInspectorField(editor::Workspace& workspace, ImGuiWindow& inspector, const char* label)
	{
		ImGui::SetScrollY(&inspector, 0.0f);

		// past the double click time: a press on the same spot as the last one would type a value instead of dragging it
		const ImGuiIO& io = ImGui::GetIO();
		const u32 waitFrames = static_cast<u32>(io.MouseDoubleClickTime / io.DeltaTime) + 2;

		for (u32 frame = 0; frame < waitFrames; ++frame)
		{
			DrawEditorFrame(workspace);
		}

		const std::string name = std::string("Inspector/Field/") + label;
		const ui::WidgetRow* row = ui::FindWidgetRow(workspace.m_Widgets, name.c_str());
		REQUIRE(row != nullptr);
		const ui::Vec2 center = (row->m_Rect.min + row->m_Rect.max) * 0.5f;
		REQUIRE(center.y < inspector.InnerRect.Max.y);

		return ImVec2(center.x, center.y);
	}

	// The showcase with its first node selected on a low screen: the Inspector scrolls.
	ImGuiWindow* OpenLowInspector(editor::Workspace& workspace, editor::WidgetProbe& probe)
	{
		ImGui::GetIO().DisplaySize = ImVec2(DISPLAY_WIDTH, LOW_DISPLAY_HEIGHT);
		editor::InitializeWorkspace(workspace, { .m_Scene = "showcase", .m_IsScripted = true }, { .m_Registry = &Registry() });
		workspace.m_Canvas.m_IsNodeSelected.Assign(static_cast<u32>(workspace.m_Document->View().m_Nodes.size()), false);
		workspace.m_Canvas.m_IsNodeSelected.Set(0);
		workspace.m_Probe = &probe;

		for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
		{
			DrawEditorFrame(workspace);
		}

		ImGuiWindow* const inspector = FindWindowNamed("Inspector");
		REQUIRE(inspector != nullptr);
		REQUIRE(inspector->ScrollMax.y > 0.0f);

		return inspector;
	}
} // namespace

TEST_CASE("AFingerSwipeFromAValueFieldScrollsTheInspectorAndKeepsTheValue")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::WidgetProbe probe;
	ImGuiWindow* const inspector = OpenLowInspector(*workspace, probe);
	const f32 width = workspace->m_Document->View().m_Nodes[0].m_Width;
	const u32 revision = workspace->m_Document->Revision();

	for (const ImVec2 swipe : { ImVec2(0.0f, -90.0f), ImVec2(30.0f, -90.0f) })
	{
		const ImVec2 field = CenterOfInspectorField(*workspace, *inspector, "Width");
		DragFrom(*workspace, field, swipe, ImGuiMouseSource_TouchScreen);
		CHECK(inspector->Scroll.y > 0.0f);
		CHECK(workspace->m_Document->View().m_Nodes[0].m_Width == width);
		CHECK(workspace->m_Document->Revision() == revision);
	}

	// a swipe from a checkbox switches nothing
	const ImVec2 checkbox = CenterOfInspectorField(*workspace, *inspector, "Is Bypassed");
	DragFrom(*workspace, checkbox, ImVec2(0.0f, -90.0f), ImGuiMouseSource_TouchScreen);
	CHECK(inspector->Scroll.y > 0.0f);
	CHECK(workspace->m_Document->Revision() == revision);
}

TEST_CASE("ASidewaysFingerDragChangesAValueOfAScrollingInspector")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::WidgetProbe probe;
	ImGuiWindow* const inspector = OpenLowInspector(*workspace, probe);
	const f32 width = workspace->m_Document->View().m_Nodes[0].m_Width;
	const ImVec2 field = CenterOfInspectorField(*workspace, *inspector, "Width");
	DragFrom(*workspace, field, ImVec2(90.0f, -10.0f), ImGuiMouseSource_TouchScreen);
	CHECK(inspector->Scroll.y == 0.0f);
	CHECK(workspace->m_Document->View().m_Nodes[0].m_Width != width);
}

TEST_CASE("AMouseDragOnAValueFieldDoesNotScrollTheInspector")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::WidgetProbe probe;
	ImGuiWindow* const inspector = OpenLowInspector(*workspace, probe);
	const f32 width = workspace->m_Document->View().m_Nodes[0].m_Width;
	const ImVec2 field = CenterOfInspectorField(*workspace, *inspector, "Width");
	DragFrom(*workspace, field, ImVec2(30.0f, -90.0f), ImGuiMouseSource_Mouse);
	CHECK(inspector->Scroll.y == 0.0f);
	CHECK(workspace->m_Document->View().m_Nodes[0].m_Width != width);
}

TEST_CASE("ADoubleTapStillTypesAValueOfAScrollingInspector")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::WidgetProbe probe;
	ImGuiWindow* const inspector = OpenLowInspector(*workspace, probe);
	const ImVec2 field = CenterOfInspectorField(*workspace, *inspector, "Width");
	DragFrom(*workspace, field, ImVec2(0.0f, 0.0f), ImGuiMouseSource_TouchScreen);
	CHECK(!ImGui::GetIO().WantTextInput);
	ImGuiIO& io = ImGui::GetIO();
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
	DrawEditorFrame(*workspace);
	io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
	DrawEditorFrame(*workspace);
	DrawEditorFrame(*workspace);
	CHECK(io.WantTextInput);
	CHECK(inspector->Scroll.y == 0.0f);
}

TEST_CASE("AFingerSwipeScrollsTheLibraryAndAddsNoNode")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::WidgetProbe probe;
	OpenLowInspector(*workspace, probe);
	const ImGuiWindow* const library = FindWindowNamed("##library_list");
	REQUIRE(library != nullptr);
	REQUIRE(library->ScrollMax.y > 0.0f);
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	const u32 revision = workspace->m_Document->Revision();
	DragFrom(*workspace, library->InnerRect.GetCenter(), ImVec2(20.0f, -90.0f), ImGuiMouseSource_TouchScreen);
	CHECK(library->Scroll.y > 0.0f);
	CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCount);
	CHECK(workspace->m_Document->Revision() == revision);
}

TEST_CASE("AFingerDragScrollsTheShortcutsWindowAndLeavesItInPlace")
{
	constexpr f32 SWIPE_PIXELS = 90.0f;
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	workspace->m_IsShortcutsWindowOpen = true;

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* shortcuts = FindWindowNamed(editor::SHORTCUTS_WINDOW_NAME);
	REQUIRE(shortcuts != nullptr);
	REQUIRE(shortcuts->ScrollMax.y > 0.0f);
	const ImVec2 position = shortcuts->Pos;
	SwipeUp(*workspace, *shortcuts, SWIPE_PIXELS);
	CHECK(shortcuts->Scroll.y > 0.0f);
	CHECK(shortcuts->Pos.x == position.x);
	CHECK(shortcuts->Pos.y == position.y);

	// a finger on the title bar still moves the window
	const ImVec2 title(position.x + shortcuts->Size.x * 0.5f, position.y + shortcuts->TitleBarHeight * 0.5f);
	SwipeUpFrom(*workspace, title, SWIPE_PIXELS * 0.5f);
	CHECK(shortcuts->Pos.y < position.y);
}

TEST_CASE("AFingerDragScrollsTheCommandPaletteAndTheNodeSearch")
{
	constexpr f32 SWIPE_PIXELS = 90.0f;
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	REQUIRE(editor::LoadScene(*workspace, "showcase"));
	workspace->m_IsPaletteOpen = true;
	workspace->m_WasPaletteJustOpened = true;

	for (u32 frame = 0; frame < 3; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* palette = FindWindowNamed("##palette_results");
	REQUIRE(palette != nullptr);
	CHECK(palette->Scroll.y == 0.0f);
	SwipeUp(*workspace, *palette, SWIPE_PIXELS);
	CHECK(palette->Scroll.y > 0.0f);
	// the swipe ran no command: the palette is still open
	CHECK(workspace->m_IsPaletteOpen);

	workspace->m_IsPaletteOpen = false;
	workspace->m_IsSearchOpen = true;
	workspace->m_WasSearchJustOpened = true;

	for (u32 frame = 0; frame < 3; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* search = FindWindowNamed("##search_results");
	REQUIRE(search != nullptr);
	CHECK(search->Scroll.y == 0.0f);
	SwipeUp(*workspace, *search, SWIPE_PIXELS);
	CHECK(search->Scroll.y > 0.0f);
	CHECK(workspace->m_IsSearchOpen);
}

TEST_CASE("AFingerDragThatStartsSidewaysCarriesARowOfALongListAway")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::WidgetProbe probe;
	OpenLowInspector(*workspace, probe); // the showcase scene has far more rows than the tree shows
	ImGui::GetIO().DisplaySize = ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT); // high enough to see the rows of the drag
	ImGui::SetWindowFocus("Outliner");

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ImGuiWindow* const tree = FindWindowNamed("##tree");
	REQUIRE(tree != nullptr);
	REQUIRE(tree->ScrollMax.y > 0.0f);
	const ui::WidgetRow* const from = ui::FindWidgetRow(workspace->m_Widgets, "OutlinerPanel/TreeNodeEx/Instance 0");
	REQUIRE(from != nullptr);
	const ui::Vec2 start = (from->m_Rect.min + from->m_Rect.max) * 0.5f;
	const ui::WidgetRow* const onto = ui::FindWidgetRow(workspace->m_Widgets, "OutlinerPanel/TreeNodeEx/Instance 2");
	REQUIRE(onto != nullptr);
	const ui::Vec2 end = (onto->m_Rect.min + onto->m_Rect.max) * 0.5f;
	DragThrough(*workspace, ImVec2(start.x, start.y), ImVec2(start.x + 40.0f, start.y), ImVec2(end.x, end.y));

	const scene::SceneTables& sceneTables = workspace->m_OutlinerPanel.m_Scene;
	const auto rowNamed = [&sceneTables](const char* name)
	{
		const auto found = std::ranges::find(sceneTables.m_Names, std::string(name));

		return static_cast<u32>(found - sceneTables.m_Names.begin());
	};

	CHECK(sceneTables.m_Parents[rowNamed("Instance 0")] == rowNamed("Instance 2"));
}

TEST_CASE("AFingerDragThatStartsSidewaysCarriesANodeFromTheLibraryToTheGraph")
{
	const HeadlessUI headless;
	const std::unique_ptr<editor::Workspace> workspace = std::make_unique<editor::Workspace>();
	editor::WidgetProbe probe;
	OpenLowInspector(*workspace, probe);
	const ImGuiWindow* const library = FindWindowNamed("##library_list");
	REQUIRE(library != nullptr);
	REQUIRE(library->ScrollMax.y > 0.0f);
	const ui::WidgetRow* const from = ui::FindWidgetRow(workspace->m_Widgets, "Workspace/Selectable/##kind/Texture Coordinate");
	REQUIRE(from != nullptr);
	const ui::Vec2 start = (from->m_Rect.min + from->m_Rect.max) * 0.5f;
	const ui::WidgetRow* const graph = ui::FindWidgetRow(workspace->m_Widgets, "CanvasDraw/InvisibleButton/##node_canvas");
	REQUIRE(graph != nullptr);
	const ui::Vec2 end = (graph->m_Rect.min + graph->m_Rect.max) * 0.5f;
	const std::size_t nodeCount = workspace->m_Document->View().m_Nodes.size();
	DragThrough(*workspace, ImVec2(start.x, start.y), ImVec2(start.x + 60.0f, start.y), ImVec2(end.x, end.y));
	CHECK(workspace->m_Document->View().m_Nodes.size() == nodeCount + 1);
}
