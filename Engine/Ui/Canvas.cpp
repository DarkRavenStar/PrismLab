// Engine/Ui/Canvas.cpp
// Canvas logic without drawing: layout of the cards, socket positions, hit tests, selection helpers, socket compatibility.
#include "Ui/Canvas.h"

#include <algorithm>

namespace
{
	using namespace ui;

	NodeLayout ComputeNodeLayout(const NodeRow& node)
	{
		NodeLayout layout;
		if (node.m_Flags & NODE_REROUTE)
		{
			layout.m_Rect = MakeRect(node.m_Position, { REROUTE_SIZE, REROUTE_SIZE });
			return layout;
		}
		const f32 width = node.m_Width > 0.0f ? node.m_Width : NODE_WIDTH;
		layout.m_HeaderHeight = NODE_HEADER_HEIGHT;
		f32 height = NODE_HEADER_HEIGHT;
		if (!(node.m_Flags & NODE_COLLAPSED))
		{
			const f32 rowCount = static_cast<f32>(node.m_OutputCount + node.m_InputCount);
			height += NODE_PADDING + rowCount * NODE_ROW_HEIGHT + NODE_PADDING * 0.5f;
			if (node.m_Flags & NODE_SHOW_PREVIEW)
			{
				height += NODE_PREVIEW_HEIGHT + NODE_PADDING * 0.5f;
			}
		}
		layout.m_Rect = MakeRect(node.m_Position, { width, height });
		return layout;
	}
} // namespace

namespace ui
{
	void ClearCanvasEvents(CanvasEvents& events)
	{
		events.m_MovedNodes.clear();
		events.m_MovedFrames.clear();
		events.m_MoveDelta = {};
		events.m_AddedLinks.clear();
		events.m_RemovedLinks.clear();
		events.m_MovedLinks.clear();
		events.m_WasLinkDroppedOnEmpty = false;
		events.m_DroppedLinkSocket = INVALID_INDEX;
		events.m_WasEmptyDoubleClicked = false;
		events.m_IsContextMenuRequested = false;
		events.m_ContextMenuNode = INVALID_INDEX;
		events.m_ContextMenuSocket = INVALID_INDEX;
		events.m_EditedValueSocket = INVALID_INDEX;
		events.m_EditedColorSocket = INVALID_INDEX;
		events.m_IsDeleteRequested = false;
		events.m_HasSelectionChanged = false;
		events.m_NewActiveNode = INVALID_INDEX;
		events.m_IsAddNodeRequested = false;
		events.m_IsBypassRequested = false;
		events.m_IsFrameSelectionRequested = false;
	}

	u32 SocketTypeIdOf(const SocketRow& socket)
	{
		return socket.m_TypeId != NO_TYPE_ID ? socket.m_TypeId : static_cast<u32>(socket.m_Type);
	}

	bool AreTypeIdsCompatible(const GraphView& graph, u32 from, u32 to)
	{
		if (from < graph.m_TypeCount && to < graph.m_TypeCount)
		{
			const u64 index = static_cast<u64>(from) * graph.m_TypeCount + to;
			return index < graph.m_TypeCompatibility.size() && graph.m_TypeCompatibility[index] != 0;
		}
		return from == to && from != NO_TYPE_ID; // no table entry: only a type with itself
	}

	bool CanConnectSockets(const GraphView& graph, u32 outputSocket, u32 inputSocket)
	{
		if (outputSocket >= graph.m_Sockets.size() || inputSocket >= graph.m_Sockets.size())
		{
			return false;
		}
		return AreTypeIdsCompatible
		(
			graph,
			SocketTypeIdOf(graph.m_Sockets[outputSocket]),
			SocketTypeIdOf(graph.m_Sockets[inputSocket])
		);
	}

	void ComputeLayout(CanvasState& state, const GraphView& graph)
	{
		const u32 nodeCount = static_cast<u32>(graph.m_Nodes.size());
		const u32 socketCount = static_cast<u32>(graph.m_Sockets.size());
		state.m_NodeLayouts.resize(nodeCount);
		state.m_SocketPositions.assign(socketCount, {});
		state.m_SocketOwnerNodes.assign(socketCount, INVALID_INDEX);
		state.m_SocketInputLinks.assign(socketCount, INVALID_INDEX);
		state.m_IsSocketLinked.assign(socketCount, 0);
		state.m_IsNodeSelected.resize(nodeCount, 0);
		state.m_IsFrameSelected.resize(graph.m_Frames.size(), 0);

		const bool isMoving = state.m_DragType == DragType::MOVE;
		bool hasBounds = false;
		Rect bounds{};
		for (u32 i = 0; i < nodeCount; ++i)
		{
			const NodeRow& node = graph.m_Nodes[i];
			NodeLayout layout = ComputeNodeLayout(node);
			if (isMoving && state.m_IsNodeSelected[i])
			{
				layout.m_Rect.min = layout.m_Rect.min + state.m_DragDelta;
				layout.m_Rect.max = layout.m_Rect.max + state.m_DragDelta;
			}
			state.m_NodeLayouts[i] = layout;
			bounds = hasBounds ? RectUnion(bounds, layout.m_Rect) : layout.m_Rect;
			hasBounds = true;

			const Rect& nodeRect = layout.m_Rect;
			const u32 nodeSocketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
			for (u32 socketOffset = 0; socketOffset < nodeSocketCount; ++socketOffset)
			{
				const u32 socket = node.m_FirstSocket + socketOffset;
				if (socket >= socketCount)
				{
					break;
				}
				state.m_SocketOwnerNodes[socket] = i;
				Vec2 position;
				if (node.m_Flags & NODE_REROUTE)
				{
					position = RectCenter(nodeRect);
				}
				else if (node.m_Flags & NODE_COLLAPSED)
				{
					const bool isOutput = socketOffset < node.m_OutputCount;
					position =
					{ isOutput ? nodeRect.max.x : nodeRect.min.x,
								 nodeRect.min.y + NODE_HEADER_HEIGHT * 0.5f };
				}
				else
				{
					const bool isOutput = socketOffset < node.m_OutputCount;
					const f32 y = nodeRect.min.y + NODE_HEADER_HEIGHT + NODE_PADDING +
						(static_cast<f32>(socketOffset) + 0.5f) * NODE_ROW_HEIGHT;
					position = { isOutput ? nodeRect.max.x : nodeRect.min.x, y };
				}
				state.m_SocketPositions[socket] = position;
			}
		}
		for (u32 frameIndex = 0; frameIndex < graph.m_Frames.size(); ++frameIndex)
		{
			Rect nodeRect = MakeRect(graph.m_Frames[frameIndex].m_Position, graph.m_Frames[frameIndex].m_Size);
			if (isMoving && state.m_IsFrameSelected[frameIndex])
			{
				nodeRect.min = nodeRect.min + state.m_DragDelta;
				nodeRect.max = nodeRect.max + state.m_DragDelta;
			}
			bounds = hasBounds ? RectUnion(bounds, nodeRect) : nodeRect;
			hasBounds = true;
		}
		state.m_Bounds = bounds;

		const u32 linkCount = static_cast<u32>(graph.m_Links.size());
		for (u32 linkIndex = 0; linkIndex < linkCount; ++linkIndex)
		{
			const LinkRow& link = graph.m_Links[linkIndex];
			if (link.m_FromSocket < socketCount && link.m_ToSocket < socketCount)
			{
				state.m_IsSocketLinked[link.m_FromSocket] = 1;
				state.m_IsSocketLinked[link.m_ToSocket] = 1;
				state.m_SocketInputLinks[link.m_ToSocket] = linkIndex;
			}
		}
	}

	u32 HitTestNode(const CanvasState& state, const GraphView& graph, Vec2 world)
	{
		for (u32 i = static_cast<u32>(graph.m_Nodes.size()); i-- > 0;)
		{
			if (ContainsPoint(state.m_NodeLayouts[i].m_Rect, world))
			{
				return i;
			}
		}
		return INVALID_INDEX;
	}

	u32 HitTestSocket(const CanvasState& state, const GraphView& graph, Vec2 world, f32 radius)
	{
		u32 bestSocket = INVALID_INDEX;
		f32 bestDistanceSquared = radius * radius;
		for (u32 i = static_cast<u32>(graph.m_Nodes.size()); i-- > 0;)
		{
			if (!ContainsPoint(ExpandRect(state.m_NodeLayouts[i].m_Rect, radius), world))
			{
				continue;
			}
			const NodeRow& node = graph.m_Nodes[i];
			const u32 total = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
			for (u32 s = 0; s < total; ++s)
			{
				const u32 socket = node.m_FirstSocket + s;
				if (socket >= state.m_SocketPositions.size())
				{
					break;
				}
				const Vec2 delta = world - state.m_SocketPositions[socket];
				const f32 distanceSquared = delta.x * delta.x + delta.y * delta.y;
				if (distanceSquared <= bestDistanceSquared)
				{
					bestDistanceSquared = distanceSquared;
					bestSocket = socket;
				}
			}
		}
		return bestSocket;
	}

	u32 HitTestFrameHeader(const GraphView& graph, Vec2 world)
	{
		for (u32 f = static_cast<u32>(graph.m_Frames.size()); f-- > 0;)
		{
			const FrameRow& frame = graph.m_Frames[f];
			if (ContainsPoint(MakeRect(frame.m_Position, { frame.m_Size.x, FRAME_HEADER_HEIGHT }), world))
			{
				return f;
			}
		}
		return INVALID_INDEX;
	}

	void ClearSelection(CanvasState& state)
	{
		std::fill(state.m_IsNodeSelected.begin(), state.m_IsNodeSelected.end(), u8(0));
		std::fill(state.m_IsFrameSelected.begin(), state.m_IsFrameSelected.end(), u8(0));
	}

	void SelectAll(CanvasState& state, const GraphView& graph)
	{
		state.m_IsNodeSelected.assign(graph.m_Nodes.size(), 1);
		state.m_IsFrameSelected.assign(graph.m_Frames.size(), 1);
	}

	u32 SelectedNodeCount(const CanvasState& state)
	{
		return static_cast<u32>(std::count(state.m_IsNodeSelected.begin(), state.m_IsNodeSelected.end(), u8(1)));
	}

	void CancelStaleDrag(CanvasState& state, const GraphView& graph)
	{
		if (state.m_PressedNode != INVALID_INDEX && state.m_PressedNode >= graph.m_Nodes.size())
		{
			state.m_PressedNode = INVALID_INDEX;
		}

		// The counts also protect a view that never sets its revision from an index past its rows.
		if (state.m_DragType == DragType::LINK &&
			(state.m_DragRevision != graph.m_Revision || state.m_DragSocketCount != graph.m_Sockets.size() ||
			 state.m_DragLinkCount != graph.m_Links.size()))
		{
			state.m_DragType = DragType::NONE;
			state.m_LinkSourceSocket = INVALID_INDEX;
			state.m_DetachedLink = INVALID_INDEX;
		}

		ValueFieldEdit& edit = state.m_ValueEdit;
		if (edit.m_Type != ValueEditType::NONE)
		{
			const bool isSameShape =
				edit.m_SocketCount == graph.m_Sockets.size() && edit.m_LinkCount == graph.m_Links.size();
			const bool isExpectedRevision = edit.m_Revision == graph.m_Revision || edit.m_IsOwnChangePending;
			if (!isSameShape || !isExpectedRevision || edit.m_Socket >= graph.m_Sockets.size())
			{
				EndValueEdit(state);
			}
			else
			{
				edit.m_Revision = graph.m_Revision;
				edit.m_IsOwnChangePending = false;
			}
		}
	}

	void BeginValueEdit(CanvasState& state, const GraphView& graph, u32 socket, ValueEditType type)
	{
		ValueFieldEdit& edit = state.m_ValueEdit;
		edit = {};
		edit.m_Type = type;
		edit.m_Socket = socket;
		edit.m_Revision = graph.m_Revision;
		edit.m_SocketCount = static_cast<u32>(graph.m_Sockets.size());
		edit.m_LinkCount = static_cast<u32>(graph.m_Links.size());
		edit.m_IsPopupOpenRequested = type == ValueEditType::TEXT_INPUT || type == ValueEditType::COLOR_PICKER;
		if (socket < graph.m_Sockets.size())
		{
			edit.m_DragValue = graph.m_Sockets[socket].m_Value;
		}
	}

	void EndValueEdit(CanvasState& state)
	{
		state.m_ValueEdit = {};
		if (state.m_DragType == DragType::VALUE)
		{
			state.m_DragType = DragType::NONE;
		}
	}

	bool HasValueField(const CanvasState& state, const GraphView& graph, u32 socket)
	{
		if (socket >= graph.m_Sockets.size() || socket >= state.m_SocketOwnerNodes.size())
		{
			return false;
		}
		const u32 nodeIndex = state.m_SocketOwnerNodes[socket];
		if (nodeIndex >= graph.m_Nodes.size())
		{
			return false;
		}
		const NodeRow& node = graph.m_Nodes[nodeIndex];
		const bool isOutput = socket - node.m_FirstSocket < node.m_OutputCount;
		if (isOutput || (node.m_Flags & (NODE_REROUTE | NODE_COLLAPSED)) != 0 || state.m_IsSocketLinked[socket] != 0)
		{
			return false;
		}
		const SocketRow& row = graph.m_Sockets[socket];
		return row.m_HasValue && row.m_Type != SocketType::SHADER && row.m_Type != SocketType::TEXTURE &&
			row.m_Type != SocketType::STRING && row.m_Type != SocketType::UNKNOWN;
	}

	Rect ValueFieldRect(const CanvasState& state, u32 socket)
	{
		const Rect& card = state.m_NodeLayouts[state.m_SocketOwnerNodes[socket]].m_Rect;
		const f32 width = card.max.x - card.min.x;
		const f32 centerY = state.m_SocketPositions[socket].y;
		const f32 halfHeight = NODE_ROW_HEIGHT * VALUE_FIELD_HALF_HEIGHT_FRACTION;
		return
		{
			.min = { card.min.x + width * VALUE_FIELD_LEFT_FRACTION, centerY - halfHeight },
			.max = { card.max.x - VALUE_FIELD_RIGHT_MARGIN, centerY + halfHeight },
		};
	}

	bool IsValueFieldEditable(SocketType type)
	{
		return type == SocketType::FLOAT || type == SocketType::INT || type == SocketType::BOOL ||
			type == SocketType::COLOR;
	}

	u32 HitTestValueField(const CanvasState& state, const GraphView& graph, Vec2 world)
	{
		if (state.m_View.m_Zoom < TEXT_MIN_ZOOM)
		{
			return INVALID_INDEX;
		}
		const u32 nodeIndex = HitTestNode(state, graph, world);
		if (nodeIndex == INVALID_INDEX)
		{
			return INVALID_INDEX;
		}
		const NodeRow& node = graph.m_Nodes[nodeIndex];
		for (u32 inputOffset = 0; inputOffset < node.m_InputCount; ++inputOffset)
		{
			const u32 socket = node.m_FirstSocket + node.m_OutputCount + inputOffset;
			if (HasValueField(state, graph, socket) && ContainsPoint(ValueFieldRect(state, socket), world))
			{
				return socket;
			}
		}
		return INVALID_INDEX;
	}

	void FitView(CanvasState& state, const GraphView& graph, bool selectionOnly)
	{
		ComputeLayout(state, graph);
		bool hasBox = false;
		Rect fitBounds{};
		if (selectionOnly)
		{
			for (u32 i = 0; i < state.m_NodeLayouts.size(); ++i)
			{
				if (state.m_IsNodeSelected[i])
				{
					fitBounds =
						hasBox ? RectUnion(fitBounds, state.m_NodeLayouts[i].m_Rect) : state.m_NodeLayouts[i].m_Rect;
					hasBox = true;
				}
			}
		}
		if (!hasBox)
		{
			fitBounds = state.m_Bounds;
			hasBox = !graph.m_Nodes.empty() || !graph.m_Frames.empty();
		}
		if (hasBox && state.m_ScreenSize.x > 1.0f)
		{
			state.m_View = FitViewToRect(fitBounds, state.m_ScreenSize, FIT_MARGIN, 1.0f);
		}
	}
} // namespace ui
