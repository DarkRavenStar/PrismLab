// Source/Editor/Tests/HistoryTourTests.cpp
// Headless tests of the documents' undo tree and of the guided tour.
// History: on both document backends (engine::graph and plain arrays), an edit after an undo keeps the undone branch, a
// jump across branches restores the exact view, and saving marks the state. Tour: the bundled tour runs on a fresh
// document step by step (each Next one undoable step, Back to the state before, Next again replays instead of growing new
// branches), its undo / branch / jump steps leave the tree it describes, the unsaved-work guard asks before a tour, and an
// edit between steps is detected and can be left as a branch.
// Every bundled tour (Help > Tours) reads, plays to its end and back without an error in a whole editor frame, applying its
// panel setups; the brushed copper tour builds the same graph as Examples/01_brushed_copper.mtlx; SET_VALUE writes typed
// values (float, int, bool, vector, colour) and refuses a type the input does not have; the file check refuses bad
// values, highlights and panel setups.
// Also here, for the headless editor frames: a node move a canvas reports with a refused insert, the viewport's double
// click, the menu items of recent files and the Inspector's reset button of a vector input.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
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
#include "Editor/GraphDocument.h"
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
#include "Undo/UndoHistory.h"

using namespace editor;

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
	constexpr u32 STEP_UNDO = 9;
	constexpr u32 STEP_BRANCH = 10; // specular_roughness 0.8
	constexpr u32 STEP_JUMP = 11; // back to step 8's state
	constexpr f32 DEFAULT_ROUGHNESS = 0.3f;
	constexpr f32 GLOSSY_ROUGHNESS = 0.15f;
	constexpr f32 ROUGH_ROUGHNESS = 0.8f;
	constexpr f32 DISPLAY_WIDTH = 1600.0f;
	constexpr f32 DISPLAY_HEIGHT = 900.0f;
	constexpr f32 FRAMES_PER_SECOND = 60.0f;
	// the dock layout and the tour window take some frames to appear
	constexpr u32 SETTLE_FRAMES = 6;
	// a link index far past the links of the documents of these tests
	constexpr u32 MISSING_LINK = 1000;

	const reflect::Registry& Registry()
	{
		static reflect::Registry registry = []
		{
			reflect::Registry created = reflect::MakeRegistry();
			RegisterEditorReflection(created);
			material::RegisterNodeRecords(created);
			std::string errors;
			reflect::FinalizeRegistry(created, &errors);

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
			unsigned char* pixels = nullptr;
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
	void DrawEditorFrame(Workspace& workspace)
	{
		ImGui::NewFrame();
		DrawWorkspace(workspace, FRAMES_PER_SECOND);
		ImGui::Render();
	}

	// The bundled tour `fileStem`, read and checked; an empty file (with the reason printed) when it cannot be read.
	TourFile LoadBundledTour(const char* fileStem)
	{
		TourFile file;
		std::string error;
		const std::string path = std::string(PRISMLAB_TOUR_FOLDER) + fileStem + TOUR_FILE_EXTENSION;

		if (!ReadTourFile(Registry(), path.c_str(), file, &error))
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
			if (socket >= node.m_FirstSocket &&
				socket < node.m_FirstSocket + node.m_OutputCount + node.m_InputCount)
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

	GraphSummary Summarize(const IDocument& document)
	{
		GraphSummary summary;
		const ui::GraphView view = document.View();
		std::vector<u8> isLinked(view.m_Sockets.size(), 0);

		for (const ui::LinkRow& link : view.m_Links)
		{
			summary.m_Links.insert
			(
				SocketPath(view, link.m_FromSocket) + " > " + SocketPath(view, link.m_ToSocket)
			);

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
	u32 FirstNodeOfType(const IDocument& document, u32 type)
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
	u32 InputSocket(const IDocument& document, u32 node, const char* name)
	{
		const ui::GraphView view = document.View();
		const ui::NodeRow& row = view.m_Nodes[node];

		for (u32 i = row.m_FirstSocket + row.m_OutputCount;
			 i < row.m_FirstSocket + row.m_OutputCount + row.m_InputCount;
			 ++i)
		{
			if (std::strcmp(view.m_Sockets[i].m_Name, name) == 0)
			{
				return i;
			}
		}

		return ui::INVALID_INDEX;
	}

	TourFile LoadBasicsTour()
	{
		TourFile file;
		std::string error;
		const std::string path =
			std::string(PRISMLAB_TOUR_FOLDER) + "node_editor_basics" + TOUR_FILE_EXTENSION;

		if (!ReadTourFile(Registry(), path.c_str(), file, &error))
		{
			std::fprintf(stderr, "tour: %s\n", error.c_str());
		}

		return file;
	}

	// Value of the input called `name` of view node `node`.
	f32 InputValue(const IDocument& document, u32 node, const char* name)
	{
		const ui::GraphView view = document.View();
		const ui::NodeRow& row = view.m_Nodes[node];

		for (u32 i = row.m_FirstSocket + row.m_OutputCount;
			 i < row.m_FirstSocket + row.m_OutputCount + row.m_InputCount;
			 ++i)
		{
			if (std::strcmp(view.m_Sockets[i].m_Name, name) == 0)
			{
				return view.m_Sockets[i].m_Value;
			}
		}

		return -1.0f;
	}

	u32 TypeIndex(const IDocument& document, const char* name)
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
	std::vector<ui::Vec2> Positions(const IDocument& document)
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
	};

	PathItemFrame DrawPathItemFrame(const char* path)
	{
		PathItemFrame frame;
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(DISPLAY_WIDTH, DISPLAY_HEIGHT));
		ImGui::Begin("Paths", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
		const int vertexCountBefore = ImGui::GetWindowDrawList()->VtxBuffer.Size;
		frame.m_IsChosen = DrawPathMenuItem(path);
		frame.m_AddedVertexCount = ImGui::GetWindowDrawList()->VtxBuffer.Size - vertexCountBefore;
		frame.m_ItemCorner = ImGui::GetItemRectMin();
		ImGui::End();
		ImGui::Render();

		return frame;
	}

	// A document whose node insert fails after it has moved the node, as when a half-done step cannot be taken back.
	class HalfInsertingDocument final : public GraphDocument
	{
	public:
		HalfInsertingDocument()
			: GraphDocument("half insert") {}

		bool InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta) override
		{
			MoveSelection(std::span<const u32>(&insert.m_Node, 1), {}, delta);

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
		std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
		workspace->m_Document = MakeSceneWithBackend("empty", useGraph);
		REQUIRE(workspace->m_Document != nullptr);
		const u32 value = TypeIndex(*workspace->m_Document, "Value");
		REQUIRE(value != ui::INVALID_INDEX);
		const u32 node = workspace->m_Document->AddNode(value, { .x = 0.0f, .y = 0.0f });

		ApplyNodeMove(*workspace, RefusedInsertEvents(node, { .x = 40.0f, .y = 20.0f }));
		const ui::Vec2 expectedPosition = { .x = 40.0f, .y = 20.0f };
		CHECK(workspace->m_Document->View().m_Nodes[node].m_Position == expectedPosition);
		REQUIRE(workspace->m_Log.size() == 1);
		CHECK(workspace->m_Log[0].m_Level == LogLevel::WARN);
	}
}

TEST_CASE("ANodeMovedByARefusedInsertIsNotMovedAgain")
{
	std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	workspace->m_Document = std::make_unique<HalfInsertingDocument>();
	const u32 node = workspace->m_Document->AddNode(0, { .x = 0.0f, .y = 0.0f });

	ApplyNodeMove(*workspace, RefusedInsertEvents(node, { .x = 40.0f, .y = 20.0f }));
	const ui::Vec2 expectedPosition = { .x = 40.0f, .y = 20.0f };
	CHECK(workspace->m_Document->View().m_Nodes[node].m_Position == expectedPosition);
}

TEST_CASE("ADoubleClickOnTheViewportReachesThePreviewInput")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = "material", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const ViewportSlot& slot = workspace->m_Viewport;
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

TEST_CASE("DocumentsKeepTheUndoneBranchAndJumpAcrossIt")
{
	for (bool useGraph : BACKENDS)
	{
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("empty", useGraph);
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
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", useGraph);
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
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", useGraph);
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
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("empty", useGraph);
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
		const u32 targetInput =
			added.m_Nodes[target].m_FirstSocket + added.m_Nodes[target].m_OutputCount;
		const ui::LinkInsert insert =
		{
			.m_Link = 0,
			.m_Node = inserted,
			.m_InputSocket =
				added.m_Nodes[inserted].m_FirstSocket + added.m_Nodes[inserted].m_OutputCount,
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
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("empty", useGraph);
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
		const u32 targetInput =
			added.m_Nodes[target].m_FirstSocket + added.m_Nodes[target].m_OutputCount;
		// The float link can feed Strength, but the shader output cannot feed the float input after it.
		const ui::LinkInsert insert =
		{
			.m_Link = 0,
			.m_Node = inserted,
			.m_InputSocket =
				added.m_Nodes[inserted].m_FirstSocket + added.m_Nodes[inserted].m_OutputCount + 1,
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
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", useGraph);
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
	const TourFile file = LoadBasicsTour();
	REQUIRE(file.m_Steps.size() == BASICS_STEP_COUNT);
	CHECK(file.m_Scene == "material_empty");
	CHECK(file.m_Steps[1].m_Command == TourCommand::ADD_NODE);
	CHECK
	(
		(file.m_Steps[STEP_JUMP].m_Command == TourCommand::JUMP_TO_STEP &&
		 file.m_Steps[STEP_JUMP].m_TourStep == static_cast<i32>(STEP_GLOSSY))
	);

	// A step that names a node no earlier step added is refused with the step in the message.
	TourFile broken = file;
	broken.m_Steps[3].m_ToNode = 9;
	std::string error;
	CHECK(!ReadTourText(Registry(), WriteTourText(Registry(), broken), broken, &error));
	CHECK(error.find("step 3") != std::string::npos);
	// The writer and the reader agree: the text written from the file reads back into the same steps.
	TourFile again;
	REQUIRE(ReadTourText(Registry(), WriteTourText(Registry(), file), again, &error));
	CHECK((again.m_Steps.size() == file.m_Steps.size() && again.m_Steps[5].m_Input == "base_color")
	);
}

TEST_CASE("TourRunsOnAFreshDocumentAndBuildsTheTreeItDescribes")
{
	REQUIRE(IsMaterialSceneAvailable());
	const TourFile file = LoadBasicsTour();
	REQUIRE(!file.m_Steps.empty());
	TourRun run;
	REQUIRE(StartTour(run, file, false) == TourStatus::READY);
	std::unique_ptr<IDocument> document = MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
	REQUIRE(document != nullptr);
	REQUIRE(document->Material() != nullptr);
	BeginTour(run, *document);
	CHECK((run.m_Status == TourStatus::RUNNING && ShownTourStep(run) == nullptr));

	for (u32 step = 0; step <= STEP_GLOSSY; ++step)
	{
		REQUIRE(TourNext(run, *document));
		CHECK(run.m_ShownStep == step);
	}

	CHECK(document->View().m_Nodes.size() == BASICS_NODE_COUNT);
	CHECK(document->View().m_Links.size() == BASICS_LINK_COUNT);
	document->Update();
	CHECK(document->Material()->m_IsOk);
	CHECK(!document->Material()->m_Hlsl.empty());
	const u32 surface = TourNodeViewIndex(run, *document, static_cast<i32>(SURFACE_NODE));
	REQUIRE(surface != NO_TOUR_INDEX);
	CHECK(InputValue(*document, surface, "specular_roughness") == GLOSSY_ROUGHNESS);
	REQUIRE(TourNext(run, *document)); // UNDO
	CHECK(InputValue(*document, surface, "specular_roughness") == DEFAULT_ROUGHNESS);
	REQUIRE(TourNext(run, *document)); // a new branch
	CHECK(InputValue(*document, surface, "specular_roughness") == ROUGH_ROUGHNESS);
	const undo::UndoHistory& history = *document->History();
	const u32 beforeGlossy = undo::FindStepById(history, run.m_StateBefore[STEP_GLOSSY]);
	CHECK(undo::ChildCount(history, beforeGlossy) == 2); // two values made from one state
	REQUIRE(TourNext(run, *document)); // jump to the first branch
	CHECK(InputValue(*document, surface, "specular_roughness") == GLOSSY_ROUGHNESS);
	CHECK(history.m_Current == undo::FindStepById(history, run.m_StateAfter[STEP_GLOSSY]));
	REQUIRE(TourNext(run, *document)); // the last step: text only
	CHECK(run.m_Status == TourStatus::FINISHED);
	CHECK(!TourNext(run, *document));

	// Back walks the same states in reverse; Next then replays them without new steps.
	const u32 stepCount = undo::StepCount(history);
	REQUIRE(TourBack(run, *document)); // before "Your turn": still the jumped-to state
	REQUIRE(TourBack(run, *document)); // before the jump: specular_roughness 0.8
	CHECK(InputValue(*document, surface, "specular_roughness") == ROUGH_ROUGHNESS);

	while (TourBack(run, *document))
	{
	}

	CHECK((ShownTourStep(run) == nullptr && document->View().m_Nodes.empty()));

	for (u32 step = 0; step < BASICS_STEP_COUNT; ++step)
	{
		REQUIRE(TourNext(run, *document));
	}

	CHECK(undo::StepCount(history) == stepCount);
	const u32 replayedSurface = TourNodeViewIndex(run, *document, static_cast<i32>(SURFACE_NODE));
	REQUIRE(replayedSurface != NO_TOUR_INDEX);
	CHECK(InputValue(*document, replayedSurface, "specular_roughness") == GLOSSY_ROUGHNESS);
	CHECK(run.m_Error.empty());
	MARK_UNUSED(STEP_UNDO);
	MARK_UNUSED(STEP_BRANCH);
}

TEST_CASE("TourAsksBeforeReplacingUnsavedWork")
{
	const TourFile file = LoadBasicsTour();
	std::unique_ptr<IDocument> document = MakeSceneWithBackend("material", true);
	REQUIRE(document != nullptr);
	TourRun run;
	CHECK(StartTour(run, file, document->IsModified()) == TourStatus::READY); // nothing to lose
	const u32 node = 0;
	document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });
	REQUIRE(document->IsModified());
	CHECK(StartTour(run, file, document->IsModified()) == TourStatus::NEEDS_SAVE_DECISION);
	// cancel: no tour, the document untouched
	CHECK(AnswerSaveDecision(run, false) == TourStatus::IDLE);

	CHECK(document->IsModified());
	CHECK(StartTour(run, file, document->IsModified()) == TourStatus::NEEDS_SAVE_DECISION);
	document->MarkSaved(); // what a successful save does
	CHECK(AnswerSaveDecision(run, true) == TourStatus::READY);
	CHECK(!document->IsModified());
}

TEST_CASE("ATourWaitingForASaveStartsOnlyOnThatSave")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	workspace->m_Engine.m_Registry = &Registry();
	REQUIRE(LoadScene(*workspace, "showcase"));
	const std::string path =
		std::string(PRISMLAB_TOUR_FOLDER) + "node_editor_basics" + TOUR_FILE_EXTENSION;
	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	workspace->m_Document->MarkSaved();
	workspace->m_Document->EndCoalescing();
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 10.0f });

	REQUIRE(workspace->m_Document->IsModified());

	// The save dialog is cancelled, then Undo goes back to the state saved earlier: the document must stay.
	REQUIRE(StartTourFromPath(*workspace, path.c_str()));
	SaveBeforeTour(*workspace);
	CHECK(workspace->m_FileRequest == FileRequest::SAVE_DOCUMENT);
	FinishTourAfterSave(*workspace);
	CHECK(workspace->m_IsTourWaitingForSave);
	REQUIRE(workspace->m_Document->Undo());
	REQUIRE(!workspace->m_Document->IsModified());
	FinishTourAfterSave(*workspace);
	CHECK(workspace->m_Tour.m_Status == TourStatus::IDLE);
	CHECK(!workspace->m_IsTourStartPending);
	CHECK(!workspace->m_IsTourWaitingForSave);
	CHECK(workspace->m_Document->CanRedo());

	// A save of the state the document is in starts the tour.
	REQUIRE(workspace->m_Document->Redo());
	REQUIRE(StartTourFromPath(*workspace, path.c_str()));
	SaveBeforeTour(*workspace);
	FinishTourAfterSave(*workspace);
	workspace->m_Document->MarkSaved(); // what a successful save does
	FinishTourAfterSave(*workspace);
	CHECK(workspace->m_Tour.m_Status == TourStatus::READY);
	CHECK(workspace->m_IsTourStartPending);
	CHECK(!workspace->m_IsTourWaitingForSave);
}

TEST_CASE("CancellingASecondTourKeepsTheFirst")
{
	const TourFile file = LoadBasicsTour();
	REQUIRE(!file.m_Steps.empty());
	TourFile second = file;
	second.m_Name = "second";
	TourRun run;
	REQUIRE(StartTour(run, file, false) == TourStatus::READY);
	std::unique_ptr<IDocument> document = MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
	REQUIRE(document != nullptr);
	BeginTour(run, *document);
	REQUIRE(TourNext(run, *document));
	REQUIRE(TourNext(run, *document));

	REQUIRE(StartTour(run, second, true) == TourStatus::NEEDS_SAVE_DECISION);
	// asked for again before an answer
	REQUIRE(StartTour(run, second, true) == TourStatus::NEEDS_SAVE_DECISION);

	CHECK(AnswerSaveDecision(run, false) == TourStatus::RUNNING);
	CHECK(run.m_File.m_Name == file.m_Name);
	CHECK(run.m_ShownStep == 1);
	CHECK(TourNext(run, *document));

	REQUIRE(StartTour(run, second, true) == TourStatus::NEEDS_SAVE_DECISION);
	CHECK(AnswerSaveDecision(run, true) == TourStatus::READY);
	CHECK(run.m_File.m_Name == second.m_Name);
	CHECK(run.m_ShownStep == NO_TOUR_INDEX);
}

TEST_CASE("ReplacingTheDocumentStopsABegunTour")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	LoadScene(*workspace, "empty");
	constexpr TourStatus BEGUN[] =
	{ TourStatus::RUNNING,
									 TourStatus::FINISHED,
									 TourStatus::NEEDS_SAVE_DECISION };

	for (const TourStatus status : BEGUN)
	{
		workspace->m_Tour.m_Status = status;
		workspace->m_IsTourWaitingForSave = true;
		LoadScene(*workspace, "showcase");
		CHECK(workspace->m_Tour.m_Status == TourStatus::IDLE);
		CHECK(!workspace->m_IsTourWaitingForSave);
	}

	// not begun: the load is the tour's own fresh document
	workspace->m_Tour.m_Status = TourStatus::READY;
	LoadScene(*workspace, "empty");
	CHECK(workspace->m_Tour.m_Status == TourStatus::READY);
}

// Close ends the run, which frees its steps, in the middle of the frame that still has the highlight to draw.
TEST_CASE("TheFrameThatClosesATourOnItsLastStepDrawsNoHighlight")
{
	const HeadlessUI headless;
	REQUIRE(IsMaterialSceneAvailable());
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = "empty", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

	const std::string path =
		std::string(PRISMLAB_TOUR_FOLDER) + "node_editor_basics" + TOUR_FILE_EXTENSION;
	REQUIRE(StartTourFromPath(*workspace, path.c_str()));
	DrawEditorFrame(*workspace); // begins the tour on its fresh document
	REQUIRE(workspace->m_Tour.m_Status == TourStatus::RUNNING);
	CHECK(workspace->m_Document->Material() != nullptr);

	while (workspace->m_Tour.m_Status == TourStatus::RUNNING)
	{
		REQUIRE(TourNext(workspace->m_Tour, *workspace->m_Document));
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
	CHECK(workspace->m_Tour.m_Status == TourStatus::IDLE);
	CHECK(ImGui::GetForegroundDrawList(ImGui::GetMainViewport())->VtxBuffer.Size == 0);
}

TEST_CASE("TheTitleBarCloseDropsATourThatWaitsForASave")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace(*workspace, { .m_Scene = "material" }, { .m_Registry = &Registry() });
	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	const std::string path =
		std::string(PRISMLAB_TOUR_FOLDER) + "node_editor_basics" + TOUR_FILE_EXTENSION;
	REQUIRE(StartTourFromPath(*workspace, path.c_str()));
	SaveBeforeTour(*workspace);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	ImGuiWindow* tourWindow = ImGui::FindWindowByName("Tour");
	REQUIRE(tourWindow != nullptr);
	ImGui::ActivateItemByID(tourWindow->GetID("#CLOSE"));
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_Tour.m_Status == TourStatus::IDLE);
	CHECK(!workspace->m_IsTourWaitingForSave);
	CHECK(workspace->m_Document->IsModified());
}

TEST_CASE("TheMenuHighlightOutlinesTheMenuBar")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = "empty", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

	TourFile file;
	file.m_Scene = "empty";
	file.m_Steps.resize(1);
	file.m_Steps[0].m_Highlight = "menu";
	StartTour(workspace->m_Tour, file, false);
	workspace->m_IsTourStartPending = true;
	DrawEditorFrame(*workspace); // begins the tour on its fresh document
	REQUIRE(TourNext(workspace->m_Tour, *workspace->m_Document));

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	CHECK(ImGui::GetForegroundDrawList(ImGui::GetMainViewport())->VtxBuffer.Size > 0);
}

TEST_CASE("EditsMadeWhileTypingAreOneUndoStep")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = "material", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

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
		DrawWorkspace(*workspace, FRAMES_PER_SECOND);
		ImGui::Render();
	};

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		drawTypingFrame();
	}

	REQUIRE(ImGui::GetIO().WantTextInput);

	IDocument& document = *workspace->m_Document;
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
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = "empty", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	IDocument& document = *workspace->m_Document;
	const u32 node = document.AddNode(TypeIndex(document, "Mapping"), { .x = 0.0f, .y = 0.0f });
	REQUIRE(node != ui::INVALID_INDEX);
	const ui::NodeRow row = document.View().m_Nodes[node];
	const u32 vectorInput = row.m_FirstSocket + row.m_OutputCount + row.m_InputCount - 1;
	REQUIRE(document.View().m_Sockets[vectorInput].m_Type == ui::SocketType::VECTOR);
	document.SetSocketComponent(vectorInput, 0, 2.0f);
	workspace->m_Canvas.m_IsNodeSelected = { 1 };
	WidgetProbe probe;
	workspace->m_Probe = &probe;

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	// "Reset all inputs" is one row high.
	f32 rowHeight = 0.0f;
	f32 vectorButtonHeight = 0.0f;

	for (const ResetButtonRect& button : probe.m_ResetButtonRects)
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
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	// Nothing unsaved: every request runs at once.
	CHECK(RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(workspace->m_IsQuitRequested);
	workspace->m_IsQuitRequested = false;

	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	const IDocument* const edited = workspace->m_Document.get();
	const u32 editedRevision = edited->Revision();
	// Unsaved changes: the request waits and nothing else changes, also after Cancel.
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(!RequestDiscard(*workspace, DiscardAction::OPEN_DOCUMENT, ""));
	CHECK(!RequestDiscard(*workspace, DiscardAction::IMPORT_MATERIALX, ""));
	CHECK(!RequestDiscard(*workspace, DiscardAction::NEW_SCENE, "empty"));
	CHECK(workspace->m_PendingDiscard == DiscardAction::NEW_SCENE);
	AnswerDiscardQuestion(*workspace, DiscardAnswer::CANCEL);
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
	CHECK(!workspace->m_IsQuitRequested);
	CHECK(workspace->m_PendingScene.empty());
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	CHECK(workspace->m_Document.get() == edited);
	CHECK((edited->Revision() == editedRevision && edited->IsModified()));
	// A showcase scene cannot be saved: Save does nothing and the question stays.
	CHECK(!RequestDiscard(*workspace, DiscardAction::NEW_SCENE, "empty"));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::SAVE);
	CHECK
	(
		(workspace->m_PendingDiscard == DiscardAction::NEW_SCENE &&
		 !workspace->m_IsDiscardWaitingForSave)
	);

	AnswerDiscardQuestion(*workspace, DiscardAnswer::DISCARD);
	CHECK(workspace->m_PendingScene == "empty");
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
	// The allowed request holds for the state it was allowed for, not for a later edit made while a dialog is open.
	CHECK(IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 10.0f });

	CHECK(!IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	CHECK(workspace->m_PendingDiscard == DiscardAction::OPEN_DOCUMENT);
	// A saved document needs no answer any more.
	workspace->m_IsDiscardWaitingForSave = true;
	FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_PendingDiscard == DiscardAction::OPEN_DOCUMENT); // still unsaved
	workspace->m_Document->MarkSaved();
	FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
	CHECK(workspace->m_FileRequest == FileRequest::OPEN_DOCUMENT);
}

TEST_CASE("ControlNAsksBeforeItReplacesAModifiedDocument")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace(*workspace, { .m_Scene = "showcase" }, { .m_Registry = &Registry() });

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_N, true);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_PendingDiscard == DiscardAction::NEW_SCENE);
	CHECK(workspace->m_PendingDiscardTarget == NEW_DOCUMENT_SCENE);
	io.AddKeyEvent(ImGuiKey_N, false);
	io.AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
}

TEST_CASE("ControlShiftSAsksForAFileNameAlsoWhenSaveHasOne")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = NEW_DOCUMENT_SCENE },
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(CanSaveDocument(*workspace));
	workspace->m_DocumentPath = "save_as_tests.prismdoc"; // Save would write here without asking
	ImGuiIO& io = ImGui::GetIO();
	io.AddKeyEvent(ImGuiMod_Ctrl, true);
	io.AddKeyEvent(ImGuiMod_Shift, true);
	DrawEditorFrame(*workspace);
	io.AddKeyEvent(ImGuiKey_S, true);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_FileRequest == FileRequest::SAVE_DOCUMENT);
	io.AddKeyEvent(ImGuiKey_S, false);
	io.AddKeyEvent(ImGuiMod_Shift, false);
	io.AddKeyEvent(ImGuiMod_Ctrl, false);
	DrawEditorFrame(*workspace);
}

TEST_CASE("F1OpensTheKeyboardShortcutsWindow")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = "material", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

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
	const std::vector<ShortcutRow> listed = KeyboardShortcutRows();
	u32 shortcutCount = 0;

	for (const ShortcutRow& command : CommandShortcutRows())
	{
		if (command.m_Keys.empty())
		{
			continue;
		}

		++shortcutCount;
		const auto isSameRow = [&command](const ShortcutRow& row)
		{
			return row.m_Area == command.m_Area && row.m_Keys == command.m_Keys &&
				row.m_Action == command.m_Action;
		};

		INFO(std::string(command.m_Action));
		CHECK(std::ranges::any_of(listed, isSameRow));
	}

	CHECK(shortcutCount > 0);
	// the rows of one area stand together
	CHECK(std::ranges::is_sorted(listed, {}, &ShortcutRow::m_Area));
}

TEST_CASE("QuitAsksAboutUnsavedOutlinerEdits")
{
	constexpr const char* SCENE_PATH = "quit_tests_scene.json";
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	OutlinerPanel& outliner = workspace->m_OutlinerPanel;
	outliner.m_Registry = &Registry();
	std::snprintf(outliner.m_ScenePath, sizeof(outliner.m_ScenePath), "%s", SCENE_PATH);
	OutlinerAddNode(outliner, {}, "unsaved");
	REQUIRE(!workspace->m_Document->IsModified());
	// A new document leaves the Outliner scene alone: nothing to ask.
	CHECK(RequestDiscard(*workspace, DiscardAction::NEW_SCENE, "empty"));
	// A quit loses it: the question comes, and Cancel keeps everything.
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(!workspace->m_IsQuitRequested);
	AnswerDiscardQuestion(*workspace, DiscardAnswer::CANCEL);
	CHECK(outliner.m_HasUnsavedEdits);
	// Save writes the scene without a file dialog, and then the quit runs.
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::SAVE);
	CHECK(!outliner.m_HasUnsavedEdits);
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	FinishDiscardAfterSave(*workspace);
	CHECK(workspace->m_IsQuitRequested);
	workspace->m_IsQuitRequested = false;
	// With an unsaved document that cannot be saved too, Save writes the scene and the question stays.
	OutlinerAddNode(outliner, {}, "again");
	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::SAVE);
	FinishDiscardAfterSave(*workspace);
	CHECK(!outliner.m_HasUnsavedEdits);
	CHECK(workspace->m_PendingDiscard == DiscardAction::QUIT);
	CHECK(!workspace->m_IsQuitRequested);
	std::remove(SCENE_PATH);
}

TEST_CASE("ALateSaveDialogAnswerDoesNotWriteAnotherDocument")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "empty"));
	const u32 serial = workspace->m_DocumentSerial;
	CHECK(IsSaveStillAllowed(*workspace, serial));
	// A request made while a dialog is open waits for it.
	workspace->m_FileRequest = FileRequest::OPEN_DOCUMENT;
	CHECK(TakeFileRequest(*workspace, true) == FileRequest::NONE);
	CHECK(workspace->m_FileRequest == FileRequest::OPEN_DOCUMENT);
	CHECK(TakeFileRequest(*workspace, false) == FileRequest::OPEN_DOCUMENT);
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	// Another document: a waiting save is dropped, and the open dialog's answer writes nothing.
	workspace->m_FileRequest = FileRequest::SAVE_DOCUMENT;
	REQUIRE(LoadScene(*workspace, "showcase"));
	CHECK(workspace->m_FileRequest == FileRequest::NONE);
	CHECK(!IsSaveStillAllowed(*workspace, serial));
}

TEST_CASE("AQuitQuestionSurvivesANewDocumentThatWasAllowedBefore")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace(*workspace, { .m_Scene = "showcase" }, { .m_Registry = &Registry() });
	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	// Open was allowed, and the window is closed while its file dialog is up.
	CHECK(!RequestDiscard(*workspace, DiscardAction::OPEN_DOCUMENT, ""));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::DISCARD);
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(!IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	CHECK(workspace->m_PendingDiscard == DiscardAction::QUIT);
	// A new scene was allowed, and the window is closed before the frame that would load it.
	AnswerDiscardQuestion(*workspace, DiscardAnswer::CANCEL);
	CHECK(!RequestDiscard(*workspace, DiscardAction::NEW_SCENE, "empty"));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::DISCARD);
	CHECK(!RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	const u32 serial = workspace->m_DocumentSerial;
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_DocumentSerial == serial);
	CHECK(workspace->m_PendingDiscard == DiscardAction::QUIT);
	AnswerDiscardQuestion(*workspace, DiscardAnswer::CANCEL);
	DrawEditorFrame(*workspace);
	CHECK(workspace->m_DocumentSerial == serial + 1);
}

TEST_CASE("AnAllowedReplacementDoesNotCoverAnotherDocument")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	CHECK(!RequestDiscard(*workspace, DiscardAction::OPEN_DOCUMENT, ""));
	AnswerDiscardQuestion(*workspace, DiscardAnswer::DISCARD);
	CHECK(IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	// While the dialog is open another document arrives, and the same edit brings it to the allowed revision.
	REQUIRE(LoadScene(*workspace, "showcase"));
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	REQUIRE(workspace->m_Document->IsModified());
	REQUIRE(workspace->m_Document->Revision() == workspace->m_DiscardAllowedRevision);
	CHECK(!IsReplacementStillAllowed(*workspace, DiscardAction::OPEN_DOCUMENT));
	CHECK(workspace->m_PendingDiscard == DiscardAction::OPEN_DOCUMENT);
}

TEST_CASE("ScriptedRunsNeverAskBeforeDiscarding")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	workspace->m_Options.m_IsScripted = true;
	REQUIRE(LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	REQUIRE(workspace->m_Document->IsModified());
	CHECK(RequestDiscard(*workspace, DiscardAction::QUIT, ""));
	CHECK(workspace->m_IsQuitRequested);
	CHECK(workspace->m_PendingDiscard == DiscardAction::NONE);
}

TEST_CASE("DeleteIsAvailableForSelectedFramesAlone")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	const ui::GraphView view = workspace->m_Document->View();
	REQUIRE((!view.m_Nodes.empty() && !view.m_Frames.empty()));
	workspace->m_Canvas.m_IsNodeSelected.Assign(static_cast<u32>(view.m_Nodes.size()), false);
	workspace->m_Canvas.m_IsFrameSelected.Assign(static_cast<u32>(view.m_Frames.size()), false);
	CHECK(!CanDeleteSelection(*workspace));
	workspace->m_Canvas.m_IsFrameSelected.Set(0);
	CHECK(CanDeleteSelection(*workspace));
	workspace->m_Canvas.m_IsFrameSelected.Clear(0);
	workspace->m_Canvas.m_IsNodeSelected.Set(0);
	CHECK(CanDeleteSelection(*workspace));
}

TEST_CASE("DeleteIsAvailableForASelectedLinkAlone")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	const ui::GraphView view = workspace->m_Document->View();
	REQUIRE(!view.m_Links.empty());
	workspace->m_Canvas.m_IsNodeSelected.Assign(static_cast<u32>(view.m_Nodes.size()), false);
	workspace->m_Canvas.m_IsFrameSelected.Assign(static_cast<u32>(view.m_Frames.size()), false);

	ui::SelectLink(workspace->m_Canvas, view, 0);
	CHECK(CanDeleteSelection(*workspace));
}

TEST_CASE("TheContextMenuGoesStaleWhenTheDocumentChanges")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "showcase"));
	const u32 node = 0;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 10.0f, .y = 0.0f });

	// what opening the menu stores
	workspace->m_ContextMenuRevision = workspace->m_Document->Revision();

	CHECK(IsContextMenuCurrent(*workspace));
	REQUIRE(workspace->m_Document->Undo());
	CHECK(!IsContextMenuCurrent(*workspace));
}

TEST_CASE("StartupOptionsThatNameNothingFailTheRun")
{
	const HeadlessUI headless;
	const auto startupFailure = [](const WorkspaceOptions& options)
	{
		const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
		InitializeWorkspace(*workspace, options, { .m_Registry = &Registry() });

		return workspace->m_StartupFailure;
	};

	CHECK(!startupFailure({ .m_OpenPanel = "stressx" }).empty()); // only whole names count
	CHECK(!startupFailure({ .m_OpenPanel = "model-viewer-" }).empty());
	CHECK(!startupFailure({ .m_OpenPanel = "schedule-nothing" }).empty());

	// A run of three frames, the shortest headless one, applies what was asked for.
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_OpenPanel = "search", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < 3; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	CHECK(workspace->m_IsStartupApplied);
	CHECK(std::strcmp(workspace->m_SearchQuery, "tex") == 0);
}

// --import FILE.mtlx imports the file on the first frame (a recording shows the example live); a file that does not import
// fails the run instead of showing another document.
TEST_CASE("TheStartupImportOpensAMaterialXExample")
{
	const HeadlessUI headless;
	REQUIRE(IsMaterialSceneAvailable());
	const std::string example =
		std::string(PRISMLAB_TOUR_FOLDER) + "../../../Examples/01_brushed_copper.mtlx";
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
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

	const std::unique_ptr<Workspace> missing = std::make_unique<Workspace>();
	InitializeWorkspace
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

TEST_CASE("UnknownStartupSceneFallsBackToMaterial")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace(*workspace, { .m_Scene = "no-such-scene" }, { .m_Registry = &Registry() });
	REQUIRE(workspace->m_Document != nullptr);
	const std::unique_ptr<Workspace> expected = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*expected, "material"));
	CHECK
	(
		workspace->m_Document->View().m_Nodes.size() == expected->m_Document->View().m_Nodes.size()
	);

	CHECK
	(
		workspace->m_Document->View().m_Links.size() == expected->m_Document->View().m_Links.size()
	);
}

TEST_CASE("LoadingAnUnknownSceneKeepsTheDocument")
{
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	REQUIRE(LoadScene(*workspace, "empty"));
	const IDocument* const before = workspace->m_Document.get();
	CHECK(!LoadScene(*workspace, "no-such-scene"));
	CHECK(workspace->m_Document.get() == before);
}

TEST_CASE("ATourStepFindsNoNodeThatWasUndone")
{
	TourFile file;
	file.m_Steps.resize(4);
	file.m_Steps[0].m_Command = TourCommand::ADD_NODE;
	file.m_Steps[0].m_NodeType = "Value";
	file.m_Steps[1].m_Command = TourCommand::UNDO;
	file.m_Steps[2].m_Command = TourCommand::ADD_NODE;
	file.m_Steps[2].m_NodeType = "Value";
	file.m_Steps[2].m_Position[0] = 300.0f;
	file.m_Steps[3].m_Command = TourCommand::MOVE_NODE;
	file.m_Steps[3].m_Node = 0; // the undone one
	file.m_Steps[3].m_Position[1] = 80.0f;

	for (bool useGraph : BACKENDS)
	{
		TourRun run;
		StartTour(run, file, false);
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		BeginTour(run, *document);
		REQUIRE(TourNext(run, *document));
		CHECK(TourNodeViewIndex(run, *document, 0) == 0);
		REQUIRE(TourNext(run, *document));
		CHECK(TourNodeViewIndex(run, *document, 0) == NO_TOUR_INDEX);
		REQUIRE(TourNext(run, *document));
		// the new node took its view index, not its place
		CHECK(TourNodeViewIndex(run, *document, 0) == NO_TOUR_INDEX);

		CHECK(TourNodeViewIndex(run, *document, 1) == 0);
		const std::vector<ui::Vec2> before = Positions(*document);
		CHECK(!TourNext(run, *document));
		CHECK(!run.m_Error.empty());
		CHECK(SamePositions(Positions(*document), before));
	}
}

TEST_CASE("EditsBetweenTourStepsStayAsABranch")
{
	const TourFile file = LoadBasicsTour();
	TourRun run;
	StartTour(run, file, false);
	std::unique_ptr<IDocument> document = MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
	REQUIRE(document != nullptr);
	BeginTour(run, *document);
	REQUIRE(TourNext(run, *document));
	REQUIRE(TourNext(run, *document)); // one node added
	CHECK(!IsTourOffPath(run, *document));
	const u32 node = TourNodeViewIndex(run, *document, 0);
	// the user plays with the graph
	document->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 0.0f, .y = 120.0f });

	const u32 userState = document->History()->m_Current;
	CHECK(IsTourOffPath(run, *document));
	REQUIRE(ReturnToTour(run, *document));
	CHECK(!IsTourOffPath(run, *document));
	CHECK
	(
		(document->History()->m_Current != userState &&
		 userState < undo::StepCount(*document->History()))
	); // kept

	REQUIRE(TourNext(run, *document));
	CHECK(document->View().m_Nodes.size() == 2);
}

TEST_CASE("ControlPOpensAndEscapeClosesTheCommandPalette")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = "material", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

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

TEST_CASE("ControlYRedoesAGraphEdit")
{
	const HeadlessUI headless;
	const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
	InitializeWorkspace
	(
		*workspace,
		{ .m_Scene = "material", .m_IsScripted = true },
		{ .m_Registry = &Registry() }
	);

	for (u32 frame = 0; frame < SETTLE_FRAMES; ++frame)
	{
		DrawEditorFrame(*workspace);
	}

	REQUIRE(!workspace->m_Document->View().m_Nodes.empty());
	const u32 node = 0;
	const ui::Vec2 original = workspace->m_Document->View().m_Nodes[node].m_Position;
	workspace->m_Document
		->MoveSelection(std::span<const u32>(&node, 1), {}, { .x = 40.0f, .y = 0.0f });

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

TEST_CASE("EveryBundledTourPlaysToItsEndAndBackInTheEditor")
{
	const HeadlessUI headless;
	REQUIRE(IsMaterialSceneAvailable());

	for (const BundledTour& bundled : BUNDLED_TOURS)
	{
		const std::string tourName = bundled.m_FileStem;
		CAPTURE(tourName);
		const TourFile file = LoadBundledTour(bundled.m_FileStem);
		REQUIRE(!file.m_Steps.empty());
		const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
		InitializeWorkspace
		(
			*workspace,
			{ .m_Scene = "empty", .m_IsScripted = true },
			{ .m_Registry = &Registry() }
		);

		const std::string path =
			std::string(PRISMLAB_TOUR_FOLDER) + bundled.m_FileStem + TOUR_FILE_EXTENSION;
		REQUIRE(StartTourFromPath(*workspace, path.c_str()));
		DrawEditorFrame(*workspace); // begins the tour on a fresh document of its scene
		TourRun& run = workspace->m_Tour;
		REQUIRE(run.m_Status == TourStatus::RUNNING);
		u32 shownSteps = 0;

		while (run.m_Status == TourStatus::RUNNING)
		{
			REQUIRE_MESSAGE(TourNext(run, *workspace->m_Document), run.m_Error);
			DrawEditorFrame(*workspace); // the step's panel setup and highlight
			++shownSteps;
			const TourStep& step = *ShownTourStep(run);

			if (step.m_OpenPanel == "stress-3d" || step.m_OpenPanel == "stress-viewport")
			{
				CHECK
				(
					workspace->m_StressPanel.m_DisplayMode ==
					(step.m_OpenPanel == "stress-3d" ? 1 : 0)
				);

				CHECK
				(
					workspace->m_StressPanel.m_ShowsInViewport ==
					(step.m_OpenPanel == "stress-viewport")
				);
			}

			if (step.m_OpenPanel == "model-viewer-graph")
			{
				CHECK(workspace->m_ModelViewerPanel.m_Request.m_UsesGraphMaterial);
			}

			const TourPanelTarget* panel = FindTourPanelTarget(step.m_Highlight);

			if (panel != nullptr && panel->m_IsFocused)
			{
				// brought to the front: the window the keyboard goes to
				const ImGuiWindow* focused = GImGui->NavWindow;
				CHECK((focused != nullptr && std::strcmp(focused->Name, panel->m_WindowName) == 0));
			}
		}

		CHECK(run.m_Status == TourStatus::FINISHED);
		CHECK(shownSteps == file.m_Steps.size());
		CHECK(run.m_Error.empty());

		while (TourBack(run, *workspace->m_Document))
		{
			DrawEditorFrame(*workspace);
		}

		CHECK(ShownTourStep(run) == nullptr);
		CHECK(run.m_Error.empty());

		// A half-built graph may not compile between steps; the tour itself reports nothing wrong.
		for (const LogLine& line : workspace->m_Log)
		{
			const bool isTourError =
				line.m_Level == LogLevel::ERR && line.m_Text.rfind("Tour", 0) == 0;
			CHECK_MESSAGE(!isTourError, line.m_Text);
		}
	}
}

// The showcase tour visits every editor panel and uses every graph command, typed values of two types and a branch.
TEST_CASE("TheShowcaseTourVisitsEveryPanelAndEveryGraphCommand")
{
	const TourFile file = LoadBundledTour("complete_feature_showcase");
	REQUIRE(!file.m_Steps.empty());

	for (const TourPanelTarget& panel : TOUR_PANEL_TARGETS)
	{
		const std::string name = panel.m_Name;
		CAPTURE(name);
		const bool isHighlighted = std::any_of
		(
			file.m_Steps.begin(),
			file.m_Steps.end(),
			[&name](const TourStep& step) { return step.m_Highlight == name; }
		);

		CHECK(isHighlighted);
	}

	const auto hasCommand = [&file](TourCommand command)
	{
		return std::any_of
		(
			file.m_Steps.begin(),
			file.m_Steps.end(),
			[command](const TourStep& step) { return step.m_Command == command; }
		);
	};

	constexpr TourCommand GRAPH_COMMANDS[] =
	{
		TourCommand::ADD_NODE,
		TourCommand::CONNECT,
		TourCommand::SET_VALUE,
		TourCommand::MOVE_NODE,
		TourCommand::SET_ACTIVE,
		TourCommand::UNDO,
		TourCommand::REDO,
		TourCommand::JUMP_TO_STEP,
	};

	for (const TourCommand command : GRAPH_COMMANDS)
	{
		CAPTURE(static_cast<u32>(command));
		CHECK(hasCommand(command));
	}

	const auto hasValueType = [&file](TourValueType type)
	{
		return std::any_of
		(
			file.m_Steps.begin(),
			file.m_Steps.end(),
			[type](const TourStep& step)
			{
				return step.m_Command == TourCommand::SET_VALUE && step.m_ValueType == type;
			}
		);
	};

	CHECK(hasValueType(TourValueType::FLOAT));
	CHECK(hasValueType(TourValueType::COLOR3));

	for (const char* setup : TOUR_PANEL_SETUPS)
	{
		const std::string name = setup;
		CAPTURE(name);
		const bool isOpened = std::any_of
		(
			file.m_Steps.begin(),
			file.m_Steps.end(),
			[&name](const TourStep& step) { return step.m_OpenPanel == name; }
		);

		CHECK(isOpened);
	}

	const bool isInTheMenu = std::any_of
	(
		std::begin(BUNDLED_TOURS),
		std::end(BUNDLED_TOURS),
		[](const BundledTour& bundled)
		{
			return std::string_view(bundled.m_FileStem) == "complete_feature_showcase" &&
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
		{ .m_FileStem = "brushed_copper_pbr", .m_Example = "01_brushed_copper.mtlx" },
		{ .m_FileStem = "clearcoat_carpaint_pbr", .m_Example = "02_clearcoat_carpaint.mtlx" },
		{ .m_FileStem = "emissive_energy_core_pbr", .m_Example = "03_emissive_energy_core.mtlx" },
		{ .m_FileStem = "matte_ceramic_pbr", .m_Example = "04_matte_ceramic.mtlx" },
		{ .m_FileStem = "procedural_anodized_metal_pbr",
		  .m_Example = "05_procedural_anodized_metal.mtlx" },
	};

	// Names of the pairs of node cards of `document` that overlap, as "title / title".
	std::vector<std::string> OverlappingCards(const IDocument& document)
	{
		const ui::GraphView view = document.View();
		const std::vector<u8> isLinked = ui::FindLinkedSockets(view);
		std::vector<std::string> overlaps;

		const auto cardRect = [&](const ui::NodeRow& node)
		{
			const f32 width = node.m_Width > 0.0f ? node.m_Width : ui::NODE_WIDTH;
			const f32 height = ui::NodeCardHeight(view, node, isLinked);

			return std::array<f32, 4>{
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
					overlaps.push_back
					(
						std::string(view.m_Nodes[i].m_Title) + " / " + view.m_Nodes[j].m_Title
					);
				}
			}
		}

		return overlaps;
	}
} // namespace

// Each example tour builds the graph File > Import MaterialX makes of its example, compiles it with no errors and
// places no card over another.
TEST_CASE("EveryExampleTourBuildsItsExample")
{
	const HeadlessUI headless;
	REQUIRE(IsMaterialSceneAvailable());

	for (const ExampleTour& tour : EXAMPLE_TOURS)
	{
		const std::string tourName = tour.m_FileStem;
		CAPTURE(tourName);
		const TourFile file = LoadBundledTour(tour.m_FileStem);
		REQUIRE(!file.m_Steps.empty());
		TourRun run;
		REQUIRE(StartTour(run, file, false) == TourStatus::READY);
		std::unique_ptr<IDocument> built = MakeSceneWithBackend(run.m_File.m_Scene.c_str(), true);
		REQUIRE(built != nullptr);
		BeginTour(run, *built);

		while (run.m_Status == TourStatus::RUNNING)
		{
			REQUIRE_MESSAGE(TourNext(run, *built), run.m_Error);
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
		const std::unique_ptr<Workspace> workspace = std::make_unique<Workspace>();
		InitializeWorkspace
		(
			*workspace,
			{ .m_Scene = "empty", .m_IsScripted = true },
			{ .m_Registry = &Registry() }
		);

		const std::string example =
			std::string(PRISMLAB_TOUR_FOLDER) + "../../../Examples/" + tour.m_Example;
		REQUIRE(ImportMaterialXFile(*workspace, example.c_str()));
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

		if (tourName == "brushed_copper_pbr")
		{
			// The typed colour step is one undo step and lands exactly.
			CHECK(actual.m_Inputs.at("Rgb.color") == "color 0.9200 0.5000 0.3000");
		}
	}
}

TEST_CASE("TourSetValueWritesTypedValuesAndRefusesOtherTypes")
{
	for (const bool useGraph : BACKENDS)
	{
		CAPTURE(useGraph);
		std::unique_ptr<IDocument> document = MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		TourFile file;
		file.m_Scene = "empty";
		const char* const types[] = { "Integer", "Boolean Math", "Mapping", "RGB", "Value" };

		for (u32 i = 0; i < std::size(types); ++i)
		{
			TourStep add;
			add.m_Command = TourCommand::ADD_NODE;
			add.m_NodeType = types[i];
			add.m_Position[0] = 300.0f * static_cast<f32>(i);
			file.m_Steps.push_back(add);
		}

		auto setValue =
			[&file](i32 node, const char* input, TourValueType type, f32 value, f32 x, f32 y, f32 z)
		{
			TourStep step;
			step.m_Command = TourCommand::SET_VALUE;
			step.m_Node = node;
			step.m_Input = input;
			step.m_ValueType = type;
			step.m_Value = value;
			step.m_Vector[0] = x;
			step.m_Vector[1] = y;
			step.m_Vector[2] = z;
			file.m_Steps.push_back(step);
		};

		setValue(0, "Integer", TourValueType::INT, 7.0f, 0.0f, 0.0f, 0.0f);
		setValue(1, "B", TourValueType::BOOL, 1.0f, 0.0f, 0.0f, 0.0f);
		setValue(2, "Location", TourValueType::VECTOR3, 0.0f, 1.0f, -2.0f, 0.5f);
		setValue(3, "Color", TourValueType::COLOR3, 0.0f, 0.92f, 0.5f, 0.3f);
		setValue(4, "Value", TourValueType::FLOAT, 0.25f, 0.0f, 0.0f, 0.0f);
		const u32 typedSteps = static_cast<u32>(file.m_Steps.size());
		// wrong types: a colour into a number, a 2-vector into a 3-vector, a float into a colour
		setValue(4, "Value", TourValueType::COLOR3, 0.0f, 1.0f, 1.0f, 1.0f);
		setValue(2, "Location", TourValueType::VECTOR2, 0.0f, 1.0f, 1.0f, 0.0f);
		setValue(3, "Color", TourValueType::FLOAT, 0.5f, 0.0f, 0.0f, 0.0f);
		std::string error;
		REQUIRE_MESSAGE
		(
			ReadTourText(Registry(), WriteTourText(Registry(), file), file, &error),
			error
		);

		TourRun run;
		REQUIRE(StartTour(run, file, false) == TourStatus::READY);
		BeginTour(run, *document);

		for (u32 step = 0; step < typedSteps; ++step)
		{
			REQUIRE_MESSAGE(TourNext(run, *document), run.m_Error);
		}

		const ui::GraphView view = document->View();
		const auto socket = [&](i32 node, const char* name)
		{
			return view
				.m_Sockets[InputSocket(*document, TourNodeViewIndex(run, *document, node), name)];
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

		// Each wrong type is refused with the input named, and the document is left as it was.
		for (u32 step = typedSteps; step < file.m_Steps.size(); ++step)
		{
			const u32 revision = document->Revision();
			CHECK(!TourNext(run, *document));
			CHECK(run.m_Error.find(file.m_Steps[step].m_Input) != std::string::npos);
			CHECK(document->Revision() == revision);
			run.m_ShownStep = step; // past the refused step, as if the author had fixed it
		}
	}
}

TEST_CASE("TourFileRefusesBadValuesHighlightsAndPanelSetups")
{
	TourFile file;
	file.m_Scene = "empty";
	file.m_Steps.resize(2);
	file.m_Steps[0].m_Command = TourCommand::ADD_NODE;
	file.m_Steps[0].m_NodeType = "Integer";
	file.m_Steps[1].m_Command = TourCommand::SET_VALUE;
	file.m_Steps[1].m_Node = 0;
	file.m_Steps[1].m_Input = "Integer";
	std::string error;

	const auto refuses = [&error](TourFile broken, const char* reason)
	{
		error.clear();
		const bool isRead =
			ReadTourText(Registry(), WriteTourText(Registry(), broken), broken, &error);

		return !isRead && error.find(reason) != std::string::npos;
	};

	TourFile fractionalInteger = file;
	fractionalInteger.m_Steps[1].m_ValueType = TourValueType::INT;
	fractionalInteger.m_Steps[1].m_Value = 1.5f;
	CHECK(refuses(fractionalInteger, "whole number"));

	TourFile badBool = file;
	badBool.m_Steps[1].m_ValueType = TourValueType::BOOL;
	badBool.m_Steps[1].m_Value = 2.0f;
	CHECK(refuses(badBool, "0 or 1"));

	TourFile unknownPanel = file;
	unknownPanel.m_Steps[1].m_Highlight = "nowhere";
	CHECK(refuses(unknownPanel, "is no panel"));

	TourFile futureNode = file;
	futureNode.m_Steps[0].m_Highlight = "node:1";
	CHECK(refuses(futureNode, "names no added node"));

	TourFile unknownSetup = file;
	unknownSetup.m_Steps[1].m_OpenPanel = "palette";
	CHECK(refuses(unknownSetup, "is no panel setup"));

	// Every panel target and setup is accepted; node:0 on the step that adds node 0 is too.
	TourFile accepted = file;
	accepted.m_Steps[0].m_Highlight = "node:0";

	for (const TourPanelTarget& target : TOUR_PANEL_TARGETS)
	{
		accepted.m_Steps[1].m_Highlight = target.m_Name;
		CHECK_MESSAGE
		(
			ReadTourText(Registry(), WriteTourText(Registry(), accepted), accepted, &error),
			error
		);
	}

	for (const char* setup : TOUR_PANEL_SETUPS)
	{
		accepted.m_Steps[1].m_OpenPanel = setup;
		CHECK_MESSAGE
		(
			ReadTourText(Registry(), WriteTourText(Registry(), accepted), accepted, &error),
			error
		);
	}
}
