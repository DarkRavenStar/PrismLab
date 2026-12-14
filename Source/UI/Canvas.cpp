// Source/UI/Canvas.cpp
// Canvas logic without drawing: layout of the cards, socket positions, hit tests, selection helpers, socket compatibility.
#include "UI/Canvas.h"

#include <algorithm>
#include <limits>

namespace
{
	using namespace ui;

	// pieces a link is cut into to meet it with a dropped node
	constexpr u32 INSERT_CURVE_SEGMENTS = 32;

	// The card's rectangle at its stored position. `height` is NodeCardHeight of the node.
	NodeLayout ComputeNodeLayout(const NodeRow& node, f32 height)
	{
		NodeLayout layout;

		if (node.m_Flags & NODE_REROUTE)
		{
			layout.m_Rect = MakeRect(node.m_Position, { .x = REROUTE_SIZE, .y = height });

			return layout;
		}

		const f32 width = node.m_Width > 0.0f ? node.m_Width : NODE_WIDTH;
		layout.m_HeaderHeight = NODE_HEADER_HEIGHT;
		layout.m_Rect = MakeRect(node.m_Position, { .x = width, .y = height });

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
		events.m_NodeInsert = {};
		events.m_AddedLinks.clear();
		events.m_RemovedLinks.clear();
		events.m_MovedLinks.clear();
		events.m_WasLinkDroppedOnEmpty = false;
		events.m_DroppedLinkSocket = INVALID_INDEX;
		events.m_WasEmptyDoubleClicked = false;
		events.m_IsContextMenuRequested = false;
		events.m_ContextMenuNode = INVALID_INDEX;
		events.m_ContextMenuSocket = INVALID_INDEX;
		events.m_ContextMenuComponent = 0;
		events.m_EditedValueSocket = INVALID_INDEX;
		events.m_EditedValueComponent = 0;
		events.m_EditedColorSocket = INVALID_INDEX;
		events.m_IsDeleteRequested = false;
		events.m_IsDeleteAndReconnectRequested = false;
		events.m_HasSelectionChanged = false;
		events.m_NewActiveNode = INVALID_INDEX;
		events.m_IsAddNodeRequested = false;
		events.m_IsBypassRequested = false;
		events.m_IsFrameSelectionRequested = false;
		events.m_IsCopyRequested = false;
		events.m_IsCutRequested = false;
		events.m_IsPasteRequested = false;
		events.m_IsDuplicateRequested = false;
		events.m_IsPointerOnCanvas = false;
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

			return index < graph.m_TypeCompatibility.size() &&
				graph.m_TypeCompatibility[index] != 0;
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

	u32 ComponentCountOf(const SocketRow& socket)
	{
		if (socket.m_Type != SocketType::VECTOR)
		{
			return 1;
		}

		return std::clamp<u32>(socket.m_ComponentCount, 1, MAX_VECTOR_COMPONENTS);
	}

	f32 SocketComponent(const SocketRow& socket, u32 component)
	{
		if (socket.m_Type != SocketType::VECTOR)
		{
			return socket.m_Value;
		}

		return component < ComponentCountOf(socket) ? socket.m_Vector[component] : 0.0f;
	}

	void SetRowComponent(SocketRow& socket, u32 component, f32 value)
	{
		if (component >= ComponentCountOf(socket))
		{
			return;
		}

		if (socket.m_Type == SocketType::VECTOR)
		{
			socket.m_Vector[component] = value;
		}
		else
		{
			socket.m_Value = value;
		}
	}

	u32 SocketRowCount(const SocketRow& socket, bool isOutput, bool isLinked)
	{
		return isOutput || isLinked || !socket.m_HasValue ? 1u : ComponentCountOf(socket);
	}

	std::vector<u8> FindLinkedSockets(const GraphView& graph)
	{
		std::vector<u8> isSocketLinked(graph.m_Sockets.size(), 0);

		for (const LinkRow& link : graph.m_Links)
		{
			if (link.m_FromSocket < isSocketLinked.size() &&
				link.m_ToSocket < isSocketLinked.size())
			{
				isSocketLinked[link.m_FromSocket] = 1;
				isSocketLinked[link.m_ToSocket] = 1;
			}
		}

		return isSocketLinked;
	}

	f32 NodeCardHeight(
		const GraphView& graph,
		const NodeRow& node,
		std::span<const u8> isSocketLinked
	)
	{
		if (node.m_Flags & NODE_REROUTE)
		{
			return REROUTE_SIZE;
		}

		if (node.m_Flags & NODE_COLLAPSED)
		{
			return NODE_HEADER_HEIGHT;
		}

		u32 rowCount = 0;
		const u32 nodeSocketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;

		for (u32 socketOffset = 0; socketOffset < nodeSocketCount; ++socketOffset)
		{
			const u32 socket = node.m_FirstSocket + socketOffset;

			if (socket >= graph.m_Sockets.size())
			{
				++rowCount;
				continue;
			}

			const bool isOutput = socketOffset < node.m_OutputCount;
			const bool isLinked = socket < isSocketLinked.size() && isSocketLinked[socket] != 0;
			rowCount += SocketRowCount(graph.m_Sockets[socket], isOutput, isLinked);
		}

		f32 height = NODE_HEADER_HEIGHT + NODE_PADDING +
			static_cast<f32>(rowCount) * NODE_ROW_HEIGHT + NODE_PADDING * 0.5f;

		if (node.m_Flags & NODE_SHOW_PREVIEW)
		{
			height += NODE_PREVIEW_HEIGHT + NODE_PADDING * 0.5f;
		}

		return height;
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

		// Owners and links first: a link counts only between sockets of cards, and a link changes the height of the card
		// whose input it feeds.
		for (u32 i = 0; i < nodeCount; ++i)
		{
			const NodeRow& node = graph.m_Nodes[i];
			const u32 nodeSocketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;

			for (u32 socketOffset = 0; socketOffset < nodeSocketCount; ++socketOffset)
			{
				const u32 socket = node.m_FirstSocket + socketOffset;

				if (socket >= socketCount)
				{
					break;
				}

				state.m_SocketOwnerNodes[socket] = i;
			}
		}

		const u32 linkCount = static_cast<u32>(graph.m_Links.size());

		for (u32 linkIndex = 0; linkIndex < linkCount; ++linkIndex)
		{
			const LinkRow& link = graph.m_Links[linkIndex];

			if (HasOwnedEnds(state, link))
			{
				state.m_IsSocketLinked[link.m_FromSocket] = 1;
				state.m_IsSocketLinked[link.m_ToSocket] = 1;
				state.m_SocketInputLinks[link.m_ToSocket] = linkIndex;
			}
		}

		const bool isMoving = state.m_DragType == DragType::MOVE;
		bool hasBounds = false;
		Rect bounds{};

		for (u32 i = 0; i < nodeCount; ++i)
		{
			const NodeRow& node = graph.m_Nodes[i];
			NodeLayout layout =
				ComputeNodeLayout(node, NodeCardHeight(graph, node, state.m_IsSocketLinked));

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
			u32 rowOffset = 0; // card rows above the socket

			for (u32 socketOffset = 0; socketOffset < nodeSocketCount; ++socketOffset)
			{
				const u32 socket = node.m_FirstSocket + socketOffset;

				if (socket >= socketCount)
				{
					break;
				}

				Vec2 position;

				if (node.m_Flags & NODE_REROUTE)
				{
					position = RectCenter(nodeRect);
				}
				else if (node.m_Flags & NODE_COLLAPSED)
				{
					const bool isOutput = socketOffset < node.m_OutputCount;
					position =
					{ .x = isOutput ? nodeRect.max.x : nodeRect.min.x,
								 .y = nodeRect.min.y + NODE_HEADER_HEIGHT * 0.5f };
				}
				else
				{
					const bool isOutput = socketOffset < node.m_OutputCount;
					const f32 y = nodeRect.min.y + NODE_HEADER_HEIGHT + NODE_PADDING +
						(static_cast<f32>(rowOffset) + 0.5f) * NODE_ROW_HEIGHT;
					position = { .x = isOutput ? nodeRect.max.x : nodeRect.min.x, .y = y };
					rowOffset += SocketRowCount
					(
						graph.m_Sockets[socket],
						isOutput,
						state.m_IsSocketLinked[socket] != 0
					);
				}

				state.m_SocketPositions[socket] = position;
			}
		}

		for (u32 frameIndex = 0; frameIndex < graph.m_Frames.size(); ++frameIndex)
		{
			Rect nodeRect =
				MakeRect(graph.m_Frames[frameIndex].m_Position, graph.m_Frames[frameIndex].m_Size);

			if (isMoving && state.m_IsFrameSelected[frameIndex])
			{
				nodeRect.min = nodeRect.min + state.m_DragDelta;
				nodeRect.max = nodeRect.max + state.m_DragDelta;
			}

			bounds = hasBounds ? RectUnion(bounds, nodeRect) : nodeRect;
			hasBounds = true;
		}

		state.m_Bounds = bounds;
	}

	bool HasOwnedEnds(const CanvasState& state, const LinkRow& link)
	{
		const std::size_t socketCount = state.m_SocketOwnerNodes.size();

		return link.m_FromSocket < socketCount && link.m_ToSocket < socketCount &&
			state.m_SocketOwnerNodes[link.m_FromSocket] != INVALID_INDEX &&
			state.m_SocketOwnerNodes[link.m_ToSocket] != INVALID_INDEX;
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
			const bool isTwoSidedReroute = (node.m_Flags & NODE_REROUTE) != 0 &&
				node.m_OutputCount > 0 && node.m_InputCount > 0;
			const bool isInputHalf = world.x < RectCenter(state.m_NodeLayouts[i].m_Rect).x;

			for (u32 s = 0; s < total; ++s)
			{
				const u32 socket = node.m_FirstSocket + s;

				if (socket >= state.m_SocketPositions.size())
				{
					break;
				}

				const bool isOutput = s < node.m_OutputCount;

				if (isTwoSidedReroute && isOutput == isInputHalf)
				{
					continue; // equally near: the half of the reroute that was hit picks the side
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

	u32 LinkTargetSocket(
		const CanvasState& state,
		const GraphView& graph,
		u32 hitSocket,
		u32 sourceSocket
	)
	{
		if (hitSocket >= state.m_SocketOwnerNodes.size() ||
			sourceSocket >= state.m_SocketOwnerNodes.size())
		{
			return hitSocket;
		}

		const u32 hitNode = state.m_SocketOwnerNodes[hitSocket];
		const u32 sourceNode = state.m_SocketOwnerNodes[sourceSocket];

		if (hitNode >= graph.m_Nodes.size() || sourceNode >= graph.m_Nodes.size())
		{
			return hitSocket;
		}

		const NodeRow& reroute = graph.m_Nodes[hitNode];

		if ((reroute.m_Flags & NODE_REROUTE) == 0 || reroute.m_OutputCount == 0 ||
			reroute.m_InputCount == 0)
		{
			return hitSocket;
		}

		const NodeRow& source = graph.m_Nodes[sourceNode];
		const bool isFromOutput = sourceSocket - source.m_FirstSocket < source.m_OutputCount;
		// Outputs come first in a node's socket rows.
		const u32 socket = reroute.m_FirstSocket + (isFromOutput ? reroute.m_OutputCount : 0u);

		return socket < state.m_SocketOwnerNodes.size() ? socket : hitSocket;
	}

	u32 BodyDropSocket(const CanvasState& state, const GraphView& graph, u32 node, u32 sourceSocket)
	{
		if (node >= graph.m_Nodes.size() || sourceSocket >= state.m_SocketOwnerNodes.size())
		{
			return INVALID_INDEX;
		}

		const u32 sourceNode = state.m_SocketOwnerNodes[sourceSocket];

		if (sourceNode >= graph.m_Nodes.size() || sourceNode == node)
		{
			return INVALID_INDEX;
		}

		const NodeRow& source = graph.m_Nodes[sourceNode];
		const bool isFromOutput = sourceSocket - source.m_FirstSocket < source.m_OutputCount;
		const NodeRow& target = graph.m_Nodes[node];
		// Outputs come first in a node's socket rows.
		const u32 first = target.m_FirstSocket + (isFromOutput ? target.m_OutputCount : 0u);
		const u32 end = first + (isFromOutput ? target.m_InputCount : target.m_OutputCount);

		for (u32 socket = first; socket < end && socket < state.m_SocketOwnerNodes.size(); ++socket)
		{
			const bool isFitting = isFromOutput
				? state.m_SocketInputLinks[socket] == INVALID_INDEX &&
					CanConnectSockets(graph, sourceSocket, socket)
				: CanConnectSockets(graph, socket, sourceSocket);

			if (isFitting)
			{
				return socket;
			}
		}

		return INVALID_INDEX;
	}

	LinkInsert FindLinkInsert(
		const CanvasState& state,
		const GraphView& graph,
		u32 node,
		const Rect& nodeRect,
		Vec2 cursor
	)
	{
		LinkInsert best;

		if (node >= graph.m_Nodes.size())
		{
			return best;
		}

		const NodeRow& row = graph.m_Nodes[node];
		// Outputs come first in a node's socket rows.
		const u32 firstInput = row.m_FirstSocket + row.m_OutputCount;
		const u32 end = std::min
		(
			firstInput + row.m_InputCount,
			static_cast<u32>(state.m_SocketOwnerNodes.size())
		);

		for (u32 socket = row.m_FirstSocket; socket < end; ++socket)
		{
			if (state.m_IsSocketLinked[socket])
			{
				return best;
			}
		}

		f32 bestDistance = std::numeric_limits<f32>::max();

		for (u32 linkIndex = 0; linkIndex < graph.m_Links.size(); ++linkIndex)
		{
			const LinkRow& link = graph.m_Links[linkIndex];

			if (!HasOwnedEnds(state, link))
			{
				continue;
			}

			// AABB pre-filter on the endpoints, before any curve is built: the handles of a link curve are horizontal, so its
			// y extent is exactly the span of its two end points. A link wholly above or below the card cannot cross it.
			const Vec2 fromPosition = state.m_SocketPositions[link.m_FromSocket];
			const Vec2 toPosition = state.m_SocketPositions[link.m_ToSocket];

			if (std::max(fromPosition.y, toPosition.y) < nodeRect.min.y ||
				std::min(fromPosition.y, toPosition.y) > nodeRect.max.y)
			{
				continue;
			}

			const Bezier curve = MakeLinkCurve(fromPosition, toPosition);

			if (!DoRectsOverlap(BezierBounds(curve), nodeRect) ||
				!DoesBezierCrossRect(curve, nodeRect, INSERT_CURVE_SEGMENTS))
			{
				continue;
			}

			const f32 distance = DistanceToBezier(curve, cursor, INSERT_CURVE_SEGMENTS);

			if (distance >= bestDistance)
			{
				continue;
			}

			LinkInsert insert =
			{
				.m_Link = linkIndex,
				.m_Node = node,
			};

			for (u32 socket = firstInput; socket < end && insert.m_InputSocket == INVALID_INDEX;
				 ++socket)
			{
				if (CanConnectSockets(graph, link.m_FromSocket, socket))
				{
					insert.m_InputSocket = socket;
				}
			}

			for (u32 socket = row.m_FirstSocket;
				 socket < firstInput && socket < end && insert.m_OutputSocket == INVALID_INDEX;
				 ++socket)
			{
				if (CanConnectSockets(graph, socket, link.m_ToSocket))
				{
					insert.m_OutputSocket = socket;
				}
			}

			if (insert.m_InputSocket != INVALID_INDEX && insert.m_OutputSocket != INVALID_INDEX)
			{
				best = insert;
				bestDistance = distance;
			}
		}

		return best;
	}

	u32 HitTestFrameHeader(const GraphView& graph, Vec2 world)
	{
		for (u32 f = static_cast<u32>(graph.m_Frames.size()); f-- > 0;)
		{
			const FrameRow& frame = graph.m_Frames[f];

			if (ContainsPoint
				(
					MakeRect(frame.m_Position, { .x = frame.m_Size.x, .y = FRAME_HEADER_HEIGHT }),
					world
				))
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
		state.m_LinkSelection = {};
	}

	void SelectLink(CanvasState& state, const GraphView& graph, u32 link)
	{
		ClearSelection(state);
		state.m_LinkSelection =
		{
			.m_Link = link,
			.m_Revision = graph.m_Revision,
			.m_SocketCount = static_cast<u32>(graph.m_Sockets.size()),
			.m_LinkCount = static_cast<u32>(graph.m_Links.size()),
		};
	}

	u32 SelectedLink(const CanvasState& state, const GraphView& graph)
	{
		const LinkSelection& selection = state.m_LinkSelection;
		const bool isSameView = selection.m_Revision == graph.m_Revision &&
			selection.m_SocketCount == graph.m_Sockets.size() &&
			selection.m_LinkCount == graph.m_Links.size();

		const auto isSet = [](u8 isSelected) { return isSelected != 0; };

		if (!isSameView || selection.m_Link >= graph.m_Links.size() ||
			std::ranges::any_of(state.m_IsNodeSelected, isSet) ||
			std::ranges::any_of(state.m_IsFrameSelected, isSet))
		{
			return INVALID_INDEX;
		}

		return selection.m_Link;
	}

	void SelectAll(CanvasState& state, const GraphView& graph)
	{
		state.m_IsNodeSelected.assign(graph.m_Nodes.size(), 1);
		state.m_IsFrameSelected.assign(graph.m_Frames.size(), 1);
	}

	u32 SelectedNodeCount(const CanvasState& state)
	{
		return static_cast<u32>
		(
			std::count(state.m_IsNodeSelected.begin(), state.m_IsNodeSelected.end(), u8(1))
		);
	}

	void CancelStaleDrag(CanvasState& state, const GraphView& graph)
	{
		if (state.m_PressedNode != INVALID_INDEX && state.m_PressedNode >= graph.m_Nodes.size())
		{
			state.m_PressedNode = INVALID_INDEX;
		}

		if (state.m_DragType == DragType::LINK || state.m_DragType == DragType::MOVE ||
			state.m_DragType == DragType::BOX_SELECT)
		{
			// The counts also protect a view that never sets its revision from an index past its rows.
			const bool isSameShape = state.m_DragSocketCount == graph.m_Sockets.size() &&
				state.m_DragLinkCount == graph.m_Links.size();

			const bool isExpectedRevision =
				state.m_DragRevision == graph.m_Revision || state.m_IsDragChangeExpected;
			state.m_IsDragChangeExpected = false;

			if (!isSameShape || !isExpectedRevision)
			{
				EndDrag(state);
			}
			else
			{
				state.m_DragRevision = graph.m_Revision;
			}
		}

		ValueFieldEdit& edit = state.m_ValueEdit;

		if (edit.m_Type != ValueEditType::NONE)
		{
			const bool isSameShape = edit.m_SocketCount == graph.m_Sockets.size() &&
				edit.m_LinkCount == graph.m_Links.size();

			// A document applies a reported value as one revision step; any other step is a change from elsewhere.
			const bool isOwnChange =
				edit.m_IsOwnChangePending && graph.m_Revision == edit.m_Revision + 1;
			const bool isExpectedRevision = edit.m_Revision == graph.m_Revision || isOwnChange;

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

	void EndDrag(CanvasState& state)
	{
		state.m_DragType = DragType::NONE;
		state.m_IsDragChangeExpected = false;
		state.m_DragDelta = {};
		state.m_InsertTarget = {};
		state.m_PressedNode = INVALID_INDEX; // a row index: it may name another node after a change
		state.m_PressedLink = INVALID_INDEX;
		state.m_LinkSourceSocket = INVALID_INDEX;
		state.m_DetachedLink = INVALID_INDEX;
		state.m_BreakSocket = INVALID_INDEX;
	}

	void BeginValueEdit(
		CanvasState& state,
		const GraphView& graph,
		u32 socket,
		ValueEditType type,
		u32 component
	)
	{
		ValueFieldEdit& edit = state.m_ValueEdit;
		edit = {};
		edit.m_Type = type;
		edit.m_Socket = socket;
		edit.m_Component = component;
		edit.m_Revision = graph.m_Revision;
		edit.m_SocketCount = static_cast<u32>(graph.m_Sockets.size());
		edit.m_LinkCount = static_cast<u32>(graph.m_Links.size());
		edit.m_IsPopupOpenRequested =
			type == ValueEditType::TEXT_INPUT || type == ValueEditType::COLOR_PICKER;

		if (socket < graph.m_Sockets.size())
		{
			edit.m_StartValue = SocketComponent(graph.m_Sockets[socket], component);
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

		if (isOutput || (node.m_Flags & (NODE_REROUTE | NODE_COLLAPSED)) != 0 ||
			state.m_IsSocketLinked[socket] != 0)
		{
			return false;
		}

		const SocketRow& row = graph.m_Sockets[socket];

		return row.m_HasValue && row.m_Type != SocketType::SHADER &&
			row.m_Type != SocketType::TEXTURE && row.m_Type != SocketType::STRING &&
			row.m_Type != SocketType::UNKNOWN;
	}

	Rect ValueFieldRect(const CanvasState& state, u32 socket, u32 component)
	{
		const Rect& card = state.m_NodeLayouts[state.m_SocketOwnerNodes[socket]].m_Rect;
		const f32 width = card.max.x - card.min.x;
		const f32 centerY =
			state.m_SocketPositions[socket].y + static_cast<f32>(component) * NODE_ROW_HEIGHT;
		const f32 halfHeight = NODE_ROW_HEIGHT * VALUE_FIELD_HALF_HEIGHT_FRACTION;

		return
		{
			.min =
			{ .x = card.min.x + width * VALUE_FIELD_LEFT_FRACTION,
					 .y = centerY - halfHeight },
			.max = { .x = card.max.x - VALUE_FIELD_RIGHT_MARGIN, .y = centerY + halfHeight },
		};
	}

	bool IsValueFieldEditable(SocketType type)
	{
		return type == SocketType::FLOAT || type == SocketType::INT || type == SocketType::BOOL ||
			type == SocketType::COLOR || type == SocketType::VECTOR;
	}

	u32 HitTestValueField(
		const CanvasState& state,
		const GraphView& graph,
		Vec2 world,
		u32* component
	)
	{
		const u32 nodeIndex = HitTestNode(state, graph, world);

		if (nodeIndex == INVALID_INDEX)
		{
			return INVALID_INDEX;
		}

		const NodeRow& node = graph.m_Nodes[nodeIndex];

		for (u32 inputOffset = 0; inputOffset < node.m_InputCount; ++inputOffset)
		{
			const u32 socket = node.m_FirstSocket + node.m_OutputCount + inputOffset;

			if (!HasValueField(state, graph, socket))
			{
				continue;
			}

			for (u32 field = 0; field < ComponentCountOf(graph.m_Sockets[socket]); ++field)
			{
				if (!ContainsPoint(ValueFieldRect(state, socket, field), world))
				{
					continue;
				}

				if (component != nullptr)
				{
					*component = field;
				}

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
					fitBounds = hasBox ? RectUnion(fitBounds, state.m_NodeLayouts[i].m_Rect)
									   : state.m_NodeLayouts[i].m_Rect;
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
			// the margin is in unscaled pixels, like every screen size in the canvas
			const f32 pixelScale = state.m_View.m_PixelScale;
			state.m_View = FitViewToRect
			(
				fitBounds,
				state.m_ScreenSize,
				FIT_MARGIN * pixelScale,
				1.0f,
				pixelScale
			);
		}
	}
} // namespace ui
