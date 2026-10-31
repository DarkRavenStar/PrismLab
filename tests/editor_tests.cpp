// tests/editor_tests.cpp
// Editor logic without a window: catalogue lookup and search, MockDocument edits with undo, demo scene integrity.
#include <string>
#include <vector>

#include <editor/catalogue.h>
#include <editor/document.h>
#include <test/test.h>
#include <ui/canvas.h>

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
        if (!ui::SocketsCompatible(view.m_Sockets[link.m_FromSocket].m_Type, view.m_Sockets[link.m_ToSocket].m_Type))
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
    TEST_REQUIRE(noise != ui::NONE);
    TEST_CHECK(editor::KindMatches(kinds[noise], "noise"));
    TEST_CHECK(editor::KindMatches(kinds[noise], "TEXTURE"));  // category, case-insensitive
    TEST_CHECK(!editor::KindMatches(kinds[noise], "shader"));
    TEST_CHECK(editor::ContainsNoCase("Principled BSDF", "bsdf"));
    TEST_CHECK(editor::ContainsNoCase("anything", ""));
    TEST_CHECK(editor::FindKind("No Such Node") == ui::NONE);
}

TEST_CASE(EditorCatalogueLinkFilter)
{
    const std::vector<editor::NodeKind>& kinds = editor::Catalogue();
    const u32 output = editor::FindKind("Material Output");
    const u32 coord = editor::FindKind("Texture Coordinate");
    TEST_REQUIRE(output != ui::NONE && coord != ui::NONE);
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
    TEST_CHECK(count == 4);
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
    bool seen[static_cast<u32>(ui::SocketType::COUNT)] = {};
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
    const ui::Vec2 before = doc->View().m_Nodes[0].m_Pos;
    const u32 moved[1] = { 0 };
    doc->MoveSelection(moved, {}, { 10.0f, -5.0f });
    const ui::Vec2 expected = before + ui::Vec2{ 10.0f, -5.0f };
    TEST_CHECK(doc->View().m_Nodes[0].m_Pos == expected);
    const size_t frames = doc->View().m_Frames.size();
    std::vector<u8> select(doc->View().m_Nodes.size(), 0);
    select[1] = 1;
    select[2] = 1;
    doc->WrapInFrame(select, "Group");
    TEST_CHECK(doc->View().m_Frames.size() == frames + 1);
    TEST_CHECK(std::string(doc->View().m_Frames.back().m_Title) == "Group");
    doc->ToggleFlag(select, ui::NODE_BYPASSED);
    TEST_CHECK(
        (doc->View().m_Nodes[1].m_Flags & ui::NODE_BYPASSED) !=
        (editor::MakeScene("showcase")->View().m_Nodes[1].m_Flags & ui::NODE_BYPASSED)
    );
    doc->Undo();
    doc->Undo();
    doc->Undo();
    TEST_CHECK(doc->View().m_Nodes[0].m_Pos == before);
    TEST_CHECK(doc->View().m_Frames.size() == frames);
}
