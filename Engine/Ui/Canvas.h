// Engine/Ui/Canvas.h
// Node canvas widget on ImDrawList: dotted grid with level of detail, pan and zoom at the cursor, node cards, bezier links,
// frames, reroutes, box select, link dragging, minimap, fit view. It reads a GraphView (plain rows), keeps only view and
// interaction state in CanvasState, and reports edits as CanvasEvents; it never mutates the document.
#pragma once

#include <vector>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"
#include "Ui/CanvasMath.h"
#include "Ui/GraphView.h"

namespace ui
{
	constexpr u32 INVALID_INDEX = 0xffffffffu;

	// Card geometry in world units (zoom 1). Header colour, rows and sockets follow the theme (Ui/Theme.h).
	constexpr f32 NODE_WIDTH = 240.0f;
	constexpr f32 NODE_HEADER_HEIGHT = 30.0f;
	constexpr f32 NODE_ROW_HEIGHT = 24.0f;
	constexpr f32 NODE_PADDING = 8.0f;
	constexpr f32 NODE_PREVIEW_HEIGHT = 92.0f;
	constexpr f32 NODE_ROUNDING = 8.0f;
	constexpr f32 REROUTE_SIZE = 14.0f;
	constexpr f32 SOCKET_RADIUS = 5.5f;
	constexpr f32 SOCKET_HIT_RADIUS = 11.0f;
	constexpr f32 FRAME_HEADER_HEIGHT = 28.0f;
	constexpr f32 GRID_SPACING = 24.0f;
	constexpr f32 FIT_MARGIN = 48.0f; // pixels kept free around the graph by FitView

	// The value field on the row of an unlinked input: it starts at this fraction of the card width, ends this far from
	// the right edge and reaches this fraction of a row above and below the socket.
	constexpr f32 VALUE_FIELD_LEFT_FRACTION = 0.47f;
	constexpr f32 VALUE_FIELD_RIGHT_MARGIN = 12.0f;
	constexpr f32 VALUE_FIELD_HALF_HEIGHT_FRACTION = 0.36f;

	// Change of a value per pixel of a horizontal drag on its field (the Inspector's steps); Shift makes it finer.
	constexpr f32 FLOAT_VALUE_PER_PIXEL = 0.005f;
	constexpr f32 INT_VALUE_PER_PIXEL = 1.0f;
	constexpr f32 FINE_VALUE_DRAG_SCALE = 0.1f;

	// Level-of-detail thresholds on the zoom: below TEXT_MIN_ZOOM no text, below CURVE_MIN_ZOOM straight links and flat cards.
	constexpr f32 TEXT_MIN_ZOOM = 0.55f;
	constexpr f32 CURVE_MIN_ZOOM = 0.32f;

	struct Context;

	struct CanvasOptions
	{
		Context* m_Context = nullptr; // fonts come from this context; nullptr = the current one (GetCurrentContext)
		bool m_ShowGrid = true;
		bool m_ShowMinimap = true;
		bool m_ShowOverlays = true; // zoom buttons and the status line
		const char* m_EmptyHint = "Double-click or press Shift+A to add a node";
	};

	enum class DragType : u8
	{
		NONE,
		PAN,
		RIGHT_BUTTON, // right button held: pans once past the click threshold, else a context menu on release
		MOVE,
		BOX_SELECT,
		LINK,
		MINIMAP,
		VALUE, // left button held on the value field of an unlinked input
	};

	// What a left press on a node does to the selection, from the keys held at the press.
	enum class NodeClickOp : u8
	{
		SELECT_ONLY, // no key: a click or a drag of an unselected node selects only it
		ADD, // Shift: the node joins the selection
		TOGGLE, // Ctrl: a click toggles it; a drag adds it
		SET_ACTIVE, // Ctrl+Shift: the node becomes the previewed one, the selection stays
	};

	// How a box select combines what it covers with the selection that existed at the press.
	enum class BoxSelectOp : u8
	{
		REPLACE, // no key
		ADD, // Shift
		INVERT, // Ctrl
		REMOVE, // Alt
	};

	// How the value field of CanvasState::m_ValueEdit is being edited.
	enum class ValueEditType : u8
	{
		NONE,
		DRAG,
		TEXT_INPUT,
		COLOR_PICKER,
	};

	// What the last DrawCanvas call did. Reflected: the stats panel lists it and the editor plots the tagged fields in its trace.
	META_STRUCT(inspect, stats)
	struct CanvasStats
	{
		u32 m_NodeCount = 0;
		u32 m_LinkCount = 0;
		META_PROPERTY(plot)
		u32 m_VisibleNodeCount = 0;
		u32 m_VisibleLinkCount = 0;
		META_PROPERTY(plot)
		f32 m_CpuMilliseconds = 0.0f; // CPU time of the last DrawCanvas call
	};

	struct NodeLayout
	{
		Rect m_Rect; // world rectangle, drag offset included
		f32 m_HeaderHeight = 0.0f;
	};

	// The value field being dragged, typed into or colour-picked.
	struct ValueFieldEdit
	{
		ValueEditType m_Type = ValueEditType::NONE;
		u32 m_Socket = INVALID_INDEX;
		// Revision, sockets and links of the view the socket index belongs to (CancelStaleDrag).
		u32 m_Revision = 0;
		u32 m_SocketCount = 0;
		u32 m_LinkCount = 0;
		bool m_IsOwnChangePending = false; // the canvas reported a value: the next revision change is expected
		bool m_IsPopupOpenRequested = false; // typed input and colour picker are popups
		f32 m_DragValue = 0.0f; // unrounded value of a number drag
		f32 m_DragMouseX = 0.0f; // mouse position already applied to m_DragValue
		char m_Text[32] = {}; // buffer of the typed input
	};

	struct CanvasState
	{
		View m_View;
		bool m_IsFitPending = true; // fit the whole graph on the next frame (first frame, or after a scene change)
		f32 m_InitialMinZoom =
			0.0f; // the automatic fit never goes below this zoom (the graph is cropped, text stays readable)
		Vec2 m_ScreenOrigin; // screen rectangle of the canvas in the last frame
		Vec2 m_ScreenSize;

		std::vector<u8> m_IsNodeSelected;
		std::vector<u8> m_IsFrameSelected;
		u32 m_ActiveNode = INVALID_INDEX;

		DragType m_DragType = DragType::NONE;
		// Revision, sockets and links of the view when a link drag began (CancelStaleDrag).
		u32 m_DragRevision = 0;
		u32 m_DragSocketCount = 0;
		u32 m_DragLinkCount = 0;
		Vec2 m_DragStart; // screen position where the drag began
		Vec2 m_DragDelta; // world offset applied to the selection while moving
		u32 m_LinkSourceSocket = INVALID_INDEX; // socket the live link comes from
		u32 m_DetachedLink = INVALID_INDEX; // link picked up from an input, removed when the drag ends

		u32 m_PressedNode = INVALID_INDEX; // node under the cursor when the left button went down
		NodeClickOp m_NodeClickOp = NodeClickOp::SELECT_ONLY; // of that press
		BoxSelectOp m_BoxSelectOp = BoxSelectOp::REPLACE; // of the running box select
		ValueFieldEdit m_ValueEdit;
		bool m_WasDragged = false; // the press turned into a drag (moved past the click threshold)
		std::vector<u8> m_BoxBaseNodes; // selection before a box select started
		std::vector<u8> m_BoxBaseFrames;

		u32 m_HoveredNode = INVALID_INDEX;
		u32 m_HoveredSocket = INVALID_INDEX;
		u32 m_HoveredLink = INVALID_INDEX;
		u32 m_HoveredFrame = INVALID_INDEX;
		u32 m_HoveredValueSocket = INVALID_INDEX; // input whose value field is under the cursor

		// Per-frame caches (rebuilt by ComputeLayout).
		std::vector<NodeLayout> m_NodeLayouts;
		std::vector<Vec2> m_SocketPositions; // world position of every socket
		std::vector<u32> m_SocketOwnerNodes; // owning node of every socket
		std::vector<u32> m_SocketInputLinks; // for inputs: index of the link feeding it, else NONE
		std::vector<u8> m_IsSocketLinked; // 1 when any link touches the socket
		Rect m_Bounds; // union of all nodes and frames
		CanvasStats m_Stats;
	};

	struct LinkMove
	{
		u32 m_Link = INVALID_INDEX; // index of the link in GraphView::m_Links
		u32 m_FromSocket = INVALID_INDEX; // new output socket
		u32 m_ToSocket = INVALID_INDEX; // new input socket
	};

	// What the user did this frame; the document applies it. Cleared by the canvas at the start of each DrawCanvas.
	struct CanvasEvents
	{
		std::vector<u32> m_MovedNodes; // a finished move of the selection by m_MoveDelta
		std::vector<u32> m_MovedFrames;
		Vec2 m_MoveDelta;
		std::vector<LinkRow> m_AddedLinks;
		std::vector<u32> m_RemovedLinks; // link indices (a link dragged off its input and released on empty canvas)
		// A link picked up from its input and dropped on another input: one move, so the document makes one undo step and a
		// refused target keeps the old link.
		std::vector<LinkMove> m_MovedLinks;
		bool m_WasLinkDroppedOnEmpty = false; // a dragged link was released on empty canvas: open the add-node search
		u32 m_DroppedLinkSocket = INVALID_INDEX;
		Vec2 m_DropWorldPosition;
		bool m_WasEmptyDoubleClicked = false;
		Vec2 m_ClickWorldPosition;
		bool m_IsContextMenuRequested = false;
		u32 m_ContextMenuNode = INVALID_INDEX;
		u32 m_ContextMenuSocket = INVALID_INDEX; // input whose value field was right-clicked
		// A value changed on a card: the input socket and its new value (numbers and booleans) or colour.
		u32 m_EditedValueSocket = INVALID_INDEX;
		f32 m_EditedValue = 0.0f;
		u32 m_EditedColorSocket = INVALID_INDEX;
		ColorRgba m_EditedColor;
		bool m_IsDeleteRequested = false;
		bool m_HasSelectionChanged = false;
		u32 m_NewActiveNode = INVALID_INDEX; // Ctrl+Shift+click
		bool m_IsAddNodeRequested = false; // Shift+A / Space
		bool m_IsBypassRequested = false;
		bool m_IsFrameSelectionRequested = false;
	};

	void ClearCanvasEvents(CanvasEvents& events);

	// The document's type id of a socket (SocketRow::m_TypeId, or the numeric value of m_Type when it is not set).
	u32 SocketTypeIdOf(const SocketRow& socket);

	// True when the view's table lets an output of type id `from` feed an input of type id `to`.
	bool AreTypeIdsCompatible(const GraphView& graph, u32 from, u32 to);

	// The same for two sockets of the view (output first).
	bool CanConnectSockets(const GraphView& graph, u32 outputSocket, u32 inputSocket);

	// The graph can change under a held drag (undo or delete by key). Ends a link drag or a value edit whose socket and
	// link indices may name something else now, and forgets a pressed node that is gone. DrawCanvas calls it before it
	// reads them.
	void CancelStaleDrag(CanvasState& state, const GraphView& graph);

	// Starts editing the value field of `socket`; the change the edit itself makes to the view does not cancel it.
	void BeginValueEdit(CanvasState& state, const GraphView& graph, u32 socket, ValueEditType type);

	// Ends a value edit and a value drag, keeping the values already reported.
	void EndValueEdit(CanvasState& state);

	// Rebuilds the per-frame caches in `state` (layout, socket positions, link lookup, bounds).
	void ComputeLayout(CanvasState& state, const GraphView& graph);

	// Hit tests in world space; return NONE when nothing is hit. Valid after ComputeLayout.
	u32 HitTestNode(const CanvasState& state, const GraphView& graph, Vec2 world);
	u32 HitTestSocket(const CanvasState& state, const GraphView& graph, Vec2 world, f32 radius);
	u32 HitTestFrameHeader(const GraphView& graph, Vec2 world);

	// Value fields: an unlinked input with a value, on a card that shows its rows.
	bool HasValueField(const CanvasState& state, const GraphView& graph, u32 socket);
	Rect ValueFieldRect(const CanvasState& state, u32 socket); // world rectangle; valid when HasValueField
	// Types a card edits in place: float and int (drag, typed input), bool (click), colour (picker).
	bool IsValueFieldEditable(SocketType type);
	// The input whose field is under `world` on the topmost card there; NONE too when the zoom hides the fields.
	u32 HitTestValueField(const CanvasState& state, const GraphView& graph, Vec2 world);

	void ClearSelection(CanvasState& state);
	void SelectAll(CanvasState& state, const GraphView& graph);
	u32 SelectedNodeCount(const CanvasState& state);
	void FitView(CanvasState& state, const GraphView& graph, bool selectionOnly);

	// Draws the canvas into the current ImGui window (fills the available content region) and handles input.
	void DrawCanvas(CanvasState& state, const GraphView& graph, const CanvasOptions& options, CanvasEvents& events);
} // namespace ui
