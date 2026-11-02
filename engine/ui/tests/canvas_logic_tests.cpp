// engine/ui/tests/canvas_logic_tests.cpp
// Canvas logic without a window: card layout, socket positions, hit tests, selection helpers, socket compatibility.
#include <test/test.h>
#include <ui/canvas.h>
#include <ui/theme.h>

namespace
{
struct TinyGraph
{
    ui::NodeRow m_Nodes[3];
    ui::SocketRow m_Sockets[5];
    ui::LinkRow m_Links[1];
    ui::FrameRow m_Frames[1];

    ui::GraphView View() const
    {
        return { std::span<const ui::NodeRow>(m_Nodes),
                 std::span<const ui::SocketRow>(m_Sockets),
                 std::span<const ui::LinkRow>(m_Links),
                 std::span<const ui::FrameRow>(m_Frames) };
    }
};

    // Node 0: one output (socket 0). Node 1: two inputs (sockets 1, 2). Node 2: reroute (sockets 3 out, 4 in).
TinyGraph MakeTinyGraph()
{
    TinyGraph g{};
    g.m_Sockets[0] = { .m_Name = "Out", .m_Type = ui::SocketType::COLOR };
    g.m_Sockets[1] = { .m_Name = "A", .m_Type = ui::SocketType::COLOR };
    g.m_Sockets[2] = { .m_Name = "B", .m_Type = ui::SocketType::FLOAT };
    g.m_Sockets[3] = { .m_Name = "", .m_Type = ui::SocketType::FLOAT };
    g.m_Sockets[4] = { .m_Name = "", .m_Type = ui::SocketType::FLOAT };
    g.m_Nodes[0] = { .m_Title = "Source", .m_Pos = { 0.0f, 0.0f }, .m_FirstSocket = 0, .m_OutputCount = 1 };
    g.m_Nodes[1] = { .m_Title = "Mix", .m_Pos = { 400.0f, 0.0f }, .m_FirstSocket = 1, .m_InputCount = 2 };
    g.m_Nodes[2] = { .m_Title = "",
                     .m_Flags = ui::NODE_REROUTE,
                     .m_Pos = { 200.0f, 300.0f },
                     .m_FirstSocket = 3,
                     .m_OutputCount = 1,
                     .m_InputCount = 1 };
    g.m_Links[0] = { .m_FromSocket = 0, .m_ToSocket = 1 };
    g.m_Frames[0] = { .m_Title = "Frame", .m_Pos = { -50.0f, -50.0f }, .m_Size = { 800.0f, 200.0f } };
    return g;
}
}  // namespace

TEST_CASE(UiLayoutPlacesSocketsOnTheCardEdges)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    const ui::Rect& r0 = state.m_NodeLayout[0].m_Rect;
    TEST_CHECK(r0.max.x - r0.min.x == ui::NODE_WIDTH);
    TEST_CHECK(state.m_SocketPos[0].x == r0.max.x);  // output on the right edge
    const ui::Rect& r1 = state.m_NodeLayout[1].m_Rect;
    TEST_CHECK(state.m_SocketPos[1].x == r1.min.x);  // input on the left edge
    TEST_CHECK(state.m_SocketPos[2].y - state.m_SocketPos[1].y == ui::NODE_ROW_HEIGHT);
    TEST_CHECK(state.m_SocketNode[2] == 1);
    const ui::Rect& rr = state.m_NodeLayout[2].m_Rect;
    TEST_CHECK(rr.max.x - rr.min.x == ui::REROUTE_SIZE);
    TEST_CHECK(state.m_SocketPos[3] == ui::RectCenter(rr));
}

TEST_CASE(UiLayoutTracksLinks)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    TEST_CHECK(state.m_SocketLinked[0] == 1 && state.m_SocketLinked[1] == 1);
    TEST_CHECK(state.m_SocketLinked[2] == 0);
    TEST_CHECK(state.m_SocketLink[1] == 0);
    TEST_CHECK(state.m_SocketLink[2] == ui::NONE);
}

TEST_CASE(UiHitTestNodeSocketFrame)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    TEST_CHECK(ui::HitTestNode(state, g.View(), { 100.0f, 10.0f }) == 0);
    TEST_CHECK(ui::HitTestNode(state, g.View(), { 500.0f, 10.0f }) == 1);
    TEST_CHECK(ui::HitTestNode(state, g.View(), { 300.0f, 250.0f }) == ui::NONE);
    const ui::Vec2 out = state.m_SocketPos[0];
    TEST_CHECK(ui::HitTestSocket(state, g.View(), { out.x + 4.0f, out.y + 3.0f }, 10.0f) == 0);
    TEST_CHECK(ui::HitTestSocket(state, g.View(), { out.x + 40.0f, out.y }, 10.0f) == ui::NONE);
    TEST_CHECK(ui::HitTestFrameHeader(g.View(), { 100.0f, -40.0f }) == 0);
    TEST_CHECK(ui::HitTestFrameHeader(g.View(), { 100.0f, 100.0f }) == ui::NONE);
}

TEST_CASE(UiDragOffsetMovesOnlySelectedNodes)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    state.m_NodeSelected[0] = 1;
    state.m_Mode = ui::DragMode::MOVE;
    state.m_DragDelta = { 30.0f, 12.0f };
    ui::ComputeLayout(state, g.View());
    TEST_CHECK(state.m_NodeLayout[0].m_Rect.min == ui::Vec2(30.0f, 12.0f));
    TEST_CHECK(state.m_NodeLayout[1].m_Rect.min == ui::Vec2(400.0f, 0.0f));
}

TEST_CASE(UiSelectionHelpers)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    TEST_CHECK(ui::SelectedNodeCount(state) == 0);
    ui::SelectAll(state, g.View());
    TEST_CHECK(ui::SelectedNodeCount(state) == 3);
    ui::ClearSelection(state);
    TEST_CHECK(ui::SelectedNodeCount(state) == 0);
}

TEST_CASE(UiFitViewContainsAllNodes)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    state.m_Size = { 900.0f, 600.0f };
    ui::FitView(state, g.View(), false);
    const ui::Rect visible = ui::VisibleWorldRect(state.m_View, state.m_Size);
    TEST_CHECK(ui::RectContainsRect(visible, state.m_Bounds));
}

TEST_CASE(UiSocketCompatibility)
{
    using ui::SocketType;
    TEST_CHECK(ui::SocketsCompatible(SocketType::COLOR, SocketType::COLOR));
    TEST_CHECK(ui::SocketsCompatible(SocketType::FLOAT, SocketType::COLOR));   // scalar broadcasts
    TEST_CHECK(ui::SocketsCompatible(SocketType::FLOAT, SocketType::INT));
    TEST_CHECK(ui::SocketsCompatible(SocketType::VECTOR, SocketType::COLOR));
    TEST_CHECK(ui::SocketsCompatible(SocketType::TEXTURE, SocketType::COLOR));
    TEST_CHECK(!ui::SocketsCompatible(SocketType::SHADER, SocketType::FLOAT));
    TEST_CHECK(!ui::SocketsCompatible(SocketType::COLOR, SocketType::FLOAT));
    TEST_CHECK(!ui::SocketsCompatible(SocketType::UNKNOWN, SocketType::UNKNOWN));
}

TEST_CASE(UiPaletteSemantics)
{
    // Colours are packed ImU32 (R in the low byte): the accent is blue, the error is red.
    const u32 accent = ui::Color(ui::UiColor::ACCENT);
    TEST_CHECK(((accent >> 16) & 0xffu) > (accent & 0xffu));
    const u32 error = ui::Color(ui::UiColor::STATUS_ERROR);
    TEST_CHECK((error & 0xffu) > ((error >> 16) & 0xffu));
    TEST_CHECK(ui::PackColor({ 0x11 / 255.0f, 0x22 / 255.0f, 0x33 / 255.0f, 0x44 / 255.0f }) == 0x44332211u);
    TEST_CHECK(ui::SocketColor(ui::SocketType::FLOAT) != ui::SocketColor(ui::SocketType::VECTOR));
    TEST_CHECK(ui::Mix(ui::PACKED_BLACK, ui::PACKED_WHITE, 0.5f) == ui::PackColor({ 0.502f, 0.502f, 0.502f, 1.0f }));
    TEST_CHECK
    (
        ui::Scale(ui::PackColor({ 0.251f, 0.251f, 0.251f, 1.0f }), 2.0f) ==
        ui::PackColor({ 0.502f, 0.502f, 0.502f, 1.0f })
    );
}
