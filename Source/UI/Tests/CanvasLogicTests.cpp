// Source/UI/Tests/CanvasLogicTests.cpp
// Canvas logic without a window: card layout, socket positions, hit tests, selection helpers, socket compatibility.

#include <cstring>

#include "doctest/doctest.h"

#include "UI/Canvas.h"
#include "UI/Theme.h"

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
			return
			{ .m_Nodes = std::span<const ui::NodeRow>(m_Nodes),
					 .m_Sockets = std::span<const ui::SocketRow>(m_Sockets),
					 .m_Links = std::span<const ui::LinkRow>(m_Links),
					 .m_Frames = std::span<const ui::FrameRow>(m_Frames),
					 .m_TypeCompatibility = {},
					 .m_TypeCount = 0,
					 .m_Revision = 0 };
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
		graph.m_Nodes[0] =
		{
			.m_Title = "SourceText",
			.m_Position = { .x = 0.0f, .y = 0.0f },
			.m_FirstSocket = 0,
			.m_OutputCount = 1,
		};

		graph.m_Nodes[1] =
		{
			.m_Title = "Mix",
			.m_Position = { .x = 400.0f, .y = 0.0f },
			.m_FirstSocket = 1,
			.m_InputCount = 2,
		};

		graph.m_Nodes[2] =
		{
			.m_Title = "",
			.m_Flags = ui::NODE_REROUTE,
			.m_Position = { .x = 200.0f, .y = 300.0f },
			.m_FirstSocket = 3,
			.m_OutputCount = 1,
			.m_InputCount = 1,
		};

		graph.m_Links[0] = { .m_FromSocket = 0, .m_ToSocket = 1 };
		graph.m_Frames[0] =
		{
			.m_Title = "Frame",
			.m_Position = { .x = -50.0f, .y = -50.0f },
			.m_Size = { .x = 800.0f, .y = 200.0f },
		};

		return graph;
	}
} // namespace

TEST_CASE("UiLayoutPlacesSocketsOnTheCardEdges")
{
	const TinyGraph g = MakeTinyGraph();
	ui::CanvasState state;
	ui::ComputeLayout(state, g.View());
	const ui::Rect& sourceRect = state.m_NodeLayouts[0].m_Rect;
	CHECK(sourceRect.max.x - sourceRect.min.x == ui::NODE_WIDTH);
	CHECK(state.m_SocketPositions[0].x == sourceRect.max.x); // output on the right edge
	const ui::Rect& mixRect = state.m_NodeLayouts[1].m_Rect;
	CHECK(state.m_SocketPositions[1].x == mixRect.min.x); // input on the left edge
	CHECK(state.m_SocketPositions[2].y - state.m_SocketPositions[1].y == ui::NODE_ROW_HEIGHT);
	CHECK(state.m_SocketOwnerNodes[2] == 1);
	const ui::Rect& rerouteRect = state.m_NodeLayouts[2].m_Rect;
	CHECK(rerouteRect.max.x - rerouteRect.min.x == ui::REROUTE_SIZE);
	CHECK(state.m_SocketPositions[3] == ui::RectCenter(rerouteRect));
}

TEST_CASE("UiLayoutTracksLinks")
{
	const TinyGraph g = MakeTinyGraph();
	ui::CanvasState state;
	ui::ComputeLayout(state, g.View());
	CHECK((state.m_IsSocketLinked[0] == 1 && state.m_IsSocketLinked[1] == 1));
	CHECK(state.m_IsSocketLinked[2] == 0);
	CHECK(state.m_SocketInputLinks[1] == 0);
	CHECK(state.m_SocketInputLinks[2] == ui::INVALID_INDEX);
}

TEST_CASE("UiLayoutIgnoresLinksWithAnEndNoCardOwns")
{
	TinyGraph g = MakeTinyGraph();
	g.m_Nodes[0].m_OutputCount = 0; // socket 0, one end of the link, now belongs to no card
	g.m_Nodes[2].m_FirstSocket = 100; // past the end of the sockets
	ui::CanvasState state;
	ui::ComputeLayout(state, g.View());
	CHECK(state.m_SocketOwnerNodes[0] == ui::INVALID_INDEX);
	CHECK(!ui::HasOwnedEnds(state, g.m_Links[0]));
	CHECK(state.m_SocketInputLinks[1] == ui::INVALID_INDEX);
	CHECK(state.m_IsSocketLinked[1] == 0);
	CHECK(ui::HasOwnedEnds(state, { .m_FromSocket = 1, .m_ToSocket = 2 }));
	CHECK(!ui::HasOwnedEnds(state, { .m_FromSocket = 1, .m_ToSocket = 99 }));
}

TEST_CASE("UiHitTestNodeSocketFrame")
{
	const TinyGraph g = MakeTinyGraph();
	ui::CanvasState state;
	ui::ComputeLayout(state, g.View());
	CHECK(ui::HitTestNode(state, g.View(), { 100.0f, 10.0f }) == 0);
	CHECK(ui::HitTestNode(state, g.View(), { 500.0f, 10.0f }) == 1);
	CHECK(ui::HitTestNode(state, g.View(), { 300.0f, 250.0f }) == ui::INVALID_INDEX);
	const ui::Vec2 outputPosition = state.m_SocketPositions[0];
	CHECK(ui::HitTestSocket(state, g.View(), { outputPosition.x + 4.0f, outputPosition.y + 3.0f }, 10.0f) == 0);

	CHECK(ui::HitTestSocket(state, g.View(), { outputPosition.x + 40.0f, outputPosition.y }, 10.0f) == ui::INVALID_INDEX);

	CHECK(ui::HitTestFrameHeader(g.View(), { 100.0f, -40.0f }) == 0);
	CHECK(ui::HitTestFrameHeader(g.View(), { 100.0f, 100.0f }) == ui::INVALID_INDEX);
}

TEST_CASE("UiAPinUnderAnotherCardIsNotHit")
{
	TinyGraph g = MakeTinyGraph();
	ui::CanvasState state;
	ui::ComputeLayout(state, g.View());
	const ui::Vec2 pin = state.m_SocketPositions[0]; // the output on the right edge of card 0
	g.m_Nodes[1].m_Position = { .x = pin.x - 100.0f, .y = pin.y - 60.0f }; // card 1 is above card 0 and covers it
	ui::ComputeLayout(state, g.View());
	REQUIRE(ui::HitTestNode(state, g.View(), pin) == 1);
	CHECK(ui::HitTestSocket(state, g.View(), pin, 10.0f) == ui::INVALID_INDEX);

	// The covering card's own pins answer, and so does a pin of the lower card beside it.
	CHECK(ui::HitTestSocket(state, g.View(), state.m_SocketPositions[1], 10.0f) == 1u);
	g.m_Nodes[1].m_Position = { .x = pin.x + 4.0f, .y = pin.y - 200.0f };
	ui::ComputeLayout(state, g.View());
	CHECK(ui::HitTestSocket(state, g.View(), pin, 3.0f) == 0u);
}

TEST_CASE("UiARerouteHalfPicksItsSocket")
{
	const TinyGraph g = MakeTinyGraph(); // the reroute's output is socket 3, its input socket 4
	ui::CanvasState state;
	ui::ComputeLayout(state, g.View());
	const ui::Vec2 center = state.m_SocketPositions[3];
	CHECK(ui::HitTestSocket(state, g.View(), center, 10.0f) == 3u);
	CHECK(ui::HitTestSocket(state, g.View(), { center.x + 4.0f, center.y }, 10.0f) == 3u);
	CHECK(ui::HitTestSocket(state, g.View(), { center.x - 4.0f, center.y }, 10.0f) == 4u);
	// A dragged link takes the side it can end on, whichever half it is over.
	CHECK(ui::LinkTargetSocket(state, g.View(), 3, 0) == 4u); // from an output
	CHECK(ui::LinkTargetSocket(state, g.View(), 4, 1) == 3u); // from an input
	CHECK(ui::LinkTargetSocket(state, g.View(), 2, 0) == 2u); // not a reroute
	CHECK(ui::LinkTargetSocket(state, g.View(), ui::INVALID_INDEX, 0) == ui::INVALID_INDEX);
}

TEST_CASE("UiDragOffsetMovesOnlySelectedNodes")
{
	const TinyGraph g = MakeTinyGraph();
	ui::CanvasState state;
	ui::ComputeLayout(state, g.View());
	state.m_IsNodeSelected.Set(0);
	state.m_DragType = ui::DragType::MOVE;
	state.m_DragDelta = { .x = 30.0f, .y = 12.0f };
	ui::ComputeLayout(state, g.View());
	CHECK(state.m_NodeLayouts[0].m_Rect.min == ui::Vec2{ 30.0f, 12.0f });
	CHECK(state.m_NodeLayouts[1].m_Rect.min == ui::Vec2{ 400.0f, 0.0f });
}

TEST_CASE("UiSelectionHelpers")
{
	const TinyGraph g = MakeTinyGraph();
	ui::CanvasState state;
	ui::ComputeLayout(state, g.View());
	CHECK(ui::SelectedNodeCount(state) == 0);
	ui::SelectAll(state, g.View());
	CHECK(ui::SelectedNodeCount(state) == 3);
	ui::ClearSelection(state);
	CHECK(ui::SelectedNodeCount(state) == 0);
}

TEST_CASE("UiFitViewContainsAllNodes")
{
	const TinyGraph g = MakeTinyGraph();
	ui::CanvasState state;
	state.m_ScreenSize = { .x = 900.0f, .y = 600.0f };
	ui::FitView(state, g.View(), false);
	const ui::Rect visible = ui::VisibleWorldRect(state.m_View, state.m_ScreenSize);
	CHECK(ui::ContainsRect(visible, state.m_Bounds));
}

TEST_CASE("UiSocketCompatibilityComesFromTheViewsTable")
{
	// Three type ids: 0 = A, 1 = B, 2 = C. The table allows only A -> B (besides each type with itself).
	const u8 table[9] = { 1, 1, 0, 0, 1, 0, 0, 0, 1 };
	TinyGraph graph = MakeTinyGraph();
	ui::GraphView view = graph.View();
	view.m_TypeCompatibility = std::span<const u8>(table);
	view.m_TypeCount = 3;
	CHECK(ui::AreTypeIdsCompatible(view, 0, 1));
	CHECK(!ui::AreTypeIdsCompatible(view, 1, 0)); // direction matters
	CHECK(!ui::AreTypeIdsCompatible(view, 0, 2));
	CHECK(ui::AreTypeIdsCompatible(view, 2, 2));
	CHECK(!ui::AreTypeIdsCompatible(view, 0, 7)); // an id outside the table is refused
	// Without a table only a type with itself connects, and an unset id never does.
	view.m_TypeCompatibility = {};
	view.m_TypeCount = 0;
	CHECK(ui::AreTypeIdsCompatible(view, 3, 3));
	CHECK(!ui::AreTypeIdsCompatible(view, 3, 4));
	CHECK(!ui::AreTypeIdsCompatible(view, ui::NO_TYPE_ID, ui::NO_TYPE_ID));
	// Sockets: the id is SocketRow::m_TypeId, or the numeric value of m_Type when it is not set.
	graph.m_Sockets[0].m_TypeId = 5;
	graph.m_Sockets[1].m_TypeId = 5;
	view = graph.View();
	CHECK(ui::CanConnectSockets(view, 0, 1));
	CHECK(!ui::CanConnectSockets(view, 0, 99));
}

// The sockets that glow during a link drag are those where letting go makes a link.
TEST_CASE("UiADraggedLinkIsAcceptedByFittingSocketsOfOtherCards")
{
	TinyGraph graph = MakeTinyGraph();
	graph.m_Sockets[0].m_Type = ui::SocketType::FLOAT;
	const ui::GraphView view = graph.View();
	ui::CanvasState state;
	ui::ComputeLayout(state, view);
	CHECK(!ui::AcceptsDraggedLink(state, view, 2)); // no link is dragged

	state.m_LinkSourceSocket = 3; // the output of the reroute card
	CHECK(ui::AcceptsDraggedLink(state, view, 2));
	CHECK(!ui::AcceptsDraggedLink(state, view, 1)); // another type
	CHECK(!ui::AcceptsDraggedLink(state, view, 0)); // an output too
	CHECK(!ui::AcceptsDraggedLink(state, view, 4)); // the input of its own card
	CHECK(!ui::AcceptsDraggedLink(state, view, 99));

	state.m_LinkSourceSocket = 2; // from an input
	CHECK(ui::AcceptsDraggedLink(state, view, 0));
	CHECK(ui::AcceptsDraggedLink(state, view, 3));
	CHECK(!ui::AcceptsDraggedLink(state, view, 4)); // an input too
}

TEST_CASE("UiLinkDragEndsWhenTheGraphChangesUnderIt")
{
	const TinyGraph graph = MakeTinyGraph();
	const ui::GraphView view = graph.View();
	ui::CanvasState state;
	state.m_DragType = ui::DragType::LINK;
	state.m_DragSocketCount = 5;
	state.m_DragLinkCount = 1;
	state.m_LinkSourceSocket = 4;
	state.m_PressedNode = 2;
	ui::CancelStaleDrag(state, view);
	CHECK(state.m_DragType == ui::DragType::LINK); // nothing changed: the drag goes on
	CHECK(state.m_PressedNode == 2u);

	// as after a node was replaced: equal counts, other rows behind the same indices
	ui::GraphView changed = view;
	changed.m_Revision = view.m_Revision + 1;
	ui::CancelStaleDrag(state, changed);
	CHECK(state.m_DragType == ui::DragType::NONE);
	CHECK(state.m_LinkSourceSocket == ui::INVALID_INDEX);
	// A press is a row index. After any change of the graph the same index may name another node (a delete and an
	// undo keep the counts), so a stale drag forgets the pressed node too: a move would otherwise move that other node.
	CHECK(state.m_PressedNode == ui::INVALID_INDEX);
	state.m_DragType = ui::DragType::LINK;
	state.m_LinkSourceSocket = 4;
	state.m_PressedNode = 2;

	ui::GraphView smaller = view; // as after deleting the reroute node during the drag
	smaller.m_Nodes = view.m_Nodes.first(2);
	smaller.m_Sockets = view.m_Sockets.first(3);
	ui::CancelStaleDrag(state, smaller);
	CHECK(state.m_DragType == ui::DragType::NONE);
	CHECK(state.m_LinkSourceSocket == ui::INVALID_INDEX);
	CHECK(state.m_PressedNode == ui::INVALID_INDEX);
}

TEST_CASE("UiMoveAndBoxDragsEndWhenTheGraphChangesUnderThem")
{
	const TinyGraph graph = MakeTinyGraph();

	for (const ui::DragType type : { ui::DragType::MOVE, ui::DragType::BOX_SELECT })
	{
		ui::CanvasState state;
		state.m_DragType = type;
		state.m_DragSocketCount = 5;
		state.m_DragLinkCount = 1;
		state.m_DragDelta = { .x = 30.0f, .y = 12.0f };
		ui::GraphView view = graph.View();
		ui::CancelStaleDrag(state, view);
		CHECK(state.m_DragType == type); // nothing changed: the drag goes on

		view.m_Revision += 1; // such as an undo by key during the drag
		ui::CancelStaleDrag(state, view);
		CHECK(state.m_DragType == ui::DragType::NONE);
		CHECK(state.m_DragDelta == ui::Vec2{});
	}
}

TEST_CASE("UiValueFieldsBelongToUnlinkedInputsWithAValue")
{
	TinyGraph graph = MakeTinyGraph(); // socket 1 is linked, socket 2 is a free float input
	ui::CanvasState state;
	ui::ComputeLayout(state, graph.View());
	CHECK(!ui::HasValueField(state, graph.View(), 0)); // an output
	CHECK(!ui::HasValueField(state, graph.View(), 1)); // linked
	CHECK(ui::HasValueField(state, graph.View(), 2));
	CHECK(!ui::HasValueField(state, graph.View(), 4)); // a reroute shows no rows
	CHECK(!ui::HasValueField(state, graph.View(), 99));

	const ui::Rect field = ui::ValueFieldRect(state, 2);
	const ui::Rect& card = state.m_NodeLayouts[1].m_Rect;
	CHECK(field.min.x > ui::RectCenter(card).x - ui::NODE_WIDTH * 0.1f);
	CHECK(field.max.x == card.max.x - ui::VALUE_FIELD_RIGHT_MARGIN);
	CHECK((field.min.y < state.m_SocketPositions[2].y && field.max.y > state.m_SocketPositions[2].y));

	CHECK(ui::HitTestValueField(state, graph.View(), ui::RectCenter(field)) == 2u);
	CHECK(ui::HitTestValueField(state, graph.View(), { card.min.x + 20.0f, field.min.y }) == ui::INVALID_INDEX);

	state.m_View.m_Zoom = 0.1f;
	CHECK(ui::HitTestValueField(state, graph.View(), ui::RectCenter(field)) == 2u);

	graph.m_Sockets[2].m_HasValue = false;
	CHECK(!ui::HasValueField(state, graph.View(), 2));
	graph.m_Sockets[2].m_HasValue = true;
	graph.m_Nodes[1].m_Flags = ui::NODE_COLLAPSED;
	ui::ComputeLayout(state, graph.View());
	CHECK(!ui::HasValueField(state, graph.View(), 2));
}

TEST_CASE("UiASocketsComponentsAreReadAndWrittenOneByOne")
{
	ui::SocketRow vector =
	{
		.m_Type = ui::SocketType::VECTOR,
		.m_Value = 9.0f,
		.m_Vector = { 1.0f, 2.0f, 3.0f },
	};

	CHECK(ui::ComponentCountOf(vector) == 3u);
	CHECK(ui::SocketComponent(vector, 2) == 3.0f);
	ui::SetRowComponent(vector, 1, 5.0f);
	CHECK(vector.m_Vector[1] == 5.0f);
	CHECK(vector.m_Value == 9.0f);
	vector.m_ComponentCount = 2;
	ui::SetRowComponent(vector, 2, 7.0f); // a component the socket does not have
	CHECK(vector.m_Vector[2] == 3.0f);
	CHECK(ui::SocketComponent(vector, 2) == 0.0f);

	ui::SocketRow number = { .m_Type = ui::SocketType::FLOAT, .m_Value = 4.0f };
	CHECK(ui::ComponentCountOf(number) == 1u);
	CHECK(ui::SocketComponent(number, 0) == 4.0f);
	ui::SetRowComponent(number, 1, 8.0f);
	CHECK(number.m_Value == 4.0f);
	ui::SetRowComponent(number, 0, 6.0f);
	CHECK(number.m_Value == 6.0f);
}

TEST_CASE("UiAnUnlinkedVectorInputTakesOneCardRowPerComponent")
{
	TinyGraph graph = MakeTinyGraph(); // node 1: socket 1 is linked, socket 2 is free
	ui::CanvasState state;
	ui::ComputeLayout(state, graph.View());
	const auto mixHeight = [&state]
	{
		const ui::Rect& card = state.m_NodeLayouts[1].m_Rect;

		return card.max.y - card.min.y;
	};

	const f32 numberHeight = mixHeight();

	graph.m_Sockets[2].m_Type = ui::SocketType::VECTOR;
	ui::ComputeLayout(state, graph.View());
	CHECK(mixHeight() == numberHeight + 2.0f * ui::NODE_ROW_HEIGHT);
	CHECK(ui::NodeCardHeight(graph.View(), graph.m_Nodes[1], state.m_IsSocketLinked) == mixHeight());

	graph.m_Sockets[2].m_ComponentCount = 2;
	ui::ComputeLayout(state, graph.View());
	CHECK(mixHeight() == numberHeight + ui::NODE_ROW_HEIGHT);
	graph.m_Sockets[2].m_HasValue = false; // nothing to edit: one row
	ui::ComputeLayout(state, graph.View());
	CHECK(mixHeight() == numberHeight);

	// A vector above another input pushes it down only while it shows its components.
	graph.m_Sockets[1].m_Type = ui::SocketType::VECTOR;
	ui::ComputeLayout(state, graph.View());
	CHECK(state.m_SocketPositions[2].y - state.m_SocketPositions[1].y == ui::NODE_ROW_HEIGHT);
	ui::GraphView unlinked = graph.View();
	unlinked.m_Links = {};
	ui::ComputeLayout(state, unlinked);
	CHECK(state.m_SocketPositions[2].y - state.m_SocketPositions[1].y == 3.0f * ui::NODE_ROW_HEIGHT);
}

TEST_CASE("UiEveryVectorComponentHasItsOwnValueField")
{
	TinyGraph graph = MakeTinyGraph();
	graph.m_Sockets[2].m_Type = ui::SocketType::VECTOR;
	graph.m_Sockets[2].m_Vector = { 1.0f, 2.0f, 3.0f };
	ui::CanvasState state;
	ui::ComputeLayout(state, graph.View());

	for (u32 component = 0; component < ui::MAX_VECTOR_COMPONENTS; ++component)
	{
		CAPTURE(component);
		const ui::Rect field = ui::ValueFieldRect(state, 2, component);
		u32 hitComponent = ui::MAX_VECTOR_COMPONENTS;
		CHECK(ui::HitTestValueField(state, graph.View(), ui::RectCenter(field), &hitComponent) == 2u);

		CHECK(hitComponent == component);
		CHECK(field.max.y < state.m_NodeLayouts[1].m_Rect.max.y);
		ui::BeginValueEdit(state, graph.View(), 2, ui::ValueEditType::DRAG, component);
		CHECK(state.m_ValueEdit.m_Component == component);
		CHECK(state.m_ValueEdit.m_StartValue == graph.m_Sockets[2].m_Vector[component]);
	}
}

TEST_CASE("UiValueEditSurvivesItsOwnChangeOnly")
{
	const TinyGraph graph = MakeTinyGraph();
	ui::GraphView view = graph.View();
	ui::CanvasState state;
	state.m_DragType = ui::DragType::VALUE;
	ui::BeginValueEdit(state, view, 2, ui::ValueEditType::DRAG);

	// the canvas reported a value and the document applied it
	state.m_ValueEdit.m_IsOwnChangePending = true;
	view.m_Revision += 1;
	ui::CancelStaleDrag(state, view);
	CHECK(state.m_DragType == ui::DragType::VALUE);
	CHECK(state.m_ValueEdit.m_Socket == 2u);

	view.m_Revision += 1; // a change from elsewhere, such as undo by key
	ui::CancelStaleDrag(state, view);
	CHECK(state.m_DragType == ui::DragType::NONE);
	CHECK(state.m_ValueEdit.m_Type == ui::ValueEditType::NONE);

	state.m_DragType = ui::DragType::VALUE;
	ui::BeginValueEdit(state, view, 2, ui::ValueEditType::DRAG);
	state.m_ValueEdit.m_IsOwnChangePending = true;
	view.m_Revision += 2; // the reported value and, before the next frame, an undo by key
	ui::CancelStaleDrag(state, view);
	CHECK(state.m_DragType == ui::DragType::NONE);
	CHECK(state.m_ValueEdit.m_Type == ui::ValueEditType::NONE);

	ui::BeginValueEdit(state, view, 2, ui::ValueEditType::COLOR_PICKER);
	state.m_ValueEdit.m_IsOwnChangePending = true;
	view.m_Links = {}; // other counts: the socket index may name something else
	ui::CancelStaleDrag(state, view);
	CHECK(state.m_ValueEdit.m_Type == ui::ValueEditType::NONE);
}

TEST_CASE("UiPaletteSemantics")
{
	// Colours are packed ImU32 (R in the low byte): the accent is blue, the error is red.
	const u32 accent = ui::ThemeColor(ui::ColorRole::ACCENT);
	CHECK(((accent >> 16) & 0xffu) > (accent & 0xffu));
	const u32 error = ui::ThemeColor(ui::ColorRole::STATUS_ERROR);
	CHECK((error & 0xffu) > ((error >> 16) & 0xffu));
	CHECK(ui::PackColor({ 0x11 / 255.0f, 0x22 / 255.0f, 0x33 / 255.0f, 0x44 / 255.0f }) == 0x44332211u);

	CHECK(ui::SocketColor(ui::SocketType::FLOAT) != ui::SocketColor(ui::SocketType::VECTOR));
	CHECK(ui::MixColors(ui::PACKED_BLACK, ui::PACKED_WHITE, 0.5f) == ui::PackColor({ 0.502f, 0.502f, 0.502f, 1.0f }));

	CHECK
	(
		ui::ScaleBrightness(ui::PackColor({ 0.251f, 0.251f, 0.251f, 1.0f }), 2.0f) ==
		ui::PackColor({ 0.502f, 0.502f, 0.502f, 1.0f })
	);
}

TEST_CASE("UiContextsKeepTheirOwnFonts")
{
	// Two contexts hold different fonts and answer independently; the current one decides what the no-argument GetFonts returns.
	// The ImFont pointers are never dereferenced here, so distinct addresses stand in for loaded fonts.
	static int regularA = 0;
	static int regularB = 0;
	ui::Context contextA;
	ui::Context contextB;
	contextA.m_Fonts.m_Regular = reinterpret_cast<ImFont*>(&regularA);
	contextB.m_Fonts.m_Regular = reinterpret_cast<ImFont*>(&regularB);
	CHECK(ui::GetFonts(contextA).m_Regular != ui::GetFonts(contextB).m_Regular);
	ui::SetCurrentContext(&contextA);
	CHECK(&ui::GetCurrentContext() == &contextA);
	CHECK(ui::GetFonts().m_Regular == contextA.m_Fonts.m_Regular);
	ui::SetCurrentContext(&contextB);
	CHECK(ui::GetFonts().m_Regular == contextB.m_Fonts.m_Regular);
	ui::SetCurrentContext(nullptr);
	CHECK((&ui::GetCurrentContext() != &contextA && &ui::GetCurrentContext() != &contextB));
	// A backend is only stored, so a distinct address stands in for one; passing null afterwards takes it out again.
	static int msdfBackend = 0;
	const ui::MSDFTextBackend* backend = reinterpret_cast<const ui::MSDFTextBackend*>(&msdfBackend);
	ui::SetMSDFText(contextA, backend, backend, backend);
	REQUIRE(contextA.m_Fonts.m_MSDFRegular == backend);
	ui::SetMSDFText(contextA, nullptr, nullptr, nullptr);
	CHECK(contextA.m_Fonts.m_MSDFRegular == nullptr);
}

TEST_CASE("SelectionBitset: set, clear, toggle and count")
{
	ui::SelectionBitset bits;
	bits.Resize(70);
	CHECK(bits.Size() == 70);
	CHECK(!bits.Any());
	CHECK(bits.Count() == 0);

	bits.Set(0);
	bits.Set(63);
	bits.Set(64);
	bits.Set(69);
	CHECK(bits.Count() == 4);
	CHECK(bits.Test(63));
	CHECK(bits[64]);
	CHECK(!bits.Test(1));

	bits.Clear(63);
	bits.Toggle(1);
	bits.Toggle(69);
	CHECK(!bits.Test(63));
	CHECK(bits.Test(1));
	CHECK(!bits.Test(69));
	CHECK(bits.Count() == 3);

	bits.Set(2, true);
	bits.Set(2, false);
	CHECK(!bits.Test(2));

	// out of range: reads are false and writes are ignored
	CHECK(!bits.Test(70));
	bits.Set(70);
	bits.Toggle(1000);
	CHECK(bits.Count() == 3);

	bits.ClearAll();
	CHECK(bits.Size() == 70);
	CHECK(!bits.Any());
}

TEST_CASE("SelectionBitset: ForEachSetBit visits ascending across word boundaries")
{
	ui::SelectionBitset bits;
	bits.Resize(200);
	const u32 expected[] = { 0, 1, 63, 64, 65, 127, 128, 199 };

	for (const u32 index : expected)
	{
		bits.Set(index);
	}

	std::vector<u32> visited;
	bits.ForEachSetBit([&visited](u32 index) { visited.push_back(index); });

	CHECK(visited == std::vector<u32>(std::begin(expected), std::end(expected)));

	std::vector<u32> collected;
	bits.CollectSetBits(collected);
	CHECK(collected == visited);

	ui::SelectionBitset empty;
	empty.Resize(500);
	u32 count = 0;
	empty.ForEachSetBit([&count](u32) { ++count; });

	CHECK(count == 0);
}

TEST_CASE("SelectionBitset: resize keeps kept bits, clears new ones and masks the tail")
{
	ui::SelectionBitset bits;
	bits.Assign(100, true);
	CHECK(bits.Count() == 100);

	bits.Resize(65);
	CHECK(bits.Count() == 65);
	CHECK(bits.Test(64));
	CHECK(!bits.Test(65));

	// growing back must not resurrect the bits that were cut off
	bits.Resize(130);
	CHECK(bits.Count() == 65);
	CHECK(!bits.Test(100));
	CHECK(!bits.Test(129));

	bits.SetAll();
	CHECK(bits.Count() == 130);

	bits.Resize(0);
	CHECK(bits.IsEmpty());
	CHECK(bits.Count() == 0);

	ui::SelectionBitset a = { 0, 1, 1 };
	ui::SelectionBitset b;
	b.Resize(3);
	b.Set(1);
	b.Set(2);
	CHECK(a == b);
	b.Toggle(0);
	CHECK(!(a == b));

	const std::vector<u8> bytes = { 0, 3, 0, 1 };
	const ui::SelectionBitset fromBytes = bytes;
	CHECK(fromBytes.Size() == 4);
	CHECK(fromBytes.Count() == 2);
	CHECK(fromBytes.Test(1));
	CHECK(fromBytes.Test(3));
}

TEST_CASE("TheCountsOfAGraphSayOneNodeAndOneLink")
{
	char text[64];
	ui::FormatGraphCounts(text, sizeof(text), { .m_NodeCount = 2, .m_LinkCount = 1 });
	CHECK(std::strcmp(text, "2 nodes   1 link") == 0);
	ui::FormatGraphCounts(text, sizeof(text), { .m_NodeCount = 1, .m_LinkCount = 0 });
	CHECK(std::strcmp(text, "1 node   0 links") == 0);
}
