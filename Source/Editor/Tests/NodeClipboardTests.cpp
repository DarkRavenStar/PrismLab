// Source/Editor/Tests/NodeClipboardTests.cpp
// Headless tests of copy, cut, paste and duplicate (NodeClipboard.h): what a copy keeps, which text is refused, where the
// nodes land and how many undo steps a command makes, on the mock and the graph document and on material graphs. The
// command tests give an ImGui context a clipboard that is a string.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "imgui.h"

#include "Editor/DocumentFile.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeClipboard.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/PrivateClipboard.h"
#include "Editor/Workspace.h"
#include "Material/NodeCatalog.h"
#include "UI/Canvas.h"
#include "UI/CanvasMath.h"
#include "Undo/UndoHistory.h"

namespace ed = editor;

namespace
{
	constexpr const char* GRAPH_CLIPBOARD_TYPE = "graph nodes";
	constexpr const char* UNKNOWN_TYPE_NAME = "No Such Node";
	constexpr f32 TYPED_NUMBER = 0.75f;
	constexpr ui::ColorRGBA TYPED_COLOR =
	{
		.r = 0.1f,
		.g = 0.2f,
		.b = 0.3f,
		.a = 0.4f,
	};
	constexpr f32 WIDE_CARD = 320.0f;
	constexpr f32 TOO_WIDE_CARD = 100000.0f;
	constexpr f32 WIDEST_CARD = 480.0f; // the range of NodeSettings::m_Width
	constexpr ui::Vec2 MIX_POSITION = { .x = 300.0f, .y = 0.0f };
	// Three different numbers, none a default of the vectors below.
	constexpr std::array<f32, ui::MAX_VECTOR_COMPONENTS> TYPED_VECTOR = { 0.125f, 0.25f, 0.5f };
	// The Scale input of the mock catalogue's Mapping node: a vector that starts at (1, 1, 1).
	constexpr u32 MAPPING_SCALE_INPUT = 3;

	reflect::Registry& TestRegistry()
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

	u32 NodeCount(const ed::IDocument& document)
	{
		return static_cast<u32>(document.View().m_Nodes.size());
	}

	u32 LinkCount(const ed::IDocument& document)
	{
		return static_cast<u32>(document.View().m_Links.size());
	}

	u32 OutputSocket(const ed::IDocument& document, u32 node, u32 output)
	{
		return document.View().m_Nodes[node].m_FirstSocket + output;
	}

	u32 InputSocket(const ed::IDocument& document, u32 node, u32 input)
	{
		const ui::NodeRow row = document.View().m_Nodes[node];

		return row.m_FirstSocket + row.m_OutputCount + input;
	}

	ui::SelectionBitset SelectionOf(const ed::IDocument& document, std::initializer_list<u32> nodes)
	{
		ui::SelectionBitset selection;
		selection.Resize(NodeCount(document));

		for (u32 node : nodes)
		{
			selection.Set(node);
		}

		return selection;
	}

	// A "Value" node (node 0) that feeds the factor of a "Mix Color" node (node 1) in an empty document.
	void AddLinkedPair(ed::IDocument& document)
	{
		const u32 value = document.AddNode(ed::FindNodeType("Value"), { .x = 0.0f, .y = 0.0f });
		const u32 mix = document.AddNode(ed::FindNodeType("Mix Color"), MIX_POSITION);
		REQUIRE(document.Connect(OutputSocket(document, value, 0), InputSocket(document, mix, 0)));
	}

	// The first node type with an input of `type`, or the number of node types.
	u32 FindTypeWithInput(const std::vector<ed::NodeType>& nodeTypes, ui::SocketType type)
	{
		for (u32 i = 0; i < nodeTypes.size(); ++i)
		{
			for (const ed::SocketDeclaration& input : nodeTypes[i].m_Inputs)
			{
				if (input.m_Type == type)
				{
					return i;
				}
			}
		}

		return static_cast<u32>(nodeTypes.size());
	}

	// The first input of `node` with the type `type`; the node has one.
	u32 FindInputOfType(const ed::IDocument& document, u32 node, ui::SocketType type)
	{
		const ui::NodeRow row = document.View().m_Nodes[node];

		for (u32 input = 0; input < row.m_InputCount; ++input)
		{
			if (document.View().m_Sockets[InputSocket(document, node, input)].m_Type == type)
			{
				return InputSocket(document, node, input);
			}
		}

		return ui::INVALID_INDEX;
	}

	ed::DocumentNode NodeOfType(const char* type)
	{
		ed::DocumentNode node;
		node.m_Type = type;

		return node;
	}

	// The clipboard content of two "Value" nodes, the first feeding the second.
	ed::DocumentFile TwoLinkedValues()
	{
		ed::DocumentFile file;
		file.m_Type = GRAPH_CLIPBOARD_TYPE;
		file.m_Nodes = { NodeOfType("Value"), NodeOfType("Value") };
		file.m_Links.push_back
		(
			{
				.m_FromNode = 0,
				.m_FromOutput = 0,
				.m_ToNode = 1,
				.m_ToInput = 0,
			}
		);

		return file;
	}

	std::string TextOf(const ed::DocumentFile& file)
	{
		return ed::WriteDocumentText(TestRegistry(), file);
	}

	// A clipboard text of one "Value" node and one value for its input; `numbers` is what follows "m_Input" in the
	// value's object.
	std::string TextWithValue(const std::string& numbers)
	{
		return R"({ "m_Version": )" + std::to_string(ed::DOCUMENT_FILE_VERSION) + R"(, "m_Type": ")" + GRAPH_CLIPBOARD_TYPE +
			R"(", "m_Nodes": [ { "m_Type": "Value" } ], )" + R"("m_Values": [ { "m_Node": 0, "m_Input": 0)" + numbers +
			" } ] }";
	}

	void SetVector(ed::IDocument& document, u32 socket, const std::array<f32, ui::MAX_VECTOR_COMPONENTS>& components)
	{
		for (u32 component = 0; component < ui::MAX_VECTOR_COMPONENTS; ++component)
		{
			document.SetSocketComponent(socket, component, components[component]);
		}
	}

	// True when `text` is refused with a reason and the output stays as it was.
	bool IsRefused(const std::string& text)
	{
		ed::DocumentFile file;
		file.m_Type = "untouched";
		std::string error;
		const bool isRead = ed::ReadClipboardText(TestRegistry(), text, GRAPH_CLIPBOARD_TYPE, file, &error);

		return !isRead && file.m_Type == "untouched" && !error.empty();
	}

	// Copies the marked nodes of `source` through the clipboard text into `target`.
	ed::InsertionResult CopyThroughText
	(
		const ed::IDocument& source,
		const ui::SelectionBitset& selection,
		ed::IDocument& target
	)
	{
		const std::string text = TextOf(ed::CopyNodes(source, selection));
		ed::DocumentFile file;
		std::string error;
		REQUIRE(ed::ReadClipboardText(TestRegistry(), text, ed::ClipboardType(target), file, &error));
		std::vector<std::string> skippedTypes;
		const ed::NodeInsertion insertion =
			ed::PlanNodeInsertion(file, target.NodeTypes(), target.CanAddReroute(), skippedTypes);

		REQUIRE(skippedTypes.empty());

		return target.InsertNodes(insertion, ed::PASTE_STEP_LABEL);
	}

	// An ImGui context whose clipboard is m_Clipboard.m_Text (the private clipboard of an automated run, PrivateClipboard.h).
	struct TestClipboard
	{
		TestClipboard()
		{
			m_ImGui = ImGui::CreateContext();
			ImGui::SetCurrentContext(m_ImGui);
			ImGui::GetIO().IniFilename = nullptr;
			ed::InstallPrivateClipboard(ImGui::GetPlatformIO(), m_Clipboard);
		}

		~TestClipboard()
		{
			ImGui::DestroyContext(m_ImGui);
		}

		TestClipboard(const TestClipboard&) = delete;
		TestClipboard& operator=(const TestClipboard&) = delete;

		ImGuiContext* m_ImGui = nullptr;
		ed::PrivateClipboard m_Clipboard;
	};

	std::unique_ptr<ed::Workspace> MakePairWorkspace(bool useGraph)
	{
		std::unique_ptr<ed::Workspace> workspace = std::make_unique<ed::Workspace>();
		workspace->m_Engine.m_Registry = &TestRegistry();
		workspace->m_Document = ed::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(workspace->m_Document != nullptr);
		AddLinkedPair(*workspace->m_Document);

		return workspace;
	}

	void Select(ed::Workspace& workspace, std::initializer_list<u32> nodes)
	{
		workspace.m_Canvas.m_IsNodeSelected = SelectionOf(*workspace.m_Document, nodes);
	}

	u32 CurrentStep(const ed::Workspace& workspace)
	{
		return workspace.m_Document->History()->m_Current;
	}

	bool HasLogLine(const ed::Workspace& workspace, const char* part)
	{
		return std::ranges::any_of
		(
			workspace.m_Log,
			[part](const ed::LogLine& line)
			{
				return line.m_Text.find(part) != std::string::npos;
			}
		);
	}
} // namespace

TEST_CASE("CopiedNodesKeepSettingsValuesAndTheLinksAmongThem")
{
	for (const bool useGraph : { true, false })
	{
		CAPTURE(useGraph);
		std::unique_ptr<ed::IDocument> source = ed::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(source != nullptr);
		AddLinkedPair(*source);
		const u32 outside = source->AddNode(ed::FindNodeType("Value"), { .x = -300.0f, .y = 0.0f });
		REQUIRE(source->Connect(OutputSocket(*source, outside, 0), InputSocket(*source, 1, 1)));
		source->SetSocketValue(InputSocket(*source, 0, 0), TYPED_NUMBER);
		source->SetSocketColor(InputSocket(*source, 1, 2), TYPED_COLOR);
		source->SetNodeWidth(1, WIDE_CARD);
		source->ToggleFlag(SelectionOf(*source, { 1 }), ui::NODE_COLLAPSED);

		std::unique_ptr<ed::IDocument> target = ed::MakeSceneWithBackend("empty", useGraph);
		const ed::InsertionResult result = CopyThroughText(*source, SelectionOf(*source, { 0, 1 }), *target);

		REQUIRE(result.m_Nodes.size() == 2);
		CHECK(result.m_RefusedLinkCount == 0);
		CHECK(NodeCount(*target) == 2);
		REQUIRE(LinkCount(*target) == 1);
		const u32 value = result.m_Nodes[0];
		const u32 mix = result.m_Nodes[1];
		CHECK(target->View().m_Links[0].m_FromSocket == OutputSocket(*target, value, 0));
		CHECK(target->View().m_Links[0].m_ToSocket == InputSocket(*target, mix, 0));
		CHECK(target->View().m_Sockets[InputSocket(*target, value, 0)].m_Value == TYPED_NUMBER);
		CHECK(target->View().m_Sockets[InputSocket(*target, mix, 2)].m_Color == TYPED_COLOR);
		CHECK(target->View().m_Nodes[mix].m_Width == WIDE_CARD);
		CHECK((target->View().m_Nodes[mix].m_Flags & ui::NODE_COLLAPSED) != 0);
		CHECK(target->View().m_Nodes[mix].m_Position.x == MIX_POSITION.x);
		CHECK(target->View().m_Nodes[mix].m_Position.y == MIX_POSITION.y);
	}
}

TEST_CASE("CopiedMaterialInputsKeepColoursAndVectorComponents")
{
	REQUIRE(ed::IsMaterialSceneAvailable());
	std::unique_ptr<ed::MaterialDocument> source = ed::MakeNewMaterialDocument();
	std::unique_ptr<ed::MaterialDocument> target = ed::MakeNewMaterialDocument();
	REQUIRE(source != nullptr);
	REQUIRE(target != nullptr);
	const u32 vectorType = material::FindNodeType(ed::MaterialCatalogue(), "Normalize");
	const u32 colorType = FindTypeWithInput(source->NodeTypes(), ui::SocketType::COLOR);
	REQUIRE(vectorType < source->NodeTypes().size());
	REQUIRE(colorType < source->NodeTypes().size());
	const u32 vectorNode = source->AddNode(vectorType, { .x = 0.0f, .y = 600.0f });
	const u32 colorNode = source->AddNode(colorType, { .x = 400.0f, .y = 600.0f });
	const u32 vectorInput = FindInputOfType(*source, vectorNode, ui::SocketType::VECTOR);
	const u32 colorInput = FindInputOfType(*source, colorNode, ui::SocketType::COLOR);
	REQUIRE(vectorInput != ui::INVALID_INDEX);
	REQUIRE(colorInput != ui::INVALID_INDEX);
	REQUIRE(source->View().m_Sockets[vectorInput].m_ComponentCount == TYPED_VECTOR.size());
	SetVector(*source, vectorInput, TYPED_VECTOR);
	source->SetSocketColor(colorInput, TYPED_COLOR);

	const ed::InsertionResult result = CopyThroughText(*source, SelectionOf(*source, { vectorNode, colorNode }), *target);

	REQUIRE(result.m_Nodes.size() == 2);
	const u32 pastedVector = FindInputOfType(*target, result.m_Nodes[0], ui::SocketType::VECTOR);
	const u32 pastedColor = FindInputOfType(*target, result.m_Nodes[1], ui::SocketType::COLOR);
	REQUIRE(pastedVector != ui::INVALID_INDEX);
	REQUIRE(pastedColor != ui::INVALID_INDEX);
	CHECK(target->View().m_Sockets[pastedVector].m_ComponentCount == TYPED_VECTOR.size());
	CHECK(target->View().m_Sockets[pastedVector].m_Vector == TYPED_VECTOR);
	CHECK(target->View().m_Sockets[pastedColor].m_Color == TYPED_COLOR);
}

TEST_CASE("ACopiedVectorKeepsEveryComponentInBothDocuments")
{
	for (const bool useGraph : { true, false })
	{
		CAPTURE(useGraph);
		std::unique_ptr<ed::IDocument> source = ed::MakeSceneWithBackend("empty", useGraph);
		std::unique_ptr<ed::IDocument> target = ed::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(source != nullptr);
		REQUIRE(target != nullptr);
		const u32 mapping = source->AddNode(ed::FindNodeType("Mapping"), { .x = 0.0f, .y = 0.0f });
		SetVector(*source, InputSocket(*source, mapping, MAPPING_SCALE_INPUT), TYPED_VECTOR);

		const ed::InsertionResult result = CopyThroughText(*source, SelectionOf(*source, { mapping }), *target);

		REQUIRE(result.m_Nodes.size() == 1);
		const u32 scale = InputSocket(*target, result.m_Nodes[0], MAPPING_SCALE_INPUT);
		CHECK(target->View().m_Sockets[scale].m_ComponentCount == TYPED_VECTOR.size());
		CHECK(target->View().m_Sockets[scale].m_Vector == TYPED_VECTOR);
		REQUIRE(target->Undo());
		REQUIRE(target->Redo());
		CHECK(target->View().m_Sockets[scale].m_Vector == TYPED_VECTOR);
	}
}

TEST_CASE("PastedAndDuplicatedVectorsKeepEveryComponent")
{
	for (const bool useGraph : { true, false })
	{
		CAPTURE(useGraph);
		TestClipboard clipboard;
		const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(useGraph);
		ed::IDocument& document = *workspace->m_Document;
		const u32 mapping = document.AddNode(ed::FindNodeType("Mapping"), { .x = 0.0f, .y = 600.0f });
		SetVector(document, InputSocket(document, mapping, MAPPING_SCALE_INPUT), TYPED_VECTOR);
		Select(*workspace, { mapping });
		REQUIRE(ed::CopySelectedNodes(*workspace));

		ed::DuplicateSelectedNodes(*workspace);
		ed::PasteClipboardNodes(*workspace, nullptr);

		REQUIRE(NodeCount(document) == mapping + 3);

		for (u32 copy = mapping + 1; copy < NodeCount(document); ++copy)
		{
			CAPTURE(copy);
			const u32 scale = InputSocket(document, copy, MAPPING_SCALE_INPUT);
			CHECK(document.View().m_Sockets[scale].m_Vector == TYPED_VECTOR);
		}
	}
}

TEST_CASE("APastedTwoComponentVectorKeepsItsCountAndItsDeclaredRest")
{
	ed::NodeType nodeType = ed::MockNodeTypes()[ed::FindNodeType("Mapping")];
	ed::SocketDeclaration& declaration = nodeType.m_Inputs[MAPPING_SCALE_INPUT];
	declaration.m_ComponentCount = 2;
	const std::vector<ed::NodeType> nodeTypes = { nodeType };
	ed::DocumentFile file;
	file.m_Type = GRAPH_CLIPBOARD_TYPE;
	file.m_Nodes = { NodeOfType(nodeType.m_Name) };
	file.m_Values.push_back
	(
		{
			.m_Node = 0,
			.m_Input = MAPPING_SCALE_INPUT,
			.m_Value = { TYPED_VECTOR[0], TYPED_VECTOR[1], TYPED_VECTOR[2], 0.0f },
		}
	);

	std::vector<std::string> skippedTypes;
	const ed::NodeInsertion insertion = ed::PlanNodeInsertion(file, nodeTypes, true, skippedTypes);
	const std::vector<ed::NodeRows> rows = ed::BuildInsertedRows(nodeTypes, insertion);

	REQUIRE(rows.size() == 1);
	const ui::SocketRow& scale = rows[0].m_Inputs[MAPPING_SCALE_INPUT];
	CHECK(scale.m_ComponentCount == 2);
	CHECK(scale.m_Vector[0] == TYPED_VECTOR[0]);
	CHECK(scale.m_Vector[1] == TYPED_VECTOR[1]);
	CHECK(scale.m_Vector[2] == declaration.m_Vector[2]);
}

TEST_CASE("AClipboardValueWithAWrongNumberOfComponentsIsRefused")
{
	ed::DocumentFile read;
	std::string error;
	REQUIRE
	(
		ed::ReadClipboardText(TestRegistry(), TextWithValue(R"(, "m_Value": [1, 2, 3, 0])"), GRAPH_CLIPBOARD_TYPE, read, &error)
	);

	CHECK(IsRefused(TextWithValue("")));
	CHECK(IsRefused(TextWithValue(R"(, "m_Value": [])")));
	CHECK(IsRefused(TextWithValue(R"(, "m_Value": [1, 2, 3])")));
	CHECK(IsRefused(TextWithValue(R"(, "m_Value": [1, 2, 3, 0, 5])")));
	CHECK(IsRefused(TextWithValue(R"(, "m_Value": [1, 2, 3, 0], "m_Value": [1])")));
}

TEST_CASE("ACopiedRerouteKeepsItsSocketType")
{
	for (const bool useGraph : { true, false })
	{
		CAPTURE(useGraph);
		std::unique_ptr<ed::IDocument> source = ed::MakeSceneWithBackend("empty", useGraph);
		std::unique_ptr<ed::IDocument> target = ed::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(source != nullptr);
		REQUIRE(target != nullptr);
		const u32 reroute = source->AddReroute({ .x = 0.0f, .y = 0.0f }, ui::SocketType::COLOR);

		const ed::InsertionResult result = CopyThroughText(*source, SelectionOf(*source, { reroute }), *target);

		REQUIRE(result.m_Nodes.size() == 1);
		const u32 pasted = result.m_Nodes[0];
		CHECK((target->View().m_Nodes[pasted].m_Flags & ui::NODE_REROUTE) != 0);
		CHECK(target->View().m_Sockets[OutputSocket(*target, pasted, 0)].m_Type == ui::SocketType::COLOR);
	}
}

TEST_CASE("ClipboardTextThatIsNotCopiedNodesIsRefused")
{
	const ed::DocumentFile valid = TwoLinkedValues();
	ed::DocumentFile read;
	std::string error;
	REQUIRE(ed::ReadClipboardText(TestRegistry(), TextOf(valid), GRAPH_CLIPBOARD_TYPE, read, &error));

	CHECK(IsRefused(""));
	CHECK(IsRefused("some words"));
	CHECK(IsRefused("{}"));
	CHECK(IsRefused("[1, 2]"));
	CHECK(IsRefused(TextOf(valid).substr(0, TextOf(valid).size() / 2)));

	ed::DocumentFile savedDocument = valid;
	savedDocument.m_Type = "graph";
	CHECK(IsRefused(TextOf(savedDocument)));

	ed::DocumentFile newer = valid;
	newer.m_Version = ed::DOCUMENT_FILE_VERSION + 1;
	CHECK(IsRefused(TextOf(newer)));

	ed::DocumentFile empty = valid;
	empty.m_Nodes.clear();
	empty.m_Links.clear();
	CHECK(IsRefused(TextOf(empty)));

	ed::DocumentFile danglingLink = valid;
	danglingLink.m_Links[0].m_ToNode = 2;
	CHECK(IsRefused(TextOf(danglingLink)));

	ed::DocumentFile doubleLink = valid;
	doubleLink.m_Links.push_back
	(
		{
			.m_FromNode = 0,
			.m_FromOutput = 0,
			.m_ToNode = 1,
			.m_ToInput = 0,
		}
	);

	CHECK(IsRefused(TextOf(doubleLink)));

	ed::DocumentFile danglingValue = valid;
	danglingValue.m_Values.push_back
	(
		{
			.m_Node = 2,
			.m_Input = 0,
			.m_Value = { 0.0f, 0.0f, 0.0f, 0.0f },
		}
	);

	CHECK(IsRefused(TextOf(danglingValue)));

	ed::DocumentFile brokenValue = valid;
	brokenValue.m_Values.push_back
	(
		{
			.m_Node = 0,
			.m_Input = 0,
			.m_Value = { std::numeric_limits<f32>::quiet_NaN(), 0.0f, 0.0f, 0.0f },
		}
	);

	CHECK(IsRefused(TextOf(brokenValue)));

	ed::DocumentFile farNode = valid;
	farNode.m_Nodes[0].m_Position[0] = 2.0f * ed::MAXIMUM_CLIPBOARD_COORDINATE;
	CHECK(IsRefused(TextOf(farNode)));

	ed::DocumentFile brokenWidth = valid;
	brokenWidth.m_Nodes[0].m_Settings.m_Width = std::numeric_limits<f32>::infinity();
	CHECK(IsRefused(TextOf(brokenWidth)));
}

TEST_CASE("UnknownNodeTypesAreSkippedWithTheirLinks")
{
	ed::DocumentFile file = TwoLinkedValues();
	file.m_Nodes[1] = NodeOfType(UNKNOWN_TYPE_NAME);
	file.m_Nodes.push_back(NodeOfType(UNKNOWN_TYPE_NAME));

	std::vector<std::string> skippedTypes;
	const ed::NodeInsertion insertion = ed::PlanNodeInsertion(file, ed::MockNodeTypes(), true, skippedTypes);

	CHECK(insertion.m_Nodes.size() == 1);
	CHECK(insertion.m_Links.empty());
	REQUIRE(skippedTypes.size() == 1);
	CHECK(skippedTypes[0] == UNKNOWN_TYPE_NAME);
}

TEST_CASE("ARerouteIsSkippedWhereThereIsNone")
{
	ed::DocumentFile file = TwoLinkedValues();
	file.m_Nodes[1] = NodeOfType(ed::REROUTE_CLIPBOARD_NAME);

	std::vector<std::string> skippedTypes;
	const ed::NodeInsertion insertion = ed::PlanNodeInsertion(file, ed::MockNodeTypes(), false, skippedTypes);

	CHECK(insertion.m_Nodes.size() == 1);
	REQUIRE(skippedTypes.size() == 1);
	CHECK(skippedTypes[0] == ed::REROUTE_CLIPBOARD_NAME);
}

TEST_CASE("ACopyIsNotTheActiveNodeAndItsWidthStaysInRange")
{
	ed::DocumentFile file = TwoLinkedValues();
	file.m_Nodes[0].m_Settings.m_IsActive = true;
	file.m_Nodes[0].m_Settings.m_Width = TOO_WIDE_CARD;

	std::vector<std::string> skippedTypes;
	const ed::NodeInsertion insertion = ed::PlanNodeInsertion(file, ed::MockNodeTypes(), true, skippedTypes);

	REQUIRE(insertion.m_Nodes.size() == 2);
	CHECK(!insertion.m_Nodes[0].m_Settings.m_IsActive);
	CHECK(insertion.m_Nodes[0].m_Settings.m_Width == WIDEST_CARD);
}

TEST_CASE("InsertedNodesAreOneUndoStep")
{
	for (const bool useGraph : { true, false })
	{
		CAPTURE(useGraph);
		std::unique_ptr<ed::IDocument> document = ed::MakeSceneWithBackend("empty", useGraph);
		REQUIRE(document != nullptr);
		REQUIRE(!document->CanUndo());
		std::vector<std::string> skippedTypes;
		ed::NodeInsertion insertion = ed::PlanNodeInsertion(TwoLinkedValues(), ed::MockNodeTypes(), true, skippedTypes);

		insertion.m_Links.push_back
		(
			{
				.m_FromNode = 1,
				.m_FromOutput = 5,
				.m_ToNode = 0,
				.m_ToInput = 0,
			}
		); // a "Value" node has no sixth output

		const ed::InsertionResult result = document->InsertNodes(insertion, ed::PASTE_STEP_LABEL);

		CHECK(result.m_Nodes.size() == 2);
		CHECK(result.m_RefusedLinkCount == 1);
		CHECK(std::strcmp(document->UndoLabel(), ed::PASTE_STEP_LABEL) == 0);
		REQUIRE(document->Undo());
		CHECK(NodeCount(*document) == 0);
		CHECK(LinkCount(*document) == 0);
		CHECK(!document->CanUndo());
		REQUIRE(document->Redo());
		CHECK(NodeCount(*document) == 2);
		CHECK(LinkCount(*document) == 1);
	}
}

TEST_CASE("APasteGoesToTheCursorOrBesideTheOriginals")
{
	ed::NodeInsertion insertion;
	insertion.m_Nodes.resize(2);
	insertion.m_Nodes[0].m_Position = { .x = 100.0f, .y = 200.0f };
	insertion.m_Nodes[1].m_Position = { .x = 50.0f, .y = 260.0f };

	const ui::Vec2 cursor = { .x = 10.0f, .y = 20.0f };
	const ui::Vec2 toCursor = ed::ChoosePasteDelta(insertion, &cursor, {});
	CHECK(toCursor.x == -40.0f);
	CHECK(toCursor.y == -180.0f);

	std::vector<ui::NodeRow> existing(2);
	existing[0].m_Position = insertion.m_Nodes[0].m_Position;
	existing[1].m_Position = insertion.m_Nodes[1].m_Position;
	const ui::Vec2 beside = ed::ChoosePasteDelta(insertion, nullptr, existing);
	CHECK(beside.x == ed::PASTE_OFFSET);
	CHECK(beside.y == ed::PASTE_OFFSET);

	// An earlier copy already sits one step away.
	existing.push_back(existing[1]);
	existing.back().m_Position = { .x = 50.0f + ed::PASTE_OFFSET, .y = 260.0f + ed::PASTE_OFFSET };
	const ui::Vec2 further = ed::ChoosePasteDelta(insertion, nullptr, existing);
	CHECK(further.x == 2.0f * ed::PASTE_OFFSET);
	CHECK(further.y == 2.0f * ed::PASTE_OFFSET);

	ed::MoveInsertion(insertion, further);
	CHECK(insertion.m_Nodes[1].m_Position.x == 50.0f + 2.0f * ed::PASTE_OFFSET);
	CHECK(insertion.m_Nodes[1].m_Position.y == 260.0f + 2.0f * ed::PASTE_OFFSET);
}

TEST_CASE("CutPasteAndDuplicateAreOneUndoStepEach")
{
	for (const bool useGraph : { true, false })
	{
		CAPTURE(useGraph);
		TestClipboard clipboard;
		const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(useGraph);
		ed::IDocument& document = *workspace->m_Document;
		Select(*workspace, { 0, 1 });
		const u32 start = CurrentStep(*workspace);

		ed::CutSelectedNodes(*workspace);
		CHECK(NodeCount(document) == 0);
		CHECK(CurrentStep(*workspace) == start + 1);
		CHECK(std::strcmp(document.UndoLabel(), ed::CUT_STEP_LABEL) == 0);
		CHECK(!clipboard.m_Clipboard.m_Text.empty());
		REQUIRE(document.Undo());
		CHECK(NodeCount(document) == 2);
		CHECK(LinkCount(document) == 1);
		REQUIRE(document.Redo());

		ed::PasteClipboardNodes(*workspace, nullptr);
		REQUIRE(NodeCount(document) == 2);
		CHECK(LinkCount(document) == 1);
		CHECK(CurrentStep(*workspace) == start + 2);
		CHECK(std::strcmp(document.UndoLabel(), ed::PASTE_STEP_LABEL) == 0);
		CHECK(ui::SelectedNodeCount(workspace->m_Canvas) == 2);
		CHECK(document.View().m_Nodes[0].m_Position.x == ed::PASTE_OFFSET);

		const std::string copied = clipboard.m_Clipboard.m_Text;
		ed::DuplicateSelectedNodes(*workspace);
		REQUIRE(NodeCount(document) == 4);
		CHECK(LinkCount(document) == 2);
		CHECK(CurrentStep(*workspace) == start + 3);
		CHECK(std::strcmp(document.UndoLabel(), ed::DUPLICATE_STEP_LABEL) == 0);
		CHECK(clipboard.m_Clipboard.m_Text == copied);
		CHECK(ui::SelectedNodeCount(workspace->m_Canvas) == 2);
		CHECK(workspace->m_Canvas.m_IsNodeSelected[2] == 1);
		CHECK(workspace->m_Canvas.m_IsNodeSelected[3] == 1);
		CHECK(document.View().m_Nodes[2].m_Position.x == 2.0f * ed::PASTE_OFFSET);
	}
}

TEST_CASE("APasteFromTheMenuComesIntoViewWhenTheOriginalsAreFarAway")
{
	TestClipboard clipboard;
	const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(true);
	Select(*workspace, { 0, 1 });
	REQUIRE(ed::CopySelectedNodes(*workspace));

	ui::CanvasState& canvas = workspace->m_Canvas;
	canvas.m_ScreenSize = { .x = 800.0f, .y = 600.0f };
	canvas.m_View = ui::CenterViewOn(canvas.m_View, canvas.m_ScreenSize, { .x = 20000.0f, .y = 9000.0f });
	ed::PasteClipboardNodes(*workspace, nullptr);
	const ui::GraphView view = workspace->m_Document->View();
	REQUIRE(view.m_Nodes.size() == 4);
	CHECK(ui::ContainsPoint(ui::VisibleWorldRect(canvas.m_View, canvas.m_ScreenSize), view.m_Nodes[2].m_Position));
}

// The corner of the two nodes together is the place of neither, so the nodes themselves have to be compared.
TEST_CASE("ASecondPasteOutOfViewOfTheOriginalsDoesNotCoverTheFirst")
{
	TestClipboard clipboard;
	const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(true);
	const u32 low = workspace->m_Document->AddNode(ed::FindNodeType("Value"), { .x = 0.0f, .y = 1100.0f });
	const u32 high = workspace->m_Document->AddNode(ed::FindNodeType("Value"), { .x = 200.0f, .y = 1000.0f });
	Select(*workspace, { low, high });
	REQUIRE(ed::CopySelectedNodes(*workspace));

	ui::CanvasState& canvas = workspace->m_Canvas;
	canvas.m_ScreenSize = { .x = 800.0f, .y = 600.0f };
	canvas.m_View = ui::CenterViewOn(canvas.m_View, canvas.m_ScreenSize, { .x = 20000.0f, .y = 9000.0f });
	ed::PasteClipboardNodes(*workspace, nullptr);
	ed::PasteClipboardNodes(*workspace, nullptr);
	const ui::GraphView view = workspace->m_Document->View();
	REQUIRE(view.m_Nodes.size() == 8);
	CHECK(view.m_Nodes[6].m_Position.x == doctest::Approx(view.m_Nodes[4].m_Position.x + ed::PASTE_OFFSET));
	CHECK(view.m_Nodes[6].m_Position.y == doctest::Approx(view.m_Nodes[4].m_Position.y + ed::PASTE_OFFSET));
}

TEST_CASE("APasteWithTheCursorLandsThere")
{
	TestClipboard clipboard;
	const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(true);
	Select(*workspace, { 0, 1 });
	REQUIRE(ed::CopySelectedNodes(*workspace));

	const ui::Vec2 cursor = { .x = 1000.0f, .y = 500.0f };
	ed::PasteClipboardNodes(*workspace, &cursor);

	REQUIRE(NodeCount(*workspace->m_Document) == 4);
	CHECK(workspace->m_Document->View().m_Nodes[2].m_Position.x == cursor.x);
	CHECK(workspace->m_Document->View().m_Nodes[2].m_Position.y == cursor.y);
	CHECK(workspace->m_Document->View().m_Nodes[3].m_Position.x == cursor.x + MIX_POSITION.x);
}

TEST_CASE("AForeignClipboardTextChangesNothing")
{
	ed::DocumentFile materialNodes = TwoLinkedValues();
	materialNodes.m_Type = "material nodes";
	const std::string texts[] = { "", "some words", "{\"m_Version\": 2}", TextOf(materialNodes) };

	for (const std::string& text : texts)
	{
		CAPTURE(text);
		TestClipboard clipboard;
		const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(true);
		Select(*workspace, { 0 });
		const u32 start = CurrentStep(*workspace);
		clipboard.m_Clipboard.m_Text = text;

		ed::PasteClipboardNodes(*workspace, nullptr);

		CHECK(NodeCount(*workspace->m_Document) == 2);
		CHECK(CurrentStep(*workspace) == start);
		CHECK(workspace->m_Canvas.m_IsNodeSelected[0] == 1);
		CHECK(HasLogLine(*workspace, "Paste"));
	}
}

TEST_CASE("APasteNamesTheNodeTypeItSkips")
{
	TestClipboard clipboard;
	const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(false);
	ed::DocumentFile file = TwoLinkedValues();
	file.m_Nodes[1] = NodeOfType(UNKNOWN_TYPE_NAME);
	clipboard.m_Clipboard.m_Text = TextOf(file);

	ed::PasteClipboardNodes(*workspace, nullptr);

	CHECK(NodeCount(*workspace->m_Document) == 3);
	CHECK(HasLogLine(*workspace, UNKNOWN_TYPE_NAME));
}

TEST_CASE("ACutThatCannotCopyRemovesNothing")
{
	TestClipboard clipboard;
	const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(true);
	Select(*workspace, { 0, 1 });
	workspace->m_Engine.m_Registry = nullptr;
	clipboard.m_Clipboard.m_Text = "before";
	const u32 start = CurrentStep(*workspace);

	ed::CutSelectedNodes(*workspace);

	CHECK(NodeCount(*workspace->m_Document) == 2);
	CHECK(CurrentStep(*workspace) == start);
	CHECK(clipboard.m_Clipboard.m_Text == "before");
}

TEST_CASE("ACutWhoseCopyCannotBeReadBackRemovesNothing")
{
	for (const bool useGraph : { true, false })
	{
		CAPTURE(useGraph);
		TestClipboard clipboard;
		const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(useGraph);
		ed::IDocument& document = *workspace->m_Document;
		const u32 farNode = 0;
		// Farther out than the position a paste takes: the copy is written, and reading it back refuses it.
		document.MoveSelection({ &farNode, 1 }, {}, { .x = 2.0f * ed::MAXIMUM_CLIPBOARD_COORDINATE, .y = 0.0f });

		Select(*workspace, { 0, 1 });
		clipboard.m_Clipboard.m_Text = "before";
		const u32 start = CurrentStep(*workspace);

		ed::CutSelectedNodes(*workspace);

		CHECK(NodeCount(document) == 2);
		CHECK(CurrentStep(*workspace) == start);
		CHECK(clipboard.m_Clipboard.m_Text == "before");
		CHECK(HasLogLine(*workspace, "out of range"));
	}
}

TEST_CASE("TheCommandsDoNothingWithoutASelection")
{
	TestClipboard clipboard;
	const std::unique_ptr<ed::Workspace> workspace = MakePairWorkspace(true);
	clipboard.m_Clipboard.m_Text = "before";
	const u32 start = CurrentStep(*workspace);

	CHECK(!ed::CopySelectedNodes(*workspace));
	ed::CutSelectedNodes(*workspace);
	ed::DuplicateSelectedNodes(*workspace);

	CHECK(NodeCount(*workspace->m_Document) == 2);
	CHECK(CurrentStep(*workspace) == start);
	CHECK(clipboard.m_Clipboard.m_Text == "before");
}
