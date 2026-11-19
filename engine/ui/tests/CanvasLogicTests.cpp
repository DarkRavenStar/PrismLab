// engine/ui/tests/CanvasLogicTests.cpp
// Canvas logic without a window: card layout, socket positions, hit tests, selection helpers, socket compatibility.
#include <test/TestFramework.h>
#include <ui/Canvas.h>
#include <ui/Theme.h>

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
                 std::span<const ui::FrameRow>(m_Frames),
                 {},
                 0 };
    }
};

    // Node 0: one output (socket 0). Node 1: two inputs (sockets 1, 2). Node 2: reroute (sockets 3 out, 4 in).
TinyGraph MakeTinyGraph()
{
    TinyGraph graph{};
    graph.m_Sockets[0] = { .m_Name = "Out", .m_Type = ui::SocketType::COLOR };
    graph.m_Sockets[1] = { .m_Name = "A", .m_Type = ui::SocketType::COLOR };
    graph.m_Sockets[2] = { .m_Name = "B", .m_Type = ui::SocketType::FLOAT };
    graph.m_Sockets[3] = { .m_Name = "", .m_Type = ui::SocketType::FLOAT };
    graph.m_Sockets[4] = { .m_Name = "", .m_Type = ui::SocketType::FLOAT };
    graph.m_Nodes[0] = { .m_Title = "SourceText",
                         .m_Position = { 0.0f, 0.0f },
                         .m_FirstSocket = 0,
                         .m_OutputCount = 1 };
    graph.m_Nodes[1] = { .m_Title = "Mix", .m_Position = { 400.0f, 0.0f }, .m_FirstSocket = 1, .m_InputCount = 2 };
    graph.m_Nodes[2] = { .m_Title = "",
                         .m_Flags = ui::NODE_REROUTE,
                         .m_Position = { 200.0f, 300.0f },
                         .m_FirstSocket = 3,
                         .m_OutputCount = 1,
                         .m_InputCount = 1 };
    graph.m_Links[0] = { .m_FromSocket = 0, .m_ToSocket = 1 };
    graph.m_Frames[0] = { .m_Title = "Frame", .m_Position = { -50.0f, -50.0f }, .m_Size = { 800.0f, 200.0f } };
    return graph;
}
}  // namespace

TEST_CASE(UiLayoutPlacesSocketsOnTheCardEdges)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    const ui::Rect& sourceRect = state.m_NodeLayouts[0].m_Rect;
    TEST_CHECK(sourceRect.max.x - sourceRect.min.x == ui::NODE_WIDTH);
    TEST_CHECK(state.m_SocketPositions[0].x == sourceRect.max.x);  // output on the right edge
    const ui::Rect& mixRect = state.m_NodeLayouts[1].m_Rect;
    TEST_CHECK(state.m_SocketPositions[1].x == mixRect.min.x);  // input on the left edge
    TEST_CHECK(state.m_SocketPositions[2].y - state.m_SocketPositions[1].y == ui::NODE_ROW_HEIGHT);
    TEST_CHECK(state.m_SocketOwnerNodes[2] == 1);
    const ui::Rect& rerouteRect = state.m_NodeLayouts[2].m_Rect;
    TEST_CHECK(rerouteRect.max.x - rerouteRect.min.x == ui::REROUTE_SIZE);
    TEST_CHECK(state.m_SocketPositions[3] == ui::RectCenter(rerouteRect));
}

TEST_CASE(UiLayoutTracksLinks)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    TEST_CHECK(state.m_IsSocketLinked[0] == 1 && state.m_IsSocketLinked[1] == 1);
    TEST_CHECK(state.m_IsSocketLinked[2] == 0);
    TEST_CHECK(state.m_SocketInputLinks[1] == 0);
    TEST_CHECK(state.m_SocketInputLinks[2] == ui::INVALID_INDEX);
}

TEST_CASE(UiHitTestNodeSocketFrame)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    TEST_CHECK(ui::HitTestNode(state, g.View(), { 100.0f, 10.0f }) == 0);
    TEST_CHECK(ui::HitTestNode(state, g.View(), { 500.0f, 10.0f }) == 1);
    TEST_CHECK(ui::HitTestNode(state, g.View(), { 300.0f, 250.0f }) == ui::INVALID_INDEX);
    const ui::Vec2 outputPosition = state.m_SocketPositions[0];
    TEST_CHECK(ui::HitTestSocket(state, g.View(), { outputPosition.x + 4.0f, outputPosition.y + 3.0f }, 10.0f) == 0);
    TEST_CHECK
    (
        ui::HitTestSocket(state, g.View(), { outputPosition.x + 40.0f, outputPosition.y }, 10.0f) == ui::INVALID_INDEX
    );
    TEST_CHECK(ui::HitTestFrameHeader(g.View(), { 100.0f, -40.0f }) == 0);
    TEST_CHECK(ui::HitTestFrameHeader(g.View(), { 100.0f, 100.0f }) == ui::INVALID_INDEX);
}

TEST_CASE(UiDragOffsetMovesOnlySelectedNodes)
{
    const TinyGraph g = MakeTinyGraph();
    ui::CanvasState state;
    ui::ComputeLayout(state, g.View());
    state.m_IsNodeSelected[0] = 1;
    state.m_DragType = ui::DragType::MOVE;
    state.m_DragDelta = { 30.0f, 12.0f };
    ui::ComputeLayout(state, g.View());
    TEST_CHECK(state.m_NodeLayouts[0].m_Rect.min == ui::Vec2(30.0f, 12.0f));
    TEST_CHECK(state.m_NodeLayouts[1].m_Rect.min == ui::Vec2(400.0f, 0.0f));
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
    state.m_ScreenSize = { 900.0f, 600.0f };
    ui::FitView(state, g.View(), false);
    const ui::Rect visible = ui::VisibleWorldRect(state.m_View, state.m_ScreenSize);
    TEST_CHECK(ui::ContainsRect(visible, state.m_Bounds));
}

TEST_CASE(UiSocketCompatibilityComesFromTheViewsTable)
{
    // Three type ids: 0 = A, 1 = B, 2 = C. The table allows only A -> B (besides each type with itself).
    const u8 table[9] = { 1, 1, 0, 0, 1, 0, 0, 0, 1 };
    TinyGraph graph = MakeTinyGraph();
    ui::GraphView view = graph.View();
    view.m_TypeCompatibility = std::span<const u8>(table);
    view.m_TypeCount = 3;
    TEST_CHECK(ui::AreTypeIdsCompatible(view, 0, 1));
    TEST_CHECK(!ui::AreTypeIdsCompatible(view, 1, 0));  // direction matters
    TEST_CHECK(!ui::AreTypeIdsCompatible(view, 0, 2));
    TEST_CHECK(ui::AreTypeIdsCompatible(view, 2, 2));
    TEST_CHECK(!ui::AreTypeIdsCompatible(view, 0, 7));  // an id outside the table is refused
    // Without a table only a type with itself connects, and an unset id never does.
    view.m_TypeCompatibility = {};
    view.m_TypeCount = 0;
    TEST_CHECK(ui::AreTypeIdsCompatible(view, 3, 3));
    TEST_CHECK(!ui::AreTypeIdsCompatible(view, 3, 4));
    TEST_CHECK(!ui::AreTypeIdsCompatible(view, ui::NO_TYPE_ID, ui::NO_TYPE_ID));
    // Sockets: the id is SocketRow::m_TypeId, or the numeric value of m_Type when it is not set.
    graph.m_Sockets[0].m_TypeId = 5;
    graph.m_Sockets[1].m_TypeId = 5;
    view = graph.View();
    TEST_CHECK(ui::CanConnectSockets(view, 0, 1));
    TEST_CHECK(!ui::CanConnectSockets(view, 0, 99));
}

TEST_CASE(UiPaletteSemantics)
{
    // Colours are packed ImU32 (R in the low byte): the accent is blue, the error is red.
    const u32 accent = ui::ThemeColor(ui::ColorRole::ACCENT);
    TEST_CHECK(((accent >> 16) & 0xffu) > (accent & 0xffu));
    const u32 error = ui::ThemeColor(ui::ColorRole::STATUS_ERROR);
    TEST_CHECK((error & 0xffu) > ((error >> 16) & 0xffu));
    TEST_CHECK(ui::PackColor({ 0x11 / 255.0f, 0x22 / 255.0f, 0x33 / 255.0f, 0x44 / 255.0f }) == 0x44332211u);
    TEST_CHECK(ui::SocketColor(ui::SocketType::FLOAT) != ui::SocketColor(ui::SocketType::VECTOR));
    TEST_CHECK
    (
        ui::MixColors(ui::PACKED_BLACK, ui::PACKED_WHITE, 0.5f) == ui::PackColor({ 0.502f, 0.502f, 0.502f, 1.0f })
    );
    TEST_CHECK
    (
        ui::ScaleBrightness(ui::PackColor({ 0.251f, 0.251f, 0.251f, 1.0f }), 2.0f) ==
        ui::PackColor({ 0.502f, 0.502f, 0.502f, 1.0f })
    );
}

TEST_CASE(UiContextsKeepTheirOwnFonts)
{
    // Two contexts hold different fonts and answer independently; the current one decides what the no-argument GetFonts returns.
    // The ImFont pointers are never dereferenced here, so distinct addresses stand in for loaded fonts.
    static int regularA = 0;
    static int regularB = 0;
    ui::Context contextA;
    ui::Context contextB;
    contextA.m_Fonts.m_Regular = reinterpret_cast<ImFont*>(&regularA);
    contextB.m_Fonts.m_Regular = reinterpret_cast<ImFont*>(&regularB);
    TEST_CHECK(ui::GetFonts(contextA).m_Regular != ui::GetFonts(contextB).m_Regular);
    ui::SetCurrentContext(&contextA);
    TEST_CHECK(&ui::GetCurrentContext() == &contextA);
    TEST_CHECK(ui::GetFonts().m_Regular == contextA.m_Fonts.m_Regular);
    ui::SetCurrentContext(&contextB);
    TEST_CHECK(ui::GetFonts().m_Regular == contextB.m_Fonts.m_Regular);
    ui::SetCurrentContext(nullptr);
    TEST_CHECK(&ui::GetCurrentContext() != &contextA && &ui::GetCurrentContext() != &contextB);
    ui::SetMsdfText(contextA, nullptr, nullptr, nullptr);
    TEST_CHECK(contextA.m_Fonts.m_MsdfRegular == nullptr);
}
