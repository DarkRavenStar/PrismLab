// tests/editor_tests.cpp
// Editor logic without a window: catalogue lookup and search, MockDocument edits with undo, demo scene integrity.
#include <string>
#include <vector>

#include <editor/catalogue.h>
#include <editor/document.h>
#include <editor/graph_document.h>
#include <editor/inspector_reflect.h>
#include <test/TestFramework.h>
#include <ui/Canvas.h>

namespace
{
    // Every link joins an output to an input with compatible types, and every socket index is in range.
bool SceneIsConsistent(const ui::GraphView& view)
{
    for (const ui::LinkRow& link : view.m_Links)
    {
        if (link.m_FromSocket >= view.m_Sockets.size() || link.m_ToSocket >= view.m_Sockets.size())
        {
            return false;
        }
        if (!ui::AreSocketsCompatible(view.m_Sockets[link.m_FromSocket].m_Type, view.m_Sockets[link.m_ToSocket].m_Type))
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
}  // namespace

TEST_CASE(EditorCatalogueLookupAndSearch)
{
    const std::vector<editor::NodeKind>& kinds = editor::Catalogue();
    TEST_CHECK(kinds.size() >= 25);
    const u32 noise = editor::FindKind("Noise Texture");
    TEST_REQUIRE(noise != ui::INVALID_INDEX);
    TEST_CHECK(editor::KindMatches(kinds[noise], "noise"));
    TEST_CHECK(editor::KindMatches(kinds[noise], "TEXTURE"));  // category, case-insensitive
    TEST_CHECK(!editor::KindMatches(kinds[noise], "shader"));
    TEST_CHECK(editor::ContainsNoCase("Principled BSDF", "bsdf"));
    TEST_CHECK(editor::ContainsNoCase("anything", ""));
    TEST_CHECK(editor::FindKind("No Such Node") == ui::INVALID_INDEX);
}

TEST_CASE(EditorCatalogueLinkFilter)
{
    const std::vector<editor::NodeKind>& kinds = editor::Catalogue();
    const u32 output = editor::FindKind("Material Output");
    const u32 coord = editor::FindKind("Texture Coordinate");
    TEST_REQUIRE(output != ui::INVALID_INDEX && coord != ui::INVALID_INDEX);
    // A shader output can end on the material output (it has Shader inputs) but not on a texture coordinate (no inputs).
    TEST_CHECK(editor::KindAcceptsLink(kinds[output], ui::SocketType::SHADER, true));
    TEST_CHECK(!editor::KindAcceptsLink(kinds[coord], ui::SocketType::SHADER, true));
    // A dragged input needs a node with a compatible output.
    TEST_CHECK(editor::KindAcceptsLink(kinds[coord], ui::SocketType::VECTOR, false));
    TEST_CHECK(!editor::KindAcceptsLink(kinds[output], ui::SocketType::VECTOR, false));
}

TEST_CASE(EditorDemoScenesAreConsistent)
{
    u32 count = 0;
    const char* const* names = editor::SceneNames(count);
    TEST_CHECK(count >= 4);
    for (u32 i = 0; i < count; ++i)
    {
        std::unique_ptr<editor::IDocument> doc = editor::MakeScene(names[i]);
        TEST_REQUIRE(doc != nullptr);
        TEST_CHECK(SceneIsConsistent(doc->View()));
        TEST_CHECK(!doc->CanUndo());  // scene building leaves no undo history
    }
    TEST_CHECK(editor::MakeScene("nonsense") == nullptr);
}

TEST_CASE(EditorStressSceneHasTwoHundredNodes)
{
    std::unique_ptr<editor::IDocument> doc = editor::MakeScene("stress");
    TEST_REQUIRE(doc != nullptr);
    const ui::GraphView view = doc->View();
    TEST_CHECK(view.m_Nodes.size() == 200);
    TEST_CHECK(view.m_Frames.size() == 6);
    TEST_CHECK(view.m_Links.size() > 150);
    // all socket types appear
    bool seen[static_cast<u32>(ui::SocketType::STRING_COUNT)] = {};
    for (const ui::SocketRow& s : view.m_Sockets)
    {
        seen[static_cast<u32>(s.m_Type)] = true;
    }
    for (u32 t = 0; t < static_cast<u32>(ui::SocketType::UNKNOWN); ++t)
    {
        TEST_CHECK(seen[t]);
    }
}

TEST_CASE(EditorMockDocumentConnectDeleteUndo)
{
    std::unique_ptr<editor::IDocument> doc = editor::MakeScene("empty");
    TEST_REQUIRE(doc != nullptr);
    const u32 coord = doc->AddNode(editor::FindKind("Texture Coordinate"), { 0.0f, 0.0f });
    const u32 noise = doc->AddNode(editor::FindKind("Noise Texture"), { 400.0f, 0.0f });
    ui::GraphView view = doc->View();
    TEST_REQUIRE(view.m_Nodes.size() == 2);
    const u32 uv = view.m_Nodes[coord].m_FirstSocket;  // output 0: UV (vector)
    const u32 vectorIn = view.m_Nodes[noise].m_FirstSocket + view.m_Nodes[noise].m_OutputCount;  // input 0: Vector
    TEST_CHECK(doc->Connect(uv, vectorIn));
    TEST_CHECK(doc->View().m_Links.size() == 1);
    TEST_CHECK(doc->Connect(uv, vectorIn));  // replaces the link feeding the input, never duplicates
    TEST_CHECK(doc->View().m_Links.size() == 1);
    const u32 scale = vectorIn + 1;  // Float input: a vector output may not feed it
    TEST_CHECK(!doc->Connect(uv, scale));

    // Delete the first node: its socket block disappears, the link with it, the remaining node is re-based.
    const u8 selected[2] = { 1, 0 };
    doc->DeleteSelection(selected, {});
    view = doc->View();
    TEST_CHECK(view.m_Nodes.size() == 1);
    TEST_CHECK(view.m_Links.empty());
    TEST_CHECK(view.m_Nodes[0].m_FirstSocket == 0);
    TEST_CHECK(SceneIsConsistent(view));

    // Undo restores both nodes and the link; redo deletes again.
    TEST_CHECK(doc->CanUndo());
    TEST_CHECK(doc->Undo());
    view = doc->View();
    TEST_CHECK(view.m_Nodes.size() == 2 && view.m_Links.size() == 1);
    TEST_CHECK(doc->CanRedo());
    TEST_CHECK(doc->Redo());
    TEST_CHECK(doc->View().m_Nodes.size() == 1);
}

TEST_CASE(EditorMockDocumentValueEditsCoalesce)
{
    std::unique_ptr<editor::IDocument> doc = editor::MakeScene("empty");
    const u32 node = doc->AddNode(editor::FindKind("Math"), { 0.0f, 0.0f });
    const ui::NodeRow row = doc->View().m_Nodes[node];
    const u32 inputA = row.m_FirstSocket + row.m_OutputCount;
    for (u32 i = 1; i <= 10; ++i)  // a drag of a value is many calls but one undo step
    {
        doc->SetSocketValue(inputA, 0.1f * static_cast<f32>(i));
    }
    TEST_CHECK(doc->Undo());  // reverts the value edit only
    TEST_CHECK(doc->View().m_Nodes.size() == 1);
    TEST_CHECK(doc->View().m_Sockets[inputA].m_Value == 0.5f);  // the default
    TEST_CHECK(doc->Undo());  // reverts the add
    TEST_CHECK(doc->View().m_Nodes.empty());
    TEST_CHECK(!doc->CanUndo());
}

TEST_CASE(EditorMockDocumentMoveFrameAndFlags)
{
    std::unique_ptr<editor::IDocument> doc = editor::MakeScene("showcase");
    const ui::Vec2 before = doc->View().m_Nodes[0].m_Position;
    const u32 moved[1] = { 0 };
    doc->MoveSelection(moved, {}, { 10.0f, -5.0f });
    const ui::Vec2 expected = before + ui::Vec2{ 10.0f, -5.0f };
    TEST_CHECK(doc->View().m_Nodes[0].m_Position == expected);
    const size_t frames = doc->View().m_Frames.size();
    std::vector<u8> select(doc->View().m_Nodes.size(), 0);
    select[1] = 1;
    select[2] = 1;
    doc->WrapInFrame(select, "Group");
    TEST_CHECK(doc->View().m_Frames.size() == frames + 1);
    TEST_CHECK(std::string(doc->View().m_Frames.back().m_Title) == "Group");
    doc->ToggleFlag(select, ui::NODE_BYPASSED);
    TEST_CHECK
    (
        (doc->View().m_Nodes[1].m_Flags & ui::NODE_BYPASSED) !=
        (editor::MakeScene("showcase")->View().m_Nodes[1].m_Flags & ui::NODE_BYPASSED)
    );
    doc->Undo();
    doc->Undo();
    doc->Undo();
    TEST_CHECK(doc->View().m_Nodes[0].m_Position == before);
    TEST_CHECK(doc->View().m_Frames.size() == frames);
}

TEST_CASE(EditorGraphBackendMatchesMockBackend)
{
    u32 count = 0;
    const char* const* names = editor::SceneNames(count);
    for (u32 i = 0; i < count; ++i)
    {
        std::unique_ptr<editor::IDocument> mock = editor::MakeSceneWithBackend(names[i], false);
        std::unique_ptr<editor::IDocument> backed = editor::MakeSceneWithBackend(names[i], true);
        TEST_REQUIRE(mock && backed);
        const ui::GraphView a = mock->View();
        const ui::GraphView b = backed->View();
        TEST_CHECK(a.m_Nodes.size() == b.m_Nodes.size());
        TEST_CHECK(a.m_Sockets.size() == b.m_Sockets.size());
        TEST_CHECK(a.m_Links.size() == b.m_Links.size());
        TEST_CHECK(a.m_Frames.size() == b.m_Frames.size());
        bool same = a.m_Nodes.size() == b.m_Nodes.size() && a.m_Links.size() == b.m_Links.size();
        for (std::size_t n = 0; same && n < a.m_Nodes.size(); ++n)
        {
            same = a.m_Nodes[n].m_Position == b.m_Nodes[n].m_Position &&
                   a.m_Nodes[n].m_FirstSocket == b.m_Nodes[n].m_FirstSocket &&
                   a.m_Nodes[n].m_OutputCount == b.m_Nodes[n].m_OutputCount &&
                   a.m_Nodes[n].m_InputCount == b.m_Nodes[n].m_InputCount;
        }
        for (std::size_t l = 0; same && l < a.m_Links.size(); ++l)
        {
            // link order may differ (the graph lists links by slot); compare as a set
            bool found = false;
            for (const ui::LinkRow& other : b.m_Links)
            {
                found = found || (other.m_FromSocket == a.m_Links[l].m_FromSocket &&
                                  other.m_ToSocket == a.m_Links[l].m_ToSocket);
            }
            same = found;
        }
        TEST_CHECK(same);
    }
}

TEST_CASE(EditorGraphDocumentRejectsCyclesAndKeepsTheEngineGraphInStep)
{
    editor::GraphDocument doc("test");
    const u32 math = editor::FindKind("Math");
    const u32 a = doc.AddNode(math, { 0.0f, 0.0f });
    const u32 b = doc.AddNode(math, { 300.0f, 0.0f });
    ui::GraphView view = doc.View();
    const u32 aOut = view.m_Nodes[a].m_FirstSocket;
    const u32 aIn = aOut + view.m_Nodes[a].m_OutputCount;
    const u32 bOut = view.m_Nodes[b].m_FirstSocket;
    const u32 bIn = bOut + view.m_Nodes[b].m_OutputCount;
    TEST_CHECK(doc.Connect(aOut, bIn));
    TEST_CHECK(!doc.Connect(bOut, aIn));  // closes a cycle: engine::graph refuses it
    TEST_CHECK(doc.View().m_Links.size() == 1);
    TEST_CHECK(graph::NodeCount(doc.Graph()) == 2 && graph::LinkCount(doc.Graph()) == 1);
    // Undo goes through the engine graph's command stack: the link, then the nodes disappear and come back.
    TEST_CHECK(doc.Undo());  // connect
    TEST_CHECK(graph::LinkCount(doc.Graph()) == 0);
    TEST_CHECK(doc.Undo());  // second add
    TEST_CHECK(graph::NodeCount(doc.Graph()) == 1);
    TEST_CHECK(doc.Redo() && doc.Redo());
    TEST_CHECK(graph::NodeCount(doc.Graph()) == 2 && graph::LinkCount(doc.Graph()) == 1);
    TEST_CHECK(doc.View().m_Links.size() == 1);
}

TEST_CASE(EditorGraphDocumentMixedUndoOrder)
{
    editor::GraphDocument doc("test");
    const u32 n = doc.AddNode(editor::FindKind("Mix Color"), { 10.0f, 20.0f });
    const u32 moved[1] = { n };
    doc.MoveSelection(moved, {}, { 5.0f, 5.0f });  // sidecar entry
    std::vector<u8> sel(1, 1);
    doc.ToggleFlag(sel, ui::NODE_BYPASSED);  // sidecar entry
    doc.DeleteSelection(sel, {});  // graph entry
    TEST_CHECK(doc.View().m_Nodes.empty());
    TEST_CHECK(doc.Undo());  // delete: the node returns with its position and flags
    TEST_REQUIRE(doc.View().m_Nodes.size() == 1);
    const ui::Vec2 expected{ 15.0f, 25.0f };
    TEST_CHECK(doc.View().m_Nodes[0].m_Position == expected);
    TEST_CHECK((doc.View().m_Nodes[0].m_Flags & ui::NODE_BYPASSED) != 0);
    TEST_CHECK(doc.Undo());  // bypass
    TEST_CHECK((doc.View().m_Nodes[0].m_Flags & ui::NODE_BYPASSED) == 0);
    TEST_CHECK(doc.Undo());  // move
    const ui::Vec2 original{ 10.0f, 20.0f };
    TEST_CHECK(doc.View().m_Nodes[0].m_Position == original);
    TEST_CHECK(doc.Undo());  // add
    TEST_CHECK(doc.View().m_Nodes.empty() && !doc.CanUndo());
}

TEST_CASE(EditorNodeSettingsApplyThroughTheDocumentWithUndo)
{
    for (const bool useGraph : { false, true })
    {
        std::unique_ptr<editor::IDocument> doc = editor::MakeSceneWithBackend("empty", useGraph);
        const u32 node = doc->AddNode(editor::FindKind("Mix Color"), { 0.0f, 0.0f });
        const std::vector<u8> selection(1, 1);
        const editor::NodeSettings before = editor::ReadNodeSettings(doc->View().m_Nodes[node]);
        TEST_CHECK(before.m_Thumbnail);  // Mix Color shows a thumbnail by default
        TEST_CHECK(before.m_Width == ui::NODE_WIDTH);
        editor::NodeSettings after = before;
        after.m_Thumbnail = false;
        after.m_Bypass = true;
        editor::ApplyNodeSettings(*doc, selection, node, before, after);
        editor::NodeSettings now = editor::ReadNodeSettings(doc->View().m_Nodes[node]);
        TEST_CHECK(!now.m_Thumbnail && now.m_Bypass);
        // a width drag is many calls but one undo step
        for (f32 w = 250.0f; w <= 300.0f; w += 10.0f)
        {
            doc->SetNodeWidth(node, w);
        }
        TEST_CHECK(editor::ReadNodeSettings(doc->View().m_Nodes[node]).m_Width == 300.0f);
        TEST_CHECK(doc->Undo());  // the resize
        TEST_CHECK(editor::ReadNodeSettings(doc->View().m_Nodes[node]).m_Width == ui::NODE_WIDTH);
        TEST_CHECK(doc->Undo() && doc->Undo());  // bypass, thumbnail
        now = editor::ReadNodeSettings(doc->View().m_Nodes[node]);
        TEST_CHECK(now.m_Thumbnail && !now.m_Bypass);
    }
}

#if defined(PRISMLAB_HAS_REFLECT)
#include <reflect/Registry.h>

TEST_CASE(EditorNodeSettingsTypeTableIsGenerated)
{
    TEST_REQUIRE(editor::RegisterEditorReflection());
    TEST_CHECK(editor::ReflectionAvailable());
    const reflect::TypeInfo* type = reflect::FindType(reflect::GlobalRegistry(), "editor::NodeSettings");
    TEST_REQUIRE(type != nullptr);
    TEST_CHECK(type->m_FieldCount == 5);
    const reflect::FieldInfo* width = reflect::FindField(*type, "m_Width");
    TEST_REQUIRE(width != nullptr);
    const reflect::Attribute* min = reflect::FindAttribute(width->m_Attributes, width->m_AttributeCount, "min");
    TEST_REQUIRE(min != nullptr);
    TEST_CHECK(std::string(min->m_Value) == "160.0f");
    TEST_CHECK(reflect::FindAttribute(width->m_Attributes, width->m_AttributeCount, "ui.drag") != nullptr);
}
#endif

#include <editor/material_document.h>

TEST_CASE(EditorMaterialSceneCompilesAndShowsThumbnails)
{
    if (!editor::MaterialSceneAvailable())
    {
        return;  // cross build without metagen output: no node catalogue
    }
    std::unique_ptr<editor::IDocument> doc = editor::MakeScene("pbr");
    TEST_REQUIRE(doc != nullptr);
    doc->Update();
    const editor::MaterialResult* m = doc->Material();
    TEST_REQUIRE(m != nullptr);
    TEST_CHECK(m->m_Ok && m->m_ErrorCount == 0 && m->m_Version == 1);
    TEST_CHECK(m->m_Hlsl.find("EvaluateMaterial") != std::string::npos);
    TEST_CHECK(m->m_InstructionCount > 5 && !m->m_Params.empty());
    // the copper tint (0.85, 0.45, 0.23 linear) mixed into a checker: red above blue
    TEST_CHECK(m->m_BaseColor[0] > m->m_BaseColor[2]);
    const ui::GraphView view = doc->View();
    u32 withThumb = 0;
    u32 spheres = 0;
    for (const ui::NodeRow& n : view.m_Nodes)
    {
        withThumb += n.m_PreviewPixels != nullptr ? 1u : 0u;
        spheres += (n.m_Flags & ui::NODE_PREVIEW_SPHERE) != 0 ? 1u : 0u;
        TEST_CHECK((n.m_Flags & ui::NODE_ERROR) == 0);
    }
    TEST_CHECK(withThumb >= 5);  // every value-producing node has a swatch
    TEST_CHECK(spheres == 1);  // the surface node shows a sphere
}

TEST_CASE(EditorMaterialEditsRecompileAndOnlyDirtyThumbnailsAreEvaluated)
{
    if (!editor::MaterialSceneAvailable())
    {
        return;
    }
    std::unique_ptr<editor::IDocument> doc = editor::MakeScene("pbr");
    TEST_REQUIRE(doc != nullptr);
    doc->Update();
    const u64 version = doc->Material()->m_Version;
    const f32 redBefore = doc->Material()->m_BaseColor[0];
    // Edit the tint colour input of the Rgb node (view index 2): the value edit goes through the document.
    const ui::GraphView view = doc->View();
    const u32 tintColorSocket = view.m_Nodes[2].m_FirstSocket + view.m_Nodes[2].m_OutputCount;
    doc->SetSocketColor(tintColorSocket, { 0.125f, 0.251f, 0.376f, 1.0f });
    doc->Update();
    // A value edit changes the parameter block, not the shader text: the version stays (the renderer keeps its pipeline).
    TEST_CHECK(doc->Material()->m_Version == version);
    TEST_CHECK(doc->Material()->m_BaseColor[0] < redBefore);
    doc->Update();
    TEST_CHECK(doc->Material()->m_Version == version);
    // Undo through the timeline restores the colour and recompiles.
    TEST_CHECK(doc->Undo());
    doc->Update();
    TEST_CHECK(doc->Material()->m_BaseColor[0] == redBefore);
    // Moving a node changes no content: the thumbnails come from the cache (the document counts evaluations).
    auto* material = dynamic_cast<editor::MaterialDocument*>(doc.get());
    TEST_REQUIRE(material != nullptr);
    const u32 moved[1] = { 0 };
    doc->MoveSelection(moved, {}, { 10.0f, 0.0f });
    doc->Update();
    TEST_CHECK(material->LastThumbnailEvaluations() == 0);
}

TEST_CASE(EditorMaterialDiagnosticsShowOnTheOffendingNode)
{
    if (!editor::MaterialSceneAvailable())
    {
        return;
    }
    std::unique_ptr<editor::IDocument> doc = editor::MakeScene("pbr_error");
    TEST_REQUIRE(doc != nullptr);
    doc->Update();
    TEST_CHECK(!doc->Material()->m_Ok);
    TEST_CHECK(doc->Material()->m_ErrorCount >= 1);
    const ui::GraphView view = doc->View();
    u32 flagged = 0;
    for (u32 i = 0; i < view.m_Nodes.size(); ++i)
    {
        if (view.m_Nodes[i].m_Flags & ui::NODE_ERROR)
        {
            ++flagged;
            TEST_CHECK(doc->NodeMessage(i) != nullptr);
            TEST_CHECK(std::string(view.m_Nodes[i].m_Title) == "MaterialOutput");  // the unlinked surface input
        }
    }
    TEST_CHECK(flagged == 1);
    // Connecting the surface fixes it.
    const u32 surfaceNode = 6;
    const u32 outputNode = 7;
    const u32 from = view.m_Nodes[surfaceNode].m_FirstSocket;
    const u32 to = view.m_Nodes[outputNode].m_FirstSocket + view.m_Nodes[outputNode].m_OutputCount;
    TEST_CHECK(doc->Connect(from, to));
    doc->Update();
    TEST_CHECK(doc->Material()->m_Ok && doc->Material()->m_ErrorCount == 0);
}

TEST_CASE(EditorMaterialRefusesIncompatibleSocketTypes)
{
    if (!editor::MaterialSceneAvailable())
    {
        return;
    }
    std::unique_ptr<editor::IDocument> doc = editor::MakeScene("pbr");
    TEST_REQUIRE(doc != nullptr);
    const ui::GraphView view = doc->View();
    const u32 uvOut = view.m_Nodes[0].m_FirstSocket;  // TextureCoordinate.uv (vec2)
    const u32 rough = view.m_Nodes[6].m_FirstSocket + view.m_Nodes[6].m_OutputCount + 2;  // specular_roughness (float)
    TEST_CHECK(!doc->Connect(uvOut, rough)
    );  // vec2 may not feed a float: engine::graph refuses with the material type rules
}
