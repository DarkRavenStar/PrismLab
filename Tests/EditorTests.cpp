// Tests/EditorTests.cpp
// Editor logic without a window: catalogue lookup and search, MockDocument edits with undo, demo scene integrity.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "Editor/Document.h"
#include "Editor/GraphDocument.h"
#include "Editor/MaterialDocument.h"
#include "Editor/MaterialXFile.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
#include "Editor/Settings.h"
#include "Editor/Workspace.h"
#include "UI/Canvas.h"

namespace
{
	// Every link joins an output to an input with compatible types, and every socket index is in range.
	bool SceneIsConsistent(const ui::GraphView& view)
	{
		for (const ui::LinkRow& link : view.m_Links)
		{
			if (link.m_FromSocket >= view.m_Sockets.size() ||
				link.m_ToSocket >= view.m_Sockets.size())
			{
				return false;
			}

			if (!ui::CanConnectSockets(view, link.m_FromSocket, link.m_ToSocket))
			{
				return false;
			}
		}

		for (const ui::NodeRow& node : view.m_Nodes)
		{
			if (node.m_FirstSocket + node.m_OutputCount + node.m_InputCount > view.m_Sockets.size())
			{
				return false;
			}
		}

		return true;
	}

	// One render pass that clears a square imported target of `size` pixels.
	void BuildOnePassGraph(render::FrameGraph& graph, u32 size)
	{
		render::ResetFrameGraph(graph);
		const render::FrameGraphTexture target = render::ImportTexture
		(
			graph,
			{
				.m_DebugName = "Target",
				.m_Width = size,
				.m_Height = size,
			},
			false,
			0
		);

		render::MarkOutput(graph, target);
		render::AddPass
		(
			graph,
			"Clear",
			[&](render::FrameGraphPassBuilder& builder)
			{
				render::WriteColorAttachment(builder, target, { .m_HasClear = true });
			},
			[](const render::FrameGraphPassContext&)
			{
			}
		);
	}
} // namespace

// A live plan is turned into panel rows and texts once; the same plan again builds nothing.
TEST_CASE("FrameGraphPanelRebuildsOnlyForAChangedLivePlan")
{
	editor::FrameGraphPanel panel;
	render::FrameGraph graph;
	CHECK(!editor::RefreshLiveFrameGraph(panel, graph)); // no pass yet

	render::FrameGraphPool pool;
	BuildOnePassGraph(graph, 64);
	REQUIRE(render::CompileFrameGraph(graph, pool));
	CHECK(editor::RefreshLiveFrameGraph(panel, graph));
	CHECK(panel.m_IsLive);
	REQUIRE(panel.m_TextureTexts.size() == panel.m_View.m_Textures.size());
	REQUIRE(panel.m_TextureTexts.size() == 1);
	CHECK(panel.m_TextureTexts[0].m_Bytes == "16.0 KiB");
	CHECK(panel.m_SummaryText.find("1 passes") != std::string::npos);
	CHECK(!editor::RefreshLiveFrameGraph(panel, graph));

	// Another plan was shown in between: the live one is built again.
	editor::SetFrameGraph(panel, editor::MakeDemoFrameGraph(), false);
	CHECK(panel.m_TextureTexts.size() == panel.m_View.m_Textures.size());
	CHECK(editor::RefreshLiveFrameGraph(panel, graph));

	BuildOnePassGraph(graph, 128);
	REQUIRE(render::CompileFrameGraph(graph, pool));
	CHECK(editor::RefreshLiveFrameGraph(panel, graph));
	CHECK(panel.m_TextureTexts[0].m_Bytes == "64.0 KiB");
}

// The stress panel's top-down map uses the extent measured when the shown scene was built: the lattice and the camera's circle
// around it. A build with another instance count measures it again.
TEST_CASE("StressPanelMeasuresTheMapBoundsOfEachBuiltScene")
{
	editor::StressPanel panel;
	f32 smallerWidth = 0.0f;

	for (const i32 countIndex : { 0, 1 })
	{
		panel.m_InstanceCountIndex = countIndex;
		editor::RebuildStressScene(panel);
		const std::vector<render::StressInstance>& instances = panel.m_Scene.m_SourceInstances;
		REQUIRE(!instances.empty());
		editor::StressMapBounds expected =
		{
			.m_MinX = instances[0].m_WorldFromLocal.m_Values[3],
			.m_MaxX = instances[0].m_WorldFromLocal.m_Values[3],
			.m_MinZ = instances[0].m_WorldFromLocal.m_Values[11],
			.m_MaxZ = instances[0].m_WorldFromLocal.m_Values[11],
		};

		for (const render::StressInstance& instance : instances)
		{
			expected.m_MinX = std::min(expected.m_MinX, instance.m_WorldFromLocal.m_Values[3]);
			expected.m_MaxX = std::max(expected.m_MaxX, instance.m_WorldFromLocal.m_Values[3]);
			expected.m_MinZ = std::min(expected.m_MinZ, instance.m_WorldFromLocal.m_Values[11]);
			expected.m_MaxZ = std::max(expected.m_MaxZ, instance.m_WorldFromLocal.m_Values[11]);
		}

		// The map also holds the circle the camera runs on around the lattice (at angle 0 it stands on the z axis).
		const f32 orbitRadius =
			render::MakeStressCamera(panel.m_BuiltInstanceCount, editor::STRESS_LATTICE_SPACING, 1.0f, 0.0f).m_Position.z;
		expected.m_MinX = std::min(expected.m_MinX, -orbitRadius);
		expected.m_MaxX = std::max(expected.m_MaxX, orbitRadius);
		expected.m_MinZ = std::min(expected.m_MinZ, -orbitRadius);
		expected.m_MaxZ = std::max(expected.m_MaxZ, orbitRadius);

		CHECK(panel.m_MapBounds.m_MinX == expected.m_MinX);
		CHECK(panel.m_MapBounds.m_MaxX == expected.m_MaxX);
		CHECK(panel.m_MapBounds.m_MinZ == expected.m_MinZ);
		CHECK(panel.m_MapBounds.m_MaxZ == expected.m_MaxZ);
		CHECK(expected.m_MaxX - expected.m_MinX > smallerWidth);
		smallerWidth = expected.m_MaxX - expected.m_MinX;
	}

	editor::DestroyStressPanel(panel);
}

TEST_CASE("EditorCatalogueLookupAndSearch")
{
	const std::vector<editor::NodeType>& kinds = editor::MockNodeTypes();
	CHECK(kinds.size() >= 25);
	const u32 noise = editor::FindNodeType("Noise Texture");
	REQUIRE(noise != ui::INVALID_INDEX);
	CHECK(editor::TypeMatches(kinds[noise], "noise"));
	CHECK(editor::TypeMatches(kinds[noise], "TEXTURE")); // category, case-insensitive
	CHECK(!editor::TypeMatches(kinds[noise], "shader"));
	CHECK(editor::ContainsIgnoreCase("Principled BSDF", "bsdf"));
	CHECK(editor::ContainsIgnoreCase("anything", ""));
	CHECK(editor::FindNodeType("No Such Node") == ui::INVALID_INDEX);
}

TEST_CASE("EditorCatalogueLinkFilter")
{
	const std::vector<editor::NodeType>& kinds = editor::MockNodeTypes();
	const u32 output = editor::FindNodeType("Material Output");
	const u32 textureCoordinate = editor::FindNodeType("Texture Coordinate");
	REQUIRE((output != ui::INVALID_INDEX && textureCoordinate != ui::INVALID_INDEX));
	ui::GraphView rules; // only the type table is needed
	rules.m_TypeCompatibility = editor::MockSocketCompatibilityTable();
	rules.m_TypeCount = editor::MOCK_SOCKET_TYPE_COUNT;
	const u32 shader = static_cast<u32>(ui::SocketType::SHADER);
	const u32 vector = static_cast<u32>(ui::SocketType::VECTOR);
	// A shader output can end on the material output (it has Shader inputs) but not on a texture coordinate (no inputs).
	CHECK(editor::TypeAcceptsLink(kinds[output], shader, true, rules));
	CHECK(!editor::TypeAcceptsLink(kinds[textureCoordinate], shader, true, rules));
	// A dragged input needs a node with a compatible output.
	CHECK(editor::TypeAcceptsLink(kinds[textureCoordinate], vector, false, rules));
	CHECK(!editor::TypeAcceptsLink(kinds[output], vector, false, rules));
}

TEST_CASE("EditorDemoScenesAreConsistent")
{
	u32 count = 0;
	const char* const* names = editor::SceneNames(count);
	CHECK(count >= 4);

	for (u32 i = 0; i < count; ++i)
	{
		std::unique_ptr<editor::IDocument> doc = editor::MakeScene(names[i]);
		REQUIRE(doc != nullptr);
		CHECK(SceneIsConsistent(doc->View()));
		CHECK(!doc->CanUndo()); // scene building leaves no undo history
	}

	CHECK(editor::MakeScene("nonsense") == nullptr);
}

TEST_CASE("EditorStressSceneHasTwoHundredNodes")
{
	std::unique_ptr<editor::IDocument> doc = editor::MakeScene("stress");
	REQUIRE(doc != nullptr);
	const ui::GraphView view = doc->View();
	CHECK(view.m_Nodes.size() == 200);
	CHECK(view.m_Frames.size() == 6);
	CHECK(view.m_Links.size() > 150);
	// all socket types appear
	bool seen[static_cast<u32>(ui::SocketType::COUNT)] = {};

	for (const ui::SocketRow& s : view.m_Sockets)
	{
		seen[static_cast<u32>(s.m_Type)] = true;
	}

	for (u32 t = 0; t < static_cast<u32>(ui::SocketType::UNKNOWN); ++t)
	{
		CHECK(seen[t]);
	}
}

TEST_CASE("EditorMockDocumentConnectDeleteUndo")
{
	std::unique_ptr<editor::IDocument> doc = editor::MakeScene("empty");
	REQUIRE(doc != nullptr);
	const u32 coord = doc->AddNode(editor::FindNodeType("Texture Coordinate"), { 0.0f, 0.0f });
	const u32 noise = doc->AddNode(editor::FindNodeType("Noise Texture"), { 400.0f, 0.0f });
	ui::GraphView view = doc->View();
	REQUIRE(view.m_Nodes.size() == 2);
	const u32 uv = view.m_Nodes[coord].m_FirstSocket; // output 0: UV (vector)
	// input 0: Vector
	const u32 vectorInput = view.m_Nodes[noise].m_FirstSocket + view.m_Nodes[noise].m_OutputCount;
	CHECK(doc->Connect(uv, vectorInput));
	CHECK(doc->View().m_Links.size() == 1);
	CHECK(doc->Connect(uv, vectorInput)); // replaces the link feeding the input, never duplicates
	CHECK(doc->View().m_Links.size() == 1);
	const u32 scale = vectorInput + 1; // Float input: a vector output may not feed it
	CHECK(!doc->Connect(uv, scale));

	// Delete the first node: its socket block disappears, the link with it, the remaining node is re-based.
	const u8 selected[2] = { 1, 0 };
	doc->DeleteSelection(selected, {});
	view = doc->View();
	CHECK(view.m_Nodes.size() == 1);
	CHECK(view.m_Links.empty());
	CHECK(view.m_Nodes[0].m_FirstSocket == 0);
	CHECK(SceneIsConsistent(view));

	// Undo restores both nodes and the link; redo deletes again.
	CHECK(doc->CanUndo());
	CHECK(doc->Undo());
	view = doc->View();
	CHECK((view.m_Nodes.size() == 2 && view.m_Links.size() == 1));
	CHECK(doc->CanRedo());
	CHECK(doc->Redo());
	CHECK(doc->View().m_Nodes.size() == 1);
}

TEST_CASE("EditorMockDocumentValueEditsCoalesce")
{
	std::unique_ptr<editor::IDocument> doc = editor::MakeScene("empty");
	const u32 node = doc->AddNode(editor::FindNodeType("Math"), { 0.0f, 0.0f });
	const ui::NodeRow row = doc->View().m_Nodes[node];
	const u32 inputA = row.m_FirstSocket + row.m_OutputCount;

	for (u32 i = 1; i <= 10; ++i) // a drag of a value is many calls but one undo step
	{
		doc->SetSocketValue(inputA, 0.1f * static_cast<f32>(i));
	}
	CHECK(doc->Undo()); // reverts the value edit only
	CHECK(doc->View().m_Nodes.size() == 1);
	CHECK(doc->View().m_Sockets[inputA].m_Value == 0.5f); // the default
	CHECK(doc->Undo()); // reverts the add
	CHECK(doc->View().m_Nodes.empty());
	CHECK(!doc->CanUndo());
}

TEST_CASE("EditorMockDocumentMoveFrameAndFlags")
{
	std::unique_ptr<editor::IDocument> doc = editor::MakeScene("showcase");
	const ui::Vec2 before = doc->View().m_Nodes[0].m_Position;
	const u32 moved[1] = { 0 };
	doc->MoveSelection(moved, {}, { 10.0f, -5.0f });
	const ui::Vec2 expected = before + ui::Vec2{ 10.0f, -5.0f };
	CHECK(doc->View().m_Nodes[0].m_Position == expected);
	const size_t frameCount = doc->View().m_Frames.size();
	std::vector<u8> selection(doc->View().m_Nodes.size(), 0);
	selection[1] = 1;
	selection[2] = 1;
	doc->WrapInFrame(selection, "Group");
	CHECK(doc->View().m_Frames.size() == frameCount + 1);
	CHECK(std::string(doc->View().m_Frames.back().m_Title) == "Group");
	doc->ToggleFlag(selection, ui::NODE_BYPASSED);
	CHECK
	(
		(doc->View().m_Nodes[1].m_Flags & ui::NODE_BYPASSED) !=
		(editor::MakeScene("showcase")->View().m_Nodes[1].m_Flags & ui::NODE_BYPASSED)
	);

	doc->Undo();
	doc->Undo();
	doc->Undo();
	CHECK(doc->View().m_Nodes[0].m_Position == before);
	CHECK(doc->View().m_Frames.size() == frameCount);
}

TEST_CASE("EditorGraphBackendMatchesMockBackend")
{
	u32 count = 0;
	const char* const* names = editor::SceneNames(count);

	for (u32 i = 0; i < count; ++i)
	{
		std::unique_ptr<editor::IDocument> mock = editor::MakeSceneWithBackend(names[i], false);
		std::unique_ptr<editor::IDocument> backed = editor::MakeSceneWithBackend(names[i], true);
		REQUIRE((mock && backed));
		const ui::GraphView mockView = mock->View();
		const ui::GraphView graphView = backed->View();
		CHECK(mockView.m_Nodes.size() == graphView.m_Nodes.size());
		CHECK(mockView.m_Sockets.size() == graphView.m_Sockets.size());
		CHECK(mockView.m_Links.size() == graphView.m_Links.size());
		CHECK(mockView.m_Frames.size() == graphView.m_Frames.size());
		bool same = mockView.m_Nodes.size() == graphView.m_Nodes.size() &&
			mockView.m_Links.size() == graphView.m_Links.size();

		for (std::size_t n = 0; same && n < mockView.m_Nodes.size(); ++n)
		{
			same = mockView.m_Nodes[n].m_Position == graphView.m_Nodes[n].m_Position &&
				mockView.m_Nodes[n].m_FirstSocket == graphView.m_Nodes[n].m_FirstSocket &&
				mockView.m_Nodes[n].m_OutputCount == graphView.m_Nodes[n].m_OutputCount &&
				mockView.m_Nodes[n].m_InputCount == graphView.m_Nodes[n].m_InputCount;
		}

		for (std::size_t l = 0; same && l < mockView.m_Links.size(); ++l)
		{
			// link order may differ (the graph lists links by slot); compare as a set
			bool found = false;

			for (const ui::LinkRow& other : graphView.m_Links)
			{
				found = found ||
					(other.m_FromSocket == mockView.m_Links[l].m_FromSocket &&
						other.m_ToSocket == mockView.m_Links[l].m_ToSocket);
			}

			same = found;
		}

		CHECK(same);
	}
}

TEST_CASE("EditorGraphDocumentRejectsCyclesAndKeepsTheEngineGraphInStep")
{
	editor::GraphDocument doc("test");
	const u32 math = editor::FindNodeType("Math");
	const u32 firstNode = doc.AddNode(math, { 0.0f, 0.0f });
	const u32 secondNode = doc.AddNode(math, { 300.0f, 0.0f });
	ui::GraphView view = doc.View();
	const u32 firstOutput = view.m_Nodes[firstNode].m_FirstSocket;
	const u32 firstInput = firstOutput + view.m_Nodes[firstNode].m_OutputCount;
	const u32 secondOutput = view.m_Nodes[secondNode].m_FirstSocket;
	const u32 secondInput = secondOutput + view.m_Nodes[secondNode].m_OutputCount;
	CHECK(doc.Connect(firstOutput, secondInput));
	CHECK(!doc.Connect(secondOutput, firstInput)); // closes a cycle: engine::graph refuses it
	CHECK(doc.View().m_Links.size() == 1);
	CHECK((graph::NodeCount(doc.Graph()) == 2 && graph::LinkCount(doc.Graph()) == 1));
	// Undo goes through the engine graph's command stack: the link, then the nodes disappear and come back.
	CHECK(doc.Undo()); // connect
	CHECK(graph::LinkCount(doc.Graph()) == 0);
	CHECK(doc.Undo()); // second add
	CHECK(graph::NodeCount(doc.Graph()) == 1);
	CHECK((doc.Redo() && doc.Redo()));
	CHECK((graph::NodeCount(doc.Graph()) == 2 && graph::LinkCount(doc.Graph()) == 1));
	CHECK(doc.View().m_Links.size() == 1);
}

TEST_CASE("EditorGraphDocumentMixedUndoOrder")
{
	editor::GraphDocument doc("test");
	const u32 node = doc.AddNode(editor::FindNodeType("Mix Color"), { 10.0f, 20.0f });
	const u32 moved[1] = { node };
	doc.MoveSelection(moved, {}, { 5.0f, 5.0f }); // sidecar entry
	std::vector<u8> selection(1, 1);
	doc.ToggleFlag(selection, ui::NODE_BYPASSED); // sidecar entry
	doc.DeleteSelection(selection, {}); // graph entry
	CHECK(doc.View().m_Nodes.empty());
	CHECK(doc.Undo()); // delete: the node returns with its position and flags
	REQUIRE(doc.View().m_Nodes.size() == 1);
	const ui::Vec2 expected{ 15.0f, 25.0f };
	CHECK(doc.View().m_Nodes[0].m_Position == expected);
	CHECK((doc.View().m_Nodes[0].m_Flags & ui::NODE_BYPASSED) != 0);
	CHECK(doc.Undo()); // bypass
	CHECK((doc.View().m_Nodes[0].m_Flags & ui::NODE_BYPASSED) == 0);
	CHECK(doc.Undo()); // move
	const ui::Vec2 original{ 10.0f, 20.0f };
	CHECK(doc.View().m_Nodes[0].m_Position == original);
	CHECK(doc.Undo()); // add
	CHECK((doc.View().m_Nodes.empty() && !doc.CanUndo()));
}

TEST_CASE("EditorNodeSettingsApplyThroughTheDocumentWithUndo")
{
	for (const bool useGraph : { false, true })
	{
		std::unique_ptr<editor::IDocument> doc = editor::MakeSceneWithBackend("empty", useGraph);
		const u32 node = doc->AddNode(editor::FindNodeType("Mix Color"), { 0.0f, 0.0f });
		const std::vector<u8> selection(1, 1);
		const editor::NodeSettings before = editor::ReadNodeSettings(doc->View().m_Nodes[node]);
		CHECK(before.m_ShowThumbnail); // Mix Color shows a thumbnail by default
		CHECK(before.m_Width == ui::NODE_WIDTH);
		const bool isOff = false;
		const bool isOn = true;
		const auto flagEdit = [](const char* path, size_t offset, bool from, bool to)
		{
			ui::FieldEdit edit;
			edit.m_FieldPath = path;
			edit.m_Offset = static_cast<u32>(offset);
			edit.m_OldBytes = { static_cast<u8>(from) };
			edit.m_NewBytes = { static_cast<u8>(to) };

			return edit;
		};

		const ui::FieldEdit edits[] =
		{
			flagEdit
			(
				"m_ShowThumbnail",
				offsetof(editor::NodeSettings, m_ShowThumbnail),
				isOn,
				isOff
			),
			flagEdit("m_IsBypassed", offsetof(editor::NodeSettings, m_IsBypassed), isOff, isOn),
		};

		// field-level edits: both flags are one undo step
		doc->EditNodeFields(node, selection, edits);

		editor::NodeSettings now = editor::ReadNodeSettings(doc->View().m_Nodes[node]);
		CHECK((!now.m_ShowThumbnail && now.m_IsBypassed));

		// a width drag is many calls but one undo step
		for (f32 width = 250.0f; width <= 300.0f; width += 10.0f)
		{
			doc->SetNodeWidth(node, width);
		}

		CHECK(editor::ReadNodeSettings(doc->View().m_Nodes[node]).m_Width == 300.0f);
		CHECK(doc->Undo()); // the resize
		CHECK(editor::ReadNodeSettings(doc->View().m_Nodes[node]).m_Width == ui::NODE_WIDTH);
		CHECK(doc->Undo()); // the two flag edits
		now = editor::ReadNodeSettings(doc->View().m_Nodes[node]);
		CHECK((now.m_ShowThumbnail && !now.m_IsBypassed));
	}
}

#include "Reflect/Registry.h"
#include "Render/Cull.h"
#include "Render/Lights.h"
#include "Render/RenderReflection.h"
#include "UI/Inspector.h"

TEST_CASE("EditorNodeSettingsTypeTableIsGenerated")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	editor::NodeSettingsInspector inspector;
	REQUIRE(editor::BindNodeSettingsInspector(inspector, registry));
	CHECK(editor::IsReflectionAvailable(inspector));
	const reflect::TypeInfo* type = reflect::FindType(registry, "editor::NodeSettings");
	REQUIRE(type != nullptr);
	CHECK(type->m_FieldCount == 5);
	const reflect::FieldInfo* width = reflect::FindField(*type, "m_Width");
	REQUIRE(width != nullptr);
	const reflect::Attribute* minAttribute = reflect::FindAttribute(width->m_Attributes, width->m_AttributeCount, "min");

	REQUIRE(minAttribute != nullptr);
	CHECK(std::string(minAttribute->m_Value) == "160.0f");
	CHECK(reflect::FindAttribute(width->m_Attributes, width->m_AttributeCount, "ui.drag") != nullptr);
}

// No process-wide registry: two applications (or two tests) in one process each own one and both inspectors work.
TEST_CASE("EditorInspectorsBindToIndependentRegistries")
{
	reflect::Registry first = reflect::MakeRegistry();
	reflect::Registry second = reflect::MakeRegistry();
	std::string errors;
	editor::RegisterEditorReflection(first);
	REQUIRE(reflect::FinalizeRegistry(first, &errors));
	editor::RegisterEditorReflection(second);
	REQUIRE(reflect::FinalizeRegistry(second, &errors));
	editor::NodeSettingsInspector firstInspector;
	editor::NodeSettingsInspector secondInspector;
	REQUIRE(editor::BindNodeSettingsInspector(firstInspector, first));
	REQUIRE(editor::BindNodeSettingsInspector(secondInspector, second));
	CHECK(firstInspector.m_Type == reflect::FindType(first, "editor::NodeSettings"));
	CHECK(secondInspector.m_Type == reflect::FindType(second, "editor::NodeSettings"));
	// An unbound inspector draws nothing and reports no reflection.
	editor::NodeSettingsInspector unbound;
	CHECK(!editor::IsReflectionAvailable(unbound));
}

// The generic inspector (UI/Inspector.h) builds its rows from the type tables: a different reflected type gives different
// rows with no inspector code, statistics are read-only, and an edit is a byte record that applies and undoes.
TEST_CASE("InspectorRowsFollowTheReflectedFields")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	render::RegisterRenderReflection(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));

	const reflect::TypeInfo* nodeType = reflect::FindType(registry, "editor::NodeSettings");
	REQUIRE(nodeType != nullptr);
	std::vector<ui::InspectorRow> rows;
	ui::BuildInspectorRows(*nodeType, rows);
	REQUIRE(rows.size() == 5);

	for (u32 i = 0; i < 4; ++i)
	{
		CHECK(rows[i].m_Widget == ui::InspectorWidget::CHECKBOX);
	}

	CHECK(rows[0].m_Label == "Show Thumbnail");
	CHECK(rows[4].m_Widget == ui::InspectorWidget::DRAG_FLOAT);
	CHECK((rows[4].m_FieldPath == "m_Width" && rows[4].m_Minimum == 160.0 && rows[4].m_Maximum == 480.0));

	CHECK(!rows[4].m_Tooltip.empty());

	// Another type gives other rows without any inspector code for it.
	const reflect::TypeInfo* shadowType = reflect::FindType(registry, "render::ShadowSettings");
	REQUIRE(shadowType != nullptr);
	ui::BuildInspectorRows(*shadowType, rows);
	REQUIRE(rows.size() == 5);
	CHECK(rows[0].m_Widget == ui::InspectorWidget::CHECKBOX);
	CHECK((rows[1].m_Widget == ui::InspectorWidget::DRAG_INT && rows[1].m_Minimum == 64.0 && rows[1].m_Maximum == 8192.0));

	CHECK(rows[2].m_Widget == ui::InspectorWidget::DRAG_FLOAT);

	// A statistics struct is read-only.
	const reflect::TypeInfo* statsType = reflect::FindType(registry, "render::FrameStats");
	REQUIRE(statsType != nullptr);
	ui::BuildInspectorRows(*statsType, rows);
	REQUIRE(rows.size() == statsType->m_FieldCount);

	for (const ui::InspectorRow& row : rows)
	{
		CHECK(row.m_IsReadOnly);
	}

	// An edit is bytes: apply forward, undo backward.
	editor::NodeSettings settings;
	ui::FieldEdit edit;
	edit.m_TypeId = nodeType->m_Id;
	edit.m_FieldPath = "m_Width";
	edit.m_Offset = reflect::FindField(*nodeType, "m_Width")->m_Offset;
	const f32 oldWidth = settings.m_Width;
	const f32 newWidth = 300.0f;
	edit.m_OldBytes.assign(reinterpret_cast<const u8*>(&oldWidth), reinterpret_cast<const u8*>(&oldWidth) + sizeof oldWidth);

	edit.m_NewBytes.assign(reinterpret_cast<const u8*>(&newWidth), reinterpret_cast<const u8*>(&newWidth) + sizeof newWidth);

	ui::ApplyFieldEdit(&settings, edit, true);
	CHECK(settings.m_Width == newWidth);
	ui::ApplyFieldEdit(&settings, edit, false);
	CHECK(settings.m_Width == oldWidth);
}

// Settings are reflected structs saved as versioned JSON: save, load, save gives identical bytes; a file with an extra
// and a missing field still loads; a broken file is rejected and leaves the settings alone.
TEST_CASE("EditorSettingsRoundTripAndTolerateChangedFiles")
{
	reflect::Registry registry = reflect::MakeRegistry();
	editor::RegisterEditorReflection(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));

	editor::UserSettings settings;
	settings.m_ShowGrid = false;
	settings.m_ShowOverlays = false;
	const std::string first = editor::WriteSettingsText(registry, settings);
	REQUIRE(!first.empty());
	editor::UserSettings loaded;
	REQUIRE(editor::ReadSettingsText(registry, first, loaded, nullptr));
	CHECK((!loaded.m_ShowGrid && loaded.m_ShowMinimap && !loaded.m_ShowOverlays));
	CHECK(editor::WriteSettingsText(registry, loaded) == first);

	// An older or newer build: an unknown field is skipped, a missing field keeps its default.
	editor::UserSettings fromOtherBuild;
	const std::string otherText =
		"{\"m_Version\": 7, \"m_Future\": [1, 2], \"m_Settings\": {\"m_ShowMinimap\": false, \"m_Unknown\": true}}";
	REQUIRE(editor::ReadSettingsText(registry, otherText, fromOtherBuild, nullptr));
	CHECK((fromOtherBuild.m_ShowGrid && !fromOtherBuild.m_ShowMinimap && fromOtherBuild.m_ShowOverlays));

	// A broken file is an error and changes nothing.
	editor::UserSettings untouched;
	std::string readError;
	CHECK(!editor::ReadSettingsText(registry, "{\"m_Settings\": ", untouched, &readError));
	CHECK((!readError.empty() && untouched.m_ShowGrid));

	// The settings go into the workspace and come back from it.
	editor::Workspace workspace;
	editor::ApplyUserSettings(settings, workspace);
	CHECK(!workspace.m_CanvasOptions.m_ShowGrid);
	CHECK(workspace.m_CanvasOptions.m_ShowMinimap);
	CHECK(!workspace.m_CanvasOptions.m_ShowOverlays);
	CHECK(editor::ReadUserSettings(workspace).m_ShowGrid == settings.m_ShowGrid);
}

#include "Editor/MaterialDocument.h"

TEST_CASE("EditorMaterialSceneCompilesAndShowsThumbnails")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::IDocument> doc = editor::MakeScene("pbr");
	REQUIRE(doc != nullptr);
	doc->Update();
	const editor::MaterialResult* material = doc->Material();
	REQUIRE(material != nullptr);
	CHECK((material->m_IsOk && material->m_ErrorCount == 0 && material->m_Version == 1));
	CHECK(material->m_Hlsl.find("EvaluateMaterial") != std::string::npos);
	CHECK((material->m_InstructionCount > 5 && !material->m_Parameters.empty()));
	// the copper tint (0.85, 0.45, 0.23 linear) mixed into a checker: red above blue
	CHECK(material->m_BaseColor[0] > material->m_BaseColor[2]);
	const ui::GraphView view = doc->View();
	u32 thumbnailCount = 0;
	u32 sphereCount = 0;

	for (const ui::NodeRow& n : view.m_Nodes)
	{
		thumbnailCount += n.m_PreviewPixels != nullptr ? 1u : 0u;
		sphereCount += (n.m_Flags & ui::NODE_PREVIEW_SPHERE) != 0 ? 1u : 0u;
		CHECK((n.m_Flags & ui::NODE_ERROR) == 0);
	}

	CHECK(thumbnailCount >= 5); // every value-producing node has a swatch
	CHECK(sphereCount == 1); // the surface node shows a sphere
}

TEST_CASE("EditorMaterialEditsRecompileAndOnlyDirtyThumbnailsAreEvaluated")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::IDocument> doc = editor::MakeScene("pbr");
	REQUIRE(doc != nullptr);
	doc->Update();
	const u64 version = doc->Material()->m_Version;
	const f32 redBefore = doc->Material()->m_BaseColor[0];
	// Edit the tint colour input of the RGB node (view index 2): the value edit goes through the document.
	const ui::GraphView view = doc->View();
	const u32 tintColorSocket = view.m_Nodes[2].m_FirstSocket + view.m_Nodes[2].m_OutputCount;
	doc->SetSocketColor(tintColorSocket, { 0.125f, 0.251f, 0.376f, 1.0f });
	doc->Update();
	// A value edit changes the parameter block, not the shader text: the version stays (the renderer keeps its pipeline).
	CHECK(doc->Material()->m_Version == version);
	CHECK(doc->Material()->m_BaseColor[0] < redBefore);
	doc->Update();
	CHECK(doc->Material()->m_Version == version);
	// Undo through the timeline restores the colour and recompiles.
	CHECK(doc->Undo());
	doc->Update();
	CHECK(doc->Material()->m_BaseColor[0] == redBefore);
	// Moving a node changes no content: the thumbnails come from the cache (the document counts evaluations).
	auto* material = dynamic_cast<editor::MaterialDocument*>(doc.get());
	REQUIRE(material != nullptr);
	const u32 moved[1] = { 0 };
	doc->MoveSelection(moved, {}, { 10.0f, 0.0f });
	doc->Update();
	CHECK(material->LastThumbnailEvaluations() == 0);
}

TEST_CASE("EditorMaterialDiagnosticsShowOnTheOffendingNode")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::IDocument> doc = editor::MakeScene("pbr_error");
	REQUIRE(doc != nullptr);
	doc->Update();
	CHECK(!doc->Material()->m_IsOk);
	CHECK(doc->Material()->m_ErrorCount >= 1);
	const ui::GraphView view = doc->View();
	u32 flagged = 0;

	for (u32 i = 0; i < view.m_Nodes.size(); ++i)
	{
		if (view.m_Nodes[i].m_Flags & ui::NODE_ERROR)
		{
			++flagged;
			CHECK(doc->NodeDiagnostic(i) != nullptr);
			// the unlinked surface input
			CHECK(std::string(view.m_Nodes[i].m_Title) == "MaterialOutput");
		}
	}

	CHECK(flagged == 1);
	// Connecting the surface fixes it.
	const u32 surfaceNode = 6;
	const u32 outputNode = 7;
	const u32 from = view.m_Nodes[surfaceNode].m_FirstSocket;
	const u32 to = view.m_Nodes[outputNode].m_FirstSocket + view.m_Nodes[outputNode].m_OutputCount;
	CHECK(doc->Connect(from, to));
	doc->Update();
	CHECK((doc->Material()->m_IsOk && doc->Material()->m_ErrorCount == 0));
}

TEST_CASE("EditorMaterialRefusesIncompatibleSocketTypes")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	std::unique_ptr<editor::IDocument> doc = editor::MakeScene("pbr");
	REQUIRE(doc != nullptr);
	const ui::GraphView view = doc->View();
	const u32 uvOutput = view.m_Nodes[0].m_FirstSocket; // TextureCoordinate.uv (vec2)
	// specular_roughness (float)
	const u32 roughnessInput = view.m_Nodes[6].m_FirstSocket + view.m_Nodes[6].m_OutputCount + 2;
	// vec2 may not feed a float: engine::graph refuses with the material type rules
	CHECK(!doc->Connect(uvOutput, roughnessInput));
}

TEST_CASE("EditorMaterialXExportImportReplacesTheDocument")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	editor::Workspace workspace;
	editor::LoadScene(workspace, "pbr");
	REQUIRE(editor::CanExportMaterialX(workspace));
	const material::MaterialDescription before = static_cast<editor::MaterialDocument&>(*workspace.m_Document).Describe();

	std::string text;
	REQUIRE(editor::ExportMaterialXText(workspace, text));
	CHECK(text.find("<open_pbr_surface") != std::string::npos);

	// Import into a different document: the graph, values and positions come back and the material compiles.
	editor::LoadScene(workspace, "empty");
	CHECK(!editor::CanExportMaterialX(workspace));
	std::string refused;
	CHECK(!editor::ExportMaterialXText(workspace, refused));
	REQUIRE(editor::ImportMaterialXText(workspace, text, "test"));
	REQUIRE(editor::CanExportMaterialX(workspace));
	workspace.m_Document->Update();
	const editor::MaterialResult* result = workspace.m_Document->Material();
	CHECK((result && result->m_IsOk && result->m_BaseColor[0] > result->m_BaseColor[2]));
	const material::MaterialDescription after = static_cast<editor::MaterialDocument&>(*workspace.m_Document).Describe();

	std::string difference;
	CHECK_MESSAGE(material::AreEquivalent(before, after, editor::MaterialCatalogue(), 1e-5f, &difference), difference.c_str());

	// xpos is stored divided by 200
	CHECK(std::fabs(after.m_Nodes[6].m_Position.x - before.m_Nodes[6].m_Position.x) < 0.01f);

	// A file that is not MaterialX leaves the document alone and logs an error.
	const editor::IDocument* current = workspace.m_Document.get();
	CHECK((!editor::ImportMaterialXText(workspace, "<html/>", "bad") &&
		workspace.m_Document.get() == current));

	CHECK(workspace.m_Log.back().m_Level == editor::LogLevel::ERR);
}

TEST_CASE("BundledExamplePathFollowsTheExampleFolder")
{
	editor::Workspace workspace;
	// The default folder is relative to the working folder; the host sets the one beside the executable.
	CHECK(editor::BundledExamplePath(workspace, "a.mtlx") == "Examples/a.mtlx");
	workspace.m_Options.m_ExampleFolder = "/opt/app/Examples/";
	CHECK(editor::BundledExamplePath(workspace, "a.mtlx") == "/opt/app/Examples/a.mtlx");
}
