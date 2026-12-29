// Source/UI/Canvas.h
// Node canvas widget on ImDrawList: dotted grid with level of detail, pan and zoom at the cursor, node cards, bezier links,
// frames, reroutes, box select, link dragging, minimap, fit view. It reads a GraphView (plain rows), keeps only view and
// interaction state in CanvasState, and reports edits as CanvasEvents; it never mutates the document.

#pragma once

#include <vector>

#include "Core/BasicTypes.h"
#include "Reflect/MetaTags.h"
#include "UI/CanvasGPU.h"
#include "UI/CanvasMath.h"
#include "UI/GraphView.h"
#include "UI/MSDFCanvasText.h"
#include "UI/RectOverlapGrid.h"
#include "UI/SelectionBitset.h"

namespace ui
{
	inline constexpr u32 INVALID_INDEX = 0xffffffffu;

	// Card geometry in world units (zoom 1). Header colour, rows and sockets follow the theme (UI/Theme.h).
	inline constexpr f32 NODE_WIDTH = 240.0f;
	inline constexpr f32 NODE_HEADER_HEIGHT = 30.0f;
	inline constexpr f32 NODE_ROW_HEIGHT = 24.0f;
	inline constexpr f32 NODE_PADDING = 8.0f;
	inline constexpr f32 NODE_PREVIEW_HEIGHT = 92.0f;
	inline constexpr f32 NODE_ROUNDING = 8.0f;
	inline constexpr f32 REROUTE_SIZE = 14.0f;
	inline constexpr f32 SOCKET_RADIUS = 5.5f;
	inline constexpr f32 SOCKET_HIT_RADIUS = 11.0f;
	inline constexpr f32 FRAME_HEADER_HEIGHT = 28.0f;
	inline constexpr f32 GRID_SPACING = 24.0f;
	// Level of detail: below this many screen pixels per world unit the canvas draws each card as a coloured block with a title
	// bar (no shadow, sockets, labels, values or preview) and each link as a few-segment line. Hit tests and selection of cards,
	// sockets and links read the layouts, not the drawing, so they are unchanged. A value field does not react.
	inline constexpr f32 CANVAS_LOD_LOW_ZOOM = 0.35f;
	inline constexpr u32 CANVAS_LOD_LINK_SEGMENTS = 6; // Bezier segments of a link at low zoom
	// pixels at UI scale 1: slightly thicker so the topology reads
	inline constexpr f32 CANVAS_LOD_LINK_WIDTH = 1.8f;
	// text and pins smaller than this on screen are not drawn
	inline constexpr f32 CANVAS_LOD_MIN_READABLE_PIXELS = 4.0f;
	// A card title smaller than CANVAS_LOD_MIN_READABLE_PIXELS is drawn this size instead (pixels at UI scale 1), word-wrapped
	// over its card and shortened with an ellipsis, so a zoomed-out graph still names its nodes.
	inline constexpr f32 CANVAS_ZOOMED_OUT_TITLE_PIXELS = 10.0f;
	inline constexpr f32 FIT_MARGIN = 48.0f; // pixels kept free around the graph by FitView
	// A move, box select or link drag pans the view while the cursor is near an edge of the canvas, or beyond it. Beyond
	// the edge it pans at once. Inside the zone it pans once the cursor has stayed there for EDGE_PAN_DELAY_SECONDS, so
	// that a drop near an edge finds the view still, and the speed grows from nothing at the inner side of the zone to its
	// full value at the edge.
	inline constexpr f32 EDGE_PAN_ZONE = 32.0f; // pixels
	inline constexpr f32 EDGE_PAN_DELAY_SECONDS = 0.4f;
	// A finger drags only once it has moved this far (screen pixels at UI scale 1). It is at least the movement a long press
	// allows, so a long press never has to cancel a drag that has already started.
	inline constexpr f32 TOUCH_DRAG_THRESHOLD_PIXELS = 12.0f;
	inline constexpr f32 EDGE_PAN_SPEED = 900.0f; // pixels per second at and beyond the edge
	// a longer frame pans no further than this
	inline constexpr f32 EDGE_PAN_MAX_FRAME_SECONDS = 0.1f;
	inline constexpr i32 NO_DRAG_CANCEL = -1; // CanvasState::m_DragCancelFrame without a request
	// Frames after RequestDragCancel in which queued left presses may still arrive: Dear ImGui hands a touch press out a
	// frame after the position it was made at, and its release a frame after that.
	inline constexpr i32 DRAG_CANCEL_SETTLE_FRAMES = 3;

	// The value field on the row of an unlinked input: it starts at this fraction of the card width (right of the longest
	// input name of the built-in nodes, "specular_roughness"), ends this far from the right edge and reaches this fraction
	// of a row above and below the middle of its row. A vector input has one field per component, on its socket's row and
	// the rows below it.
	inline constexpr f32 VALUE_FIELD_LEFT_FRACTION = 0.55f;
	inline constexpr f32 VALUE_FIELD_RIGHT_MARGIN = 12.0f;
	inline constexpr f32 VALUE_FIELD_HALF_HEIGHT_FRACTION = 0.36f;

	// Change of a value per pixel of a horizontal drag on its field (the Inspector's steps); the modifier keys scale it
	// (ValueDrag.h).
	inline constexpr f32 FLOAT_VALUE_PER_PIXEL = 0.005f;
	inline constexpr f32 INT_VALUE_PER_PIXEL = 1.0f;

	struct Context;

	struct CanvasOptions
	{
		// fonts come from this context; nullptr = the current one (GetCurrentContext)
		Context* m_Context = nullptr;
		bool m_ShowGrid = true;
		bool m_ShowMinimap = true;
		bool m_ShowOverlays = true; // zoom buttons and the status line
		// simplified cards and links below CANVAS_LOD_LOW_ZOOM (tests turn it off to compare)
		bool m_IsLowZoomLodEnabled = true;
		// hover tests read the hit grid (BuildHitGrid); off, they test every card and link (tests turn it off to compare)
		bool m_IsHitGridEnabled = true;
		const char* m_EmptyHint = "Double-click or press Shift+A to add a node";
		// the owner ignores the edits (CanvasEvents): the tooltips do not offer them
		bool m_IsReadOnly = false;
		// the sockets are textures and buffers of a frame, not values of a material: the tooltips name them so
		bool m_AreSocketsResources = false;
		// another panel with the keyboard focus deletes its own selection with Delete: the canvas under the mouse leaves
		// Delete and X to it
		bool m_IsDeleteKeyTaken = false;
		// GPU-driven drawing of the grid, cards, reroutes, sockets and links (CanvasGPU.h); callback null = tessellate on the CPU
		CanvasGPUHost m_Gpu;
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
		SET_ACTIVE, // Ctrl+Shift: the node becomes the previewed one, the selection stays; only a selected node drags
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

		// Dear ImGui draw commands (callbacks included) the last DrawCanvas added
		META_PROPERTY(plot)
		u32 m_DrawCommandCount = 0;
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
		u32 m_Component = 0; // of a vector input: which of its fields; 0 for every other type
		// Revision, sockets and links of the view the socket index belongs to (CancelStaleDrag).
		u32 m_Revision = 0;
		u32 m_SocketCount = 0;
		u32 m_LinkCount = 0;
		// the edit just began, or the canvas reported a value: the next revision change is expected
		bool m_IsOwnChangePending = false;
		bool m_IsPopupOpenRequested = false; // typed input and colour picker are popups
		f32 m_StartValue = 0.0f; // value when the edit began: a cancelled drag reports it back
		// Pixels a number drag has moved, each scaled by the modifiers held then. The value is taken from the total, so a
		// drag back to where it began ends on exactly m_StartValue.
		f32 m_DragPixels = 0.0f;
		f32 m_DragMouseX = 0.0f; // mouse position already applied to m_DragPixels
		char m_Text[32] = {}; // buffer of the typed input
	};

	// A clicked link, with the revision, sockets and links of the view its index belongs to.
	struct LinkSelection
	{
		u32 m_Link = INVALID_INDEX;
		u32 m_Revision = 0;
		u32 m_SocketCount = 0;
		u32 m_LinkCount = 0;
	};

	// A node put into a link: the link's output feeds m_InputSocket of the node and m_OutputSocket of the node feeds the
	// link's input. No link is meant while m_Link is INVALID_INDEX.
	struct LinkInsert
	{
		u32 m_Link = INVALID_INDEX; // index of the link in GraphView::m_Links
		u32 m_Node = INVALID_INDEX;
		u32 m_InputSocket = INVALID_INDEX;
		u32 m_OutputSocket = INVALID_INDEX;
	};

	// A one-pixel line drawn over queued text (a bypassed card's title is struck through): screen endpoints and colour.
	struct StrikeLine
	{
		ImVec2 m_From;
		ImVec2 m_To;
		u32 m_Color = 0;
	};

	// Copies of what the hit tests read, from the ComputeLayout that last changed any of it: the hit grid stays valid while a new
	// ComputeLayout finds all of them equal (hovering a still canvas), so it is built once, not every frame.
	struct HitGridInputs
	{
		std::vector<NodeLayout> m_NodeLayouts;
		std::vector<Vec2> m_SocketPositions;
		std::vector<u32> m_SocketOwnerNodes;
		std::vector<LinkRow> m_Links;
		std::vector<Rect> m_FrameHeaders;
	};

	struct WidgetTable;

	struct CanvasState
	{
		View m_View;
		// Where the canvas records its controls as "CanvasDraw/<ImGui call>/<label>" (UI/WidgetTable.h); null: nowhere.
		WidgetTable* m_Widgets = nullptr; // not owned
		// The host sets it before the frame while the wheel input is a touchpad's two-finger scroll: the canvas then
		// pans along both axes. Otherwise the wheel zooms.
		bool m_DoesWheelPan = false;
		// Hosts with classified events can supply the totals consumed by ImGui for this frame.
		bool m_HasWheelFrameTotals = false;
		Vec2 m_WheelPan;
		f32 m_WheelZoom = 0.0f;
		// fit the whole graph on the next frame (first frame, or after a scene change)
		bool m_IsFitPending = true;
		// the automatic fit never goes below this zoom (the graph is cropped, text stays readable)
		f32 m_InitialMinZoom = 0.0f;
		Vec2 m_ScreenOrigin; // screen rectangle of the canvas in the last frame
		Vec2 m_ScreenSize;

		SelectionBitset m_IsNodeSelected;
		SelectionBitset m_IsFrameSelected;
		u32 m_ActiveNode = INVALID_INDEX;
		// The selected link stands alone: a selected node or frame and any change of the view drop it. Set it with
		// SelectLink and read it with SelectedLink.
		LinkSelection m_LinkSelection;

		DragType m_DragType = DragType::NONE;
		// Revision, sockets and links of the view when a link drag, move or box select began (CancelStaleDrag).
		u32 m_DragRevision = 0;
		u32 m_DragSocketCount = 0;
		u32 m_DragLinkCount = 0;
		// Set by the press: what the press itself makes the document change (the active node) may move the revision once.
		bool m_IsDragChangeExpected = false;
		// Dear ImGui frame count at a RequestDragCancel still in force
		i32 m_DragCancelFrame = NO_DRAG_CANCEL;
		Vec2 m_DragStart; // screen position where the drag began
		// The same point in the world: a move and a box select hold on to it while the wheel zooms the view under them.
		Vec2 m_DragStartWorld;
		Vec2 m_DragDelta; // world offset applied to the selection while moving
		Vec2 m_LayoutDelta; // the one the last layout gave the moved cards: what is drawn with them uses it, not a newer one
		Vec2 m_LastMouseScreen; // the cursor of the last frame that had a mouse position
		// Seconds the cursor of the running drag has stayed in a left or right (x), top or bottom (y) edge pan zone.
		Vec2 m_EdgeZoneSeconds;
		// the link a release of the running move puts the node into, drawn highlighted
		LinkInsert m_InsertTarget;
		u32 m_LinkSourceSocket = INVALID_INDEX; // socket the live link comes from
		// link picked up from an input, removed when the drag ends
		u32 m_DetachedLink = INVALID_INDEX;
		// Socket under a press with Alt alone: a release without a drag removes its links.
		u32 m_BreakSocket = INVALID_INDEX;

		u32 m_PressedNode = INVALID_INDEX; // node under the cursor when the left button went down
		u32 m_PressedFrame = INVALID_INDEX; // frame under it, when the press took a frame by its header
		NodeClickOp m_NodeClickOp = NodeClickOp::SELECT_ONLY; // of the press on a node
		BoxSelectOp m_BoxSelectOp = BoxSelectOp::REPLACE; // of the running box select
		ValueFieldEdit m_ValueEdit;
		bool m_WasDragged = false; // the press turned into a drag (moved past the click threshold)
		SelectionBitset m_BoxBaseNodes; // selection before a box select started
		SelectionBitset m_BoxBaseFrames;
		LinkSelection m_BoxBaseLink;
		// Link under the press that started a box select: a release without a drag selects it.
		u32 m_PressedLink = INVALID_INDEX;

		u32 m_HoveredNode = INVALID_INDEX;
		// During a link drag over a card's body: the socket a release there connects (BodyDropSocket).
		u32 m_HoveredSocket = INVALID_INDEX;
		u32 m_HoveredLink = INVALID_INDEX;
		u32 m_HoveredFrame = INVALID_INDEX;
		u32 m_HoveredValueSocket = INVALID_INDEX; // input whose value field is under the cursor
		u32 m_HoveredValueComponent = 0; // and which of its fields

		// Per-frame caches (rebuilt by ComputeLayout when revision or drag state changes).
		struct LayoutCache
		{
			bool m_IsValid = false;
			u32 m_Revision = 0;
			DragType m_DragType = DragType::NONE;
			const NodeRow* m_NodesPtr = nullptr;
			u32 m_NodeCount = 0;
			u32 m_SocketCount = 0;
			u32 m_LinkCount = 0;
			u32 m_FrameCount = 0;
		};

		LayoutCache m_LayoutCache;
		// The cells that the hit tests read (BuildHitGrid); ComputeLayout empties them when it changes a card, socket, link or frame.
		HitGrid m_HitGrid;
		HitGridInputs m_HitGridInputs;
		std::vector<NodeLayout> m_NodeLayouts;
		std::vector<Vec2> m_SocketPositions; // world position of every socket
		std::vector<u32> m_SocketOwnerNodes; // owning node of every socket
		std::vector<u32> m_SocketInputLinks; // for inputs: index of the link feeding it, else INVALID_INDEX
		std::vector<u8> m_IsSocketLinked; // 1 when any link touches the socket
		Rect m_Bounds; // union of all nodes and frames
		// The world rectangle the minimap showed when its drag began. It stays fixed for the whole drag: a mapping that
		// followed the view being dragged would move the view further on every frame.
		Rect m_MinimapWorld;
		// MSDF text of the frame being drawn, flushed per layer (CanvasDraw.cpp); kept so its memory is reused
		MSDFTextBatch m_TextBatch;
		// strike-through lines of bypassed card titles, drawn right after the text flush that puts the titles on screen
		std::vector<StrikeLine> m_StrikeLines;
		CanvasStats m_Stats;
		// Records and camera of the GPU-driven drawing (filled only when CanvasOptions::m_Gpu is set)
		CanvasGPUScene m_GpuScene;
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
		// That move released the only moved node on a link it fits into: move and insert are one change.
		LinkInsert m_NodeInsert;
		std::vector<LinkRow> m_AddedLinks;
		// Link indices, all removed by one gesture: a link dragged off its input and released on empty canvas, the selected
		// link deleted by key, or an Alt click on a link or on a socket (all its links).
		std::vector<u32> m_RemovedLinks;
		// A link picked up from its input and dropped on another input: one move, so the document makes one undo step and a
		// refused target keeps the old link.
		std::vector<LinkMove> m_MovedLinks;
		// A new link (not one picked up from an input) was released on empty canvas: open the add-node search.
		bool m_WasLinkDroppedOnEmpty = false;
		u32 m_DroppedLinkSocket = INVALID_INDEX;
		bool m_WasEmptyDoubleClicked = false;
		Vec2 m_ClickWorldPosition;
		bool m_IsContextMenuRequested = false;
		u32 m_ContextMenuNode = INVALID_INDEX;
		u32 m_ContextMenuSocket = INVALID_INDEX; // input whose value field was right-clicked
		u32 m_ContextMenuComponent = 0; // and which of its fields
		// A value changed on a card: the input socket and its new value (numbers, booleans and one component of a vector)
		// or colour.
		u32 m_EditedValueSocket = INVALID_INDEX;
		u32 m_EditedValueComponent = 0;
		f32 m_EditedValue = 0.0f;
		u32 m_EditedColorSocket = INVALID_INDEX;
		ColorRGBA m_EditedColor;
		bool m_IsDeleteRequested = false;
		bool m_IsDeleteAndReconnectRequested = false; // Ctrl+Delete / Ctrl+Backspace
		bool m_HasSelectionChanged = false;
		u32 m_NewActiveNode = INVALID_INDEX; // Ctrl+Shift+click
		bool m_IsAddNodeRequested = false; // Shift+A / Space
		bool m_IsBypassRequested = false;
		bool m_IsFrameSelectionRequested = false;
		bool m_IsCopyRequested = false; // Ctrl+C
		bool m_IsCutRequested = false; // Ctrl+X
		bool m_IsPasteRequested = false; // Ctrl+V
		bool m_IsDuplicateRequested = false; // Shift+D / Ctrl+D
		// With a paste: the pointer is over the canvas and over no overlay on it; m_ClickWorldPosition is its position.
		bool m_IsPointerOnCanvas = false;
	};

	void ClearCanvasEvents(CanvasEvents& events);

	// The document's type id of a socket (SocketRow::m_TypeId, or the numeric value of m_Type when it is not set).
	u32 SocketTypeIDOf(const SocketRow& socket);

	// True when the view's table lets an output of type id `from` feed an input of type id `to`.
	bool AreTypeIdsCompatible(const GraphView& graph, u32 from, u32 to);

	// The same for two sockets of the view (output first).
	bool CanConnectSockets(const GraphView& graph, u32 outputSocket, u32 inputSocket);

	// True when the link that is dragged (m_LinkSourceSocket) can end at `socket`: one of another card, on the other side and
	// of a type that fits. False when no link is dragged.
	bool AcceptsDraggedLink(const CanvasState& state, const GraphView& graph, u32 socket);

	// The graph can change under a held drag (undo or delete by key). Ends a link drag, move, box select or value edit
	// whose node, socket and link indices may name something else now, and forgets a pressed node that is gone.
	// DrawCanvas calls it before it reads them.
	void CancelStaleDrag(CanvasState& state, const GraphView& graph);

	// Ends the running drag: nothing is reported and the selection stays as it is.
	void EndDrag(CanvasState& state);

	// Components a socket's value has: 1 to MAX_VECTOR_COMPONENTS for a vector, 1 for every other type.
	u32 ComponentCountOf(const SocketRow& socket);

	// One number of a socket's value: component `component` of a vector, m_Value for every other type.
	f32 SocketComponent(const SocketRow& socket, u32 component);

	// Writes that number; a component the socket does not have is ignored.
	void SetRowComponent(SocketRow& socket, u32 component, f32 value);

	// Card rows a socket takes: an unlinked vector input with a value takes one per component, every other socket one.
	u32 SocketRowCount(const SocketRow& socket, bool isOutput, bool isLinked);

	// One entry per socket of the view: 1 when any link touches it.
	std::vector<u8> FindLinkedSockets(const GraphView& graph);

	// World width of a node's card: a reroute is a dot, and a node without a width of its own has the default one.
	f32 NodeCardWidth(const NodeRow& node);

	// World height of a node's card. `isSocketLinked` has one entry per socket of the view.
	f32 NodeCardHeight(const GraphView& graph, const NodeRow& node, std::span<const u8> isSocketLinked);

	// Starts editing a value field of `socket` (`component` picks the field of a vector); the change the edit itself makes
	// to the view does not cancel it.
	void BeginValueEdit(CanvasState& state, const GraphView& graph, u32 socket, ValueEditType type, u32 component = 0);

	// Ends a value edit and a value drag, keeping the values already reported.
	void EndValueEdit(CanvasState& state);

	// Rebuilds the per-frame caches in `state` (layout, socket positions, link lookup, bounds).
	void ComputeLayout(CanvasState& state, const GraphView& graph);

	// True when both ends of `link` are sockets of some card. The canvas ignores any other link: it has no end to be
	// drawn from or dragged back to. Valid after ComputeLayout.
	bool HasOwnedEnds(const CanvasState& state, const LinkRow& link);

	// Files the cards and frame headers that touch `area` in the hit grid of `state`, and empties its link layer.
	//
	// Parameters:
	//   - `area` is a world rectangle: the part of the canvas on screen.
	//   - Cards are expanded by `pinRadius`.
	//   - `linkMargin` is how far from a link's curve the link hover reaches, in world units.
	//
	// Effect until the next ComputeLayout:
	//   - HitTestNode, HitTestSocket (for a radius up to `pinRadius`), HitTestFrameHeader (the overload with `state`) and
	//     FindHoveredLink then read one cell instead of every card for a point inside `area`.
	//   - A point outside it, a larger radius and a grid that did not fit are tested without the grid, with the same result.
	//
	// A call with the same arguments after a ComputeLayout that changed nothing keeps the grid as it is.
	// Call after ComputeLayout.
	void BuildHitGrid(CanvasState& state, const GraphView& graph, const Rect& area, f32 pinRadius, f32 linkMargin);

	// Hit tests in world space; return INVALID_INDEX when nothing is hit. Valid after ComputeLayout.
	u32 HitTestNode(const CanvasState& state, const GraphView& graph, Vec2 world);

	// The link whose curve passes nearest to the cursor at `mouseScreen` and within the hover distance, INVALID_INDEX when none;
	// equal distances go to the lower index. The view and `state.m_ScreenOrigin` are those of the frame. Reads the link layer of the
	// hit grid when BuildHitGrid made one, else tests every link; the result is the same. Valid after ComputeLayout.
	u32 HitTestLink(CanvasState& state, const GraphView& graph, const CanvasOptions& options, Vec2 mouseScreen);

	// The nearest socket within `radius`; a card that covers `world` hides the pins of the cards below it.
	// A reroute's sockets share its centre: left of it is the input, the centre and right of it the output.
	u32 HitTestSocket(const CanvasState& state, const GraphView& graph, Vec2 world, f32 radius);

	// Returns the highest-index frame whose header contains the world point, or INVALID_INDEX when none is hit.
	u32 HitTestFrameHeader(const GraphView& graph, Vec2 world);

	// The same, through the hit grid when BuildHitGrid made one.
	u32 HitTestFrameHeader(const CanvasState& state, const GraphView& graph, Vec2 world);

	// The socket a link dragged from `sourceSocket` can end on when `hitSocket` is under the cursor. A reroute stands
	// for its side opposite to the source, wherever it is hit; any other socket stands for itself.
	u32 LinkTargetSocket(const CanvasState& state, const GraphView& graph, u32 hitSocket, u32 sourceSocket);

	// The socket of `node` that a link dragged from `sourceSocket` connects to when it is released on the card away from
	// its sockets: from an output the first input that takes it and has no link, from an input the first output that
	// feeds it. INVALID_INDEX when nothing fits or `node` is the one the link comes from.
	u32 BodyDropSocket(const CanvasState& state, const GraphView& graph, u32 node, u32 sourceSocket);

	// The link that view node `node`, shown at `nodeRect`, can be put into: of the links running through that rectangle
	// whose output an input of the node takes and whose input an output of the node feeds, the one nearest to `cursor`.
	// Its first such sockets are used. A node that has a link of its own goes into none. Valid after ComputeLayout.
	LinkInsert FindLinkInsert(const CanvasState& state, const GraphView& graph, u32 node, const Rect& nodeRect, Vec2 cursor);

	// Value fields: an unlinked input with a value, on a card that shows its rows.
	bool HasValueField(const CanvasState& state, const GraphView& graph, u32 socket);

	// World rectangle of one field; valid when HasValueField and `component` is below ComponentCountOf the socket.
	Rect ValueFieldRect(const CanvasState& state, u32 socket, u32 component = 0);

	// Types a card edits in place: float, int and each vector component (drag, typed input), bool (click), colour (picker).
	bool IsValueFieldEditable(SocketType type);

	// The input with a field under `world` on the topmost card there; INVALID_INDEX too when the zoom hides the fields.
	// `component` (optional) receives which of its fields that is.
	u32 HitTestValueField(const CanvasState& state, const GraphView& graph, Vec2 world, u32* component = nullptr);

	// Clears the node, frame and link selection.
	void ClearSelection(CanvasState& state);

	// Selects every node and frame; the stored link selection is left intact.
	void SelectAll(CanvasState& state, const GraphView& graph);

	u32 SelectedNodeCount(const CanvasState& state);

	// Selects one link of `graph` in place of every other selection.
	void SelectLink(CanvasState& state, const GraphView& graph, u32 link);

	// The selected link as an index into `graph`; INVALID_INDEX when there is none, when the view has changed since the
	// link was selected, or while a node or a frame is selected.
	u32 SelectedLink(const CanvasState& state, const GraphView& graph);

	// Fits selected nodes when requested, falling back to all nodes and frames if none are selected.
	// Leaves the view unchanged when the graph is empty or the last canvas width is at most one pixel.
	void FitView(CanvasState& state, const GraphView& graph, bool selectionOnly);

	// Writes "3 nodes   1 link" for the last drawn canvas into `text`, which holds `size` bytes.
	void FormatGraphCounts(char* text, size_t size, const CanvasStats& stats);

	// Takes back what the left button is doing, as Escape does, ahead of a release the user did not mean (a second
	// finger turns a one-finger drag into a gesture). Call it in the current Dear ImGui context where that release is
	// queued; left presses still waiting in the input queue start nothing either.
	void RequestDragCancel(CanvasState& state);

	// Ends the drag and the value edit of a canvas that this frame does not draw: another tab hides it, or its window is
	// collapsed or minimised. A number typed on a card is reported in `events` as after a click elsewhere; everything else in
	// `events` is cleared.
	void EndHiddenCanvasEdit(CanvasState& state, const GraphView& graph, CanvasEvents& events);

	// Draws the canvas into the current ImGui window (fills the available content region) and handles input.
	void DrawCanvas(CanvasState& state, const GraphView& graph, const CanvasOptions& options, CanvasEvents& events);
} // namespace ui
