// Source/UI/Canvas.cpp
// Canvas logic without drawing: layout of the cards, socket positions, hit tests, selection helpers, socket compatibility.

#include "UI/Canvas.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <type_traits>

#include "Profile/Profile.h"

namespace
{
	// pieces a link is cut into to meet it with a dropped node
	constexpr u32 INSERT_CURVE_SEGMENTS = 32;

	// The card's rectangle at its stored position. `height` is NodeCardHeight of the node.
	ui::NodeLayout ComputeNodeLayout(const ui::NodeRow& node, f32 height)
	{
		const bool isReroute = (node.m_Flags & ui::NODE_REROUTE) != 0;

		ui::NodeLayout layout;
		layout.m_Rect = ui::MakeRect(node.m_Position, { .x = ui::NodeCardWidth(node), .y = height });

		if (!isReroute)
		{
			layout.m_HeaderHeight = ui::NODE_HEADER_HEIGHT;
		}

		return layout;
	}

	// One selection flag per node and frame of the view; new ones are clear.
	void SizeSelectionTo(ui::CanvasState& state, const ui::GraphView& graph)
	{
		state.m_IsNodeSelected.Resize(static_cast<u32>(graph.m_Nodes.size()));
		state.m_IsFrameSelected.Resize(static_cast<u32>(graph.m_Frames.size()));
	}

	// Makes `saved` equal to `now`; true when it was not.
	template <typename T>
	bool Resync(std::vector<T>& saved, std::span<const T> now)
	{
		static_assert(std::is_trivially_copyable_v<T>);

		// an empty span may have a null data(), which memcmp must not see
		const bool isNowEmpty = now.empty();
		bool isSame = saved.size() == now.size();

		if (isSame && !isNowEmpty)
		{
			isSame = std::memcmp(saved.data(), now.data(), now.size() * sizeof(T)) == 0;
		}

		if (isSame)
		{
			return false;
		}

		saved.assign(now.begin(), now.end());

		return true;
	}

	// Empties the hit grid when anything it was built from differs from the last layout: exact byte comparisons, no hashing.
	void EmptyHitGridIfChanged(ui::CanvasState& state, const ui::GraphView& graph)
	{
		ui::HitGridInputs& saved = state.m_HitGridInputs;
		bool isChanged = Resync<ui::NodeLayout>(saved.m_NodeLayouts, state.m_NodeLayouts);
		isChanged |= Resync<core::Vec2>(saved.m_SocketPositions, state.m_SocketPositions);
		isChanged |= Resync<u32>(saved.m_SocketOwnerNodes, state.m_SocketOwnerNodes);
		isChanged |= Resync<ui::LinkRow>(saved.m_Links, graph.m_Links);

		if (saved.m_FrameHeaders.size() != graph.m_Frames.size())
		{
			saved.m_FrameHeaders.resize(graph.m_Frames.size());
			isChanged = true;
		}

		for (u32 f = 0; f < graph.m_Frames.size(); ++f)
		{
			const ui::FrameRow& frame = graph.m_Frames[f];
			const ui::Rect header = ui::MakeRect(frame.m_Position, { .x = frame.m_Size.x, .y = ui::FRAME_HEADER_HEIGHT });

			if (std::memcmp(&header, &saved.m_FrameHeaders[f], sizeof(ui::Rect)) != 0)
			{
				saved.m_FrameHeaders[f] = header;
				isChanged = true;
			}
		}

		if (isChanged)
		{
			ui::InvalidateHitGrid(state.m_HitGrid);
		}
	}

	// Brute-force node test: every node, topmost first.
	u32 HitTestNodeBruteForce(const ui::CanvasState& state, const ui::GraphView& graph, core::Vec2 world)
	{
		for (u32 i = static_cast<u32>(graph.m_Nodes.size()); i-- > 0;)
		{
			if (ui::ContainsPoint(state.m_NodeLayouts[i].m_Rect, world))
			{
				return i;
			}
		}

		return ui::INVALID_INDEX;
	}

	// The ids of the node run of a cell (nodes come first, ascending) end where the frame run starts.
	const u32* EndOfNodeRun(const ui::HitCell& cell)
	{
		const u32* end = cell.m_Begin;

		while (end != cell.m_End && *end < ui::HIT_ID_FRAME)
		{
			++end;
		}

		return end;
	}

	// Updates the nearest socket of node `i` within `radius` of `world`. Visited topmost node first: an equal distance
	// goes to the later visit.
	void TestNodeSockets
	(
		const ui::CanvasState& state,
		const ui::GraphView& graph,
		u32 i,
		core::Vec2 world,
		f32 radius,
		u32& bestSocket,
		f32& bestDistanceSquared
	)
	{
		if (!ui::ContainsPoint(ui::ExpandRect(state.m_NodeLayouts[i].m_Rect, radius), world))
		{
			return;
		}

		const ui::NodeRow& node = graph.m_Nodes[i];
		const u32 total = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
		const bool isTwoSidedReroute =
			(node.m_Flags & ui::NODE_REROUTE) != 0 && node.m_OutputCount > 0 && node.m_InputCount > 0;
		const bool isInputHalf = world.x < ui::RectCenter(state.m_NodeLayouts[i].m_Rect).x;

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

			const core::Vec2 delta = world - state.m_SocketPositions[socket];
			const f32 distanceSquared = delta.x * delta.x + delta.y * delta.y;
			// A collapsed card shows one pin per side for all its sockets of that side: the first one that a link ends on
			// stands for the pin, else the first one.
			const bool isBestOnThisPin = (node.m_Flags & ui::NODE_COLLAPSED) != 0 &&
				bestSocket >= node.m_FirstSocket &&
				bestSocket < socket &&
				distanceSquared == bestDistanceSquared;
			const bool keepsBest =
				isBestOnThisPin && (state.m_IsSocketLinked[bestSocket] != 0 || state.m_IsSocketLinked[socket] == 0);

			if (distanceSquared <= bestDistanceSquared && !keepsBest)
			{
				bestDistanceSquared = distanceSquared;
				bestSocket = socket;
			}
		}
	}

	bool IsOnFrameHeader(const ui::GraphView& graph, u32 f, core::Vec2 world)
	{
		const ui::FrameRow& frame = graph.m_Frames[f];

		return ui::ContainsPoint(ui::MakeRect(frame.m_Position, { .x = frame.m_Size.x, .y = ui::FRAME_HEADER_HEIGHT }), world);
	}

	// Records which node owns each socket.
	void AssignSocketOwners(ui::CanvasState& state, const ui::GraphView& graph)
	{
		const u32 nodeCount = static_cast<u32>(graph.m_Nodes.size());
		const u32 socketCount = static_cast<u32>(graph.m_Sockets.size());

		for (u32 i = 0; i < nodeCount; ++i)
		{
			const ui::NodeRow& node = graph.m_Nodes[i];
			const u32 nodeSocketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
			const u32 endSocket = std::min(node.m_FirstSocket + nodeSocketCount, socketCount);

			for (u32 socket = node.m_FirstSocket; socket < endSocket; ++socket)
			{
				state.m_SocketOwnerNodes[socket] = i;
			}
		}
	}

	// Marks the linked sockets and records the link that feeds each input.
	void MarkLinkedSockets(ui::CanvasState& state, const ui::GraphView& graph)
	{
		const u32 linkCount = static_cast<u32>(graph.m_Links.size());

		for (u32 linkIndex = 0; linkIndex < linkCount; ++linkIndex)
		{
			const ui::LinkRow& link = graph.m_Links[linkIndex];

			if (!ui::HasOwnedEnds(state, link))
			{
				continue;
			}

			state.m_IsSocketLinked[link.m_FromSocket] = 1;
			state.m_IsSocketLinked[link.m_ToSocket] = 1;
			state.m_SocketInputLinks[link.m_ToSocket] = linkIndex;
		}
	}

	// Writes the world position of every socket of `node`, whose card occupies `nodeRect`.
	void PlaceNodeSockets(ui::CanvasState& state, const ui::GraphView& graph, const ui::NodeRow& node, const ui::Rect& nodeRect)
	{
		const u32 socketCount = static_cast<u32>(graph.m_Sockets.size());
		const u32 nodeSocketCount = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
		u32 rowOffset = 0; // card rows above the socket

		for (u32 socketOffset = 0; socketOffset < nodeSocketCount; ++socketOffset)
		{
			const u32 socket = node.m_FirstSocket + socketOffset;

			if (socket >= socketCount)
			{
				break;
			}

			core::Vec2 position;

			if (node.m_Flags & ui::NODE_REROUTE)
			{
				position = ui::RectCenter(nodeRect);
			}
			else if (node.m_Flags & ui::NODE_COLLAPSED)
			{
				const bool isOutput = socketOffset < node.m_OutputCount;
				position =
				{
					.x = isOutput ? nodeRect.max.x : nodeRect.min.x,
					.y = nodeRect.min.y + ui::NODE_HEADER_HEIGHT * 0.5f,
				};
			}
			else
			{
				const bool isOutput = socketOffset < node.m_OutputCount;
				const f32 y = nodeRect.min.y + ui::NODE_HEADER_HEIGHT + ui::NODE_PADDING +
					(static_cast<f32>(rowOffset) + 0.5f) * ui::NODE_ROW_HEIGHT;
				position = { .x = isOutput ? nodeRect.max.x : nodeRect.min.x, .y = y };
				rowOffset += ui::SocketRowCount(graph.m_Sockets[socket], isOutput, state.m_IsSocketLinked[socket] != 0);
			}

			state.m_SocketPositions[socket] = position;
		}
	}

	bool DoesCurveCrossNodeRect(const ui::Bezier& curve, const ui::Rect& nodeRect)
	{
		const ui::Rect curveBounds = ui::BezierBounds(curve);
		const bool doBoundsOverlap = ui::DoRectsOverlap(curveBounds, nodeRect);

		if (!doBoundsOverlap)
		{
			return false;
		}

		const bool doesCurveCross = ui::DoesBezierCrossRect(curve, nodeRect, INSERT_CURVE_SEGMENTS);

		return doesCurveCross;
	}

	// The first input socket in [first, end) that an output socket of `fromSocket` can feed, or INVALID_INDEX.
	u32 FindFeedableInputSocket(const ui::GraphView& graph, u32 fromSocket, u32 first, u32 end)
	{
		for (u32 socket = first; socket < end; ++socket)
		{
			if (ui::CanConnectSockets(graph, fromSocket, socket))
			{
				return socket;
			}
		}

		return ui::INVALID_INDEX;
	}

	// The first output socket in [first, end) that can feed the input socket `toSocket`, or INVALID_INDEX.
	u32 FindFeedingOutputSocket(const ui::GraphView& graph, u32 toSocket, u32 first, u32 end)
	{
		for (u32 socket = first; socket < end; ++socket)
		{
			if (ui::CanConnectSockets(graph, socket, toSocket))
			{
				return socket;
			}
		}

		return ui::INVALID_INDEX;
	}

	// The index of the component of `socket` whose value field holds `world`, or INVALID_INDEX.
	u32 FindHitValueComponent(const ui::CanvasState& state, const ui::GraphView& graph, u32 socket, core::Vec2 world)
	{
		const u32 componentCount = ui::ComponentCountOf(graph.m_Sockets[socket]);

		for (u32 field = 0; field < componentCount; ++field)
		{
			if (ui::ContainsPoint(ui::ValueFieldRect(state, socket, field), world))
			{
				return field;
			}
		}

		return ui::INVALID_INDEX;
	}

	// What a link released on the pin of a collapsed card ends on. The pin stands for all sockets of its side: an input pin
	// takes the input the link was picked up from, else the one a release on the card's body takes.
	u32 CollapsedPinTarget(const ui::CanvasState& state, const ui::GraphView& graph, u32 hitSocket, u32 sourceSocket)
	{
		const u32 node = state.m_SocketOwnerNodes[hitSocket];
		const ui::NodeRow& target = graph.m_Nodes[node];
		const ui::NodeRow& source = graph.m_Nodes[state.m_SocketOwnerNodes[sourceSocket]];
		const bool isFromOutput = sourceSocket - source.m_FirstSocket < source.m_OutputCount;
		const bool isOutputHit = hitSocket - target.m_FirstSocket < target.m_OutputCount;

		if (isOutputHit == isFromOutput)
		{
			return hitSocket; // the pin of the same side: nothing connects there
		}

		if (state.m_DetachedLink < graph.m_Links.size())
		{
			const u32 pickedFrom = graph.m_Links[state.m_DetachedLink].m_ToSocket;

			const std::size_t ownerCount = state.m_SocketOwnerNodes.size();

			if (pickedFrom < ownerCount && state.m_SocketOwnerNodes[pickedFrom] == node)
			{
				return pickedFrom;
			}
		}

		const u32 fitting = ui::BodyDropSocket(state, graph, node, sourceSocket);

		return fitting != ui::INVALID_INDEX ? fitting : hitSocket;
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

	u32 SocketTypeIDOf(const SocketRow& socket)
	{
		return socket.m_TypeId != NO_TYPE_ID ? socket.m_TypeId : static_cast<u32>(socket.m_Type);
	}

	bool AreTypeIdsCompatible(const GraphView& graph, u32 from, u32 to)
	{
		if (from < graph.m_TypeCount && to < graph.m_TypeCount)
		{
			const u64 index = static_cast<u64>(from) * graph.m_TypeCount + to;

			const std::size_t compatibilityCount = graph.m_TypeCompatibility.size();

			return index < compatibilityCount && graph.m_TypeCompatibility[index] != 0;
		}

		return from == to && from != NO_TYPE_ID; // no table entry: only a type with itself
	}

	bool CanConnectSockets(const GraphView& graph, u32 outputSocket, u32 inputSocket)
	{
		const std::size_t socketCount = graph.m_Sockets.size();

		if (outputSocket >= socketCount || inputSocket >= socketCount)
		{
			return false;
		}

		return AreTypeIdsCompatible
		(
			graph,
			SocketTypeIDOf(graph.m_Sockets[outputSocket]),
			SocketTypeIDOf(graph.m_Sockets[inputSocket])
		);
	}

	bool AcceptsDraggedLink(const CanvasState& state, const GraphView& graph, u32 socket)
	{
		const u32 source = state.m_LinkSourceSocket;
		const std::size_t ownerCount = state.m_SocketOwnerNodes.size();

		if (source >= ownerCount || socket >= ownerCount)
		{
			return false;
		}

		const u32 sourceNode = state.m_SocketOwnerNodes[source];
		const u32 node = state.m_SocketOwnerNodes[socket];

		if (sourceNode == node || sourceNode == INVALID_INDEX || node == INVALID_INDEX)
		{
			return false;
		}

		const NodeRow& sourceRow = graph.m_Nodes[sourceNode];
		const NodeRow& row = graph.m_Nodes[node];
		const bool isSourceOutput = source - sourceRow.m_FirstSocket < sourceRow.m_OutputCount;
		const bool isOutput = socket - row.m_FirstSocket < row.m_OutputCount;

		if (isSourceOutput == isOutput)
		{
			return false;
		}

		return isSourceOutput ? CanConnectSockets(graph, source, socket) : CanConnectSockets(graph, socket, source);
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
		if (isOutput || isLinked || !socket.m_HasValue)
		{
			return 1u;
		}

		return ComponentCountOf(socket);
	}

	std::vector<u8> FindLinkedSockets(const GraphView& graph)
	{
		std::vector<u8> isSocketLinked(graph.m_Sockets.size(), 0);
		const std::size_t linkedCount = isSocketLinked.size();

		for (const LinkRow& link : graph.m_Links)
		{
			if (link.m_FromSocket >= linkedCount || link.m_ToSocket >= linkedCount)
			{
				continue;
			}

			isSocketLinked[link.m_FromSocket] = 1;
			isSocketLinked[link.m_ToSocket] = 1;
		}

		return isSocketLinked;
	}

	f32 NodeCardWidth(const NodeRow& node)
	{
		if (node.m_Flags & NODE_REROUTE)
		{
			return REROUTE_SIZE;
		}

		return node.m_Width > 0.0f ? node.m_Width : NODE_WIDTH;
	}

	f32 NodeCardHeight(const GraphView& graph, const NodeRow& node, std::span<const u8> isSocketLinked)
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
		const std::size_t graphSocketCount = graph.m_Sockets.size();
		const std::size_t linkedCount = isSocketLinked.size();

		for (u32 socketOffset = 0; socketOffset < nodeSocketCount; ++socketOffset)
		{
			const u32 socket = node.m_FirstSocket + socketOffset;

			if (socket >= graphSocketCount)
			{
				++rowCount;
				continue;
			}

			const bool isOutput = socketOffset < node.m_OutputCount;
			const bool isLinked = socket < linkedCount && isSocketLinked[socket] != 0;
			rowCount += SocketRowCount(graph.m_Sockets[socket], isOutput, isLinked);
		}

		f32 height = NODE_HEADER_HEIGHT + NODE_PADDING + static_cast<f32>(rowCount) * NODE_ROW_HEIGHT + NODE_PADDING * 0.5f;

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
		const u32 linkCount = static_cast<u32>(graph.m_Links.size());
		const u32 frameCount = static_cast<u32>(graph.m_Frames.size());
		const NodeRow* nodesPtr = graph.m_Nodes.data();
		const CanvasState::LayoutCache& cache = state.m_LayoutCache;

		if (cache.m_IsValid &&
			graph.m_Revision != 0 &&
			cache.m_Revision == graph.m_Revision &&
			state.m_DragType != DragType::MOVE &&
			cache.m_DragType != DragType::MOVE &&
			cache.m_NodesPtr == nodesPtr &&
			cache.m_NodeCount == nodeCount &&
			cache.m_SocketCount == socketCount &&
			cache.m_LinkCount == linkCount &&
			cache.m_FrameCount == frameCount)
		{
			return;
		}

		PROFILE_ZONE("ui.layout");
		state.m_NodeLayouts.resize(nodeCount);
		state.m_SocketPositions.assign(socketCount, {});
		state.m_SocketOwnerNodes.assign(socketCount, INVALID_INDEX);
		state.m_SocketInputLinks.assign(socketCount, INVALID_INDEX);
		state.m_IsSocketLinked.assign(socketCount, 0);
		SizeSelectionTo(state, graph);

		// Owners and links first: a link counts only between sockets of cards, and a link changes the height of the card
		// whose input it feeds.
		AssignSocketOwners(state, graph);
		MarkLinkedSockets(state, graph);

		const bool isMoving = state.m_DragType == DragType::MOVE;
		state.m_LayoutDelta = isMoving ? state.m_DragDelta : Vec2{};
		bool hasBounds = false;
		Rect bounds{};

		for (u32 i = 0; i < nodeCount; ++i)
		{
			const NodeRow& node = graph.m_Nodes[i];
			NodeLayout layout = ComputeNodeLayout(node, NodeCardHeight(graph, node, state.m_IsSocketLinked));

			if (isMoving && state.m_IsNodeSelected[i])
			{
				layout.m_Rect.min = layout.m_Rect.min + state.m_DragDelta;
				layout.m_Rect.max = layout.m_Rect.max + state.m_DragDelta;
			}

			state.m_NodeLayouts[i] = layout;
			bounds = hasBounds ? RectUnion(bounds, layout.m_Rect) : layout.m_Rect;
			hasBounds = true;
			PlaceNodeSockets(state, graph, node, layout.m_Rect);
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
		state.m_LayoutCache =
		{
			.m_IsValid = graph.m_Revision != 0,
			.m_Revision = graph.m_Revision,
			.m_DragType = state.m_DragType,
			.m_NodesPtr = nodesPtr,
			.m_NodeCount = nodeCount,
			.m_SocketCount = socketCount,
			.m_LinkCount = linkCount,
			.m_FrameCount = frameCount,
		};

		EmptyHitGridIfChanged(state, graph);
	}

	bool HasOwnedEnds(const CanvasState& state, const LinkRow& link)
	{
		const std::size_t socketCount = state.m_SocketOwnerNodes.size();

		return link.m_FromSocket < socketCount &&
			link.m_ToSocket < socketCount &&
			state.m_SocketOwnerNodes[link.m_FromSocket] != INVALID_INDEX &&
			state.m_SocketOwnerNodes[link.m_ToSocket] != INVALID_INDEX;
	}

	void BuildHitGrid(CanvasState& state, const GraphView& graph, const Rect& area, f32 pinRadius, f32 linkMargin)
	{
		HitGrid& grid = state.m_HitGrid;

		const bool isSameArea = std::memcmp(&grid.m_Area, &area, sizeof(Rect)) == 0;

		if (grid.m_WasBuilt && isSameArea && grid.m_PinRadius == pinRadius && grid.m_LinkMargin == linkMargin)
		{
			return; // built from these layouts for this area already
		}

		InitializeHitGrid(grid, area, pinRadius, linkMargin);
		grid.m_WasBuilt = true;
		const u32 nodeCount = static_cast<u32>(graph.m_Nodes.size());
		const u32 frameCount = static_cast<u32>(graph.m_Frames.size());
		const std::size_t layoutCount = state.m_NodeLayouts.size();

		// ids carry their index in HIT_ID_INDEX_BITS: a bigger graph keeps the brute-force tests
		if (nodeCount > HIT_ID_INDEX_MASK || frameCount > HIT_ID_INDEX_MASK || layoutCount < nodeCount)
		{
			return;
		}

		const auto nodeRect = [&](u32 i) { return ExpandRect(state.m_NodeLayouts[i].m_Rect, pinRadius); };

		const auto headerRect = [&](u32 f)
		{
			const FrameRow& frame = graph.m_Frames[f];

			return MakeRect(frame.m_Position, { .x = frame.m_Size.x, .y = FRAME_HEADER_HEIGHT });
		};

		HitLayerBuilder builder(grid, grid.m_Cards);

		for (u32 i = 0; i < nodeCount; ++i)
		{
			builder.Count(nodeRect(i));
		}

		for (u32 f = 0; f < frameCount; ++f)
		{
			builder.Count(headerRect(f));
		}

		if (!builder.Seal())
		{
			return;
		}

		// descending, so each cell ends up ascending: nodes first, then frames
		for (u32 f = frameCount; f-- > 0;)
		{
			builder.Place(HIT_ID_FRAME | f, headerRect(f));
		}

		for (u32 i = nodeCount; i-- > 0;)
		{
			builder.Place(HIT_ID_NODE | i, nodeRect(i));
		}

		builder.Finish();
	}

	u32 HitTestNode(const CanvasState& state, const GraphView& graph, core::Vec2 world)
	{
		HitCell cell;

		if (!FindHitCell(state.m_HitGrid, state.m_HitGrid.m_Cards, world, cell))
		{
			return HitTestNodeBruteForce(state, graph, world);
		}

		// the cell holds every node whose expanded rectangle touches it, so the topmost node under `world` is among them
		for (const u32* id = EndOfNodeRun(cell); id != cell.m_Begin;)
		{
			const u32 node = *--id;

			if (ContainsPoint(state.m_NodeLayouts[node].m_Rect, world))
			{
				return node;
			}
		}

		return INVALID_INDEX;
	}

	static u32 HitTestSocketBruteForce(const CanvasState& state, const GraphView& graph, core::Vec2 world, f32 radius)
	{
		u32 bestSocket = INVALID_INDEX;
		f32 bestDistanceSquared = radius * radius;

		for (u32 i = static_cast<u32>(graph.m_Nodes.size()); i-- > 0;)
		{
			TestNodeSockets(state, graph, i, world, radius, bestSocket, bestDistanceSquared);

			if (ContainsPoint(state.m_NodeLayouts[i].m_Rect, world))
			{
				break; // this card covers the pins of the cards below it
			}
		}

		return bestSocket;
	}

	u32 HitTestSocket(const CanvasState& state, const GraphView& graph, core::Vec2 world, f32 radius)
	{
		u32 bestSocket = INVALID_INDEX;
		f32 bestDistanceSquared = radius * radius;
		HitCell cell;
		const bool isRadiusTooLarge = radius > state.m_HitGrid.m_PinRadius;
		bool hasCell = false;

		if (!isRadiusTooLarge)
		{
			hasCell = FindHitCell(state.m_HitGrid, state.m_HitGrid.m_Cards, world, cell);
		}

		if (!hasCell)
		{
			return HitTestSocketBruteForce(state, graph, world, radius);
		}

		for (const u32* id = EndOfNodeRun(cell); id != cell.m_Begin;)
		{
			const u32 node = *--id;
			TestNodeSockets(state, graph, node, world, radius, bestSocket, bestDistanceSquared);

			if (ContainsPoint(state.m_NodeLayouts[node].m_Rect, world))
			{
				break; // this card covers the pins of the cards below it
			}
		}

		return bestSocket;
	}

	u32 LinkTargetSocket(const CanvasState& state, const GraphView& graph, u32 hitSocket, u32 sourceSocket)
	{
		const std::size_t ownerCount = state.m_SocketOwnerNodes.size();

		if (hitSocket >= ownerCount || sourceSocket >= ownerCount)
		{
			return hitSocket;
		}

		const u32 hitNode = state.m_SocketOwnerNodes[hitSocket];
		const u32 sourceNode = state.m_SocketOwnerNodes[sourceSocket];
		const std::size_t nodeCount = graph.m_Nodes.size();

		if (hitNode >= nodeCount || sourceNode >= nodeCount)
		{
			return hitSocket;
		}

		const NodeRow& reroute = graph.m_Nodes[hitNode];

		if ((reroute.m_Flags & NODE_COLLAPSED) != 0)
		{
			return CollapsedPinTarget(state, graph, hitSocket, sourceSocket);
		}

		if ((reroute.m_Flags & NODE_REROUTE) == 0 || reroute.m_OutputCount == 0 || reroute.m_InputCount == 0)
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
		const std::size_t nodeCount = graph.m_Nodes.size();
		const std::size_t ownerCount = state.m_SocketOwnerNodes.size();

		if (node >= nodeCount || sourceSocket >= ownerCount)
		{
			return INVALID_INDEX;
		}

		const u32 sourceNode = state.m_SocketOwnerNodes[sourceSocket];

		if (sourceNode >= nodeCount || sourceNode == node)
		{
			return INVALID_INDEX;
		}

		const NodeRow& source = graph.m_Nodes[sourceNode];
		const bool isFromOutput = sourceSocket - source.m_FirstSocket < source.m_OutputCount;
		const NodeRow& target = graph.m_Nodes[node];
		// Outputs come first in a node's socket rows.
		const u32 first = target.m_FirstSocket + (isFromOutput ? target.m_OutputCount : 0u);
		const u32 end = first + (isFromOutput ? target.m_InputCount : target.m_OutputCount);

		for (u32 socket = first; socket < end && socket < ownerCount; ++socket)
		{
			if (isFromOutput && state.m_SocketInputLinks[socket] != INVALID_INDEX)
			{
				continue;
			}

			const u32 fromSocket = isFromOutput ? sourceSocket : socket;
			const u32 toSocket = isFromOutput ? socket : sourceSocket;
			const bool isFitting = CanConnectSockets(graph, fromSocket, toSocket);

			if (isFitting)
			{
				return socket;
			}
		}

		return INVALID_INDEX;
	}

	LinkInsert FindLinkInsert
	(
		const CanvasState& state,
		const GraphView& graph,
		u32 node,
		const Rect& nodeRect,
		core::Vec2 cursor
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
		const u32 end = std::min(firstInput + row.m_InputCount, static_cast<u32>(state.m_SocketOwnerNodes.size()));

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
			const core::Vec2 fromPosition = state.m_SocketPositions[link.m_FromSocket];
			const core::Vec2 toPosition = state.m_SocketPositions[link.m_ToSocket];

			const f32 highestY = std::max(fromPosition.y, toPosition.y);
			const f32 lowestY = std::min(fromPosition.y, toPosition.y);

			if (highestY < nodeRect.min.y || lowestY > nodeRect.max.y)
			{
				continue;
			}

			const Bezier curve = MakeLinkCurve(fromPosition, toPosition);

			if (!DoesCurveCrossNodeRect(curve, nodeRect))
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

			insert.m_InputSocket = FindFeedableInputSocket(graph, link.m_FromSocket, firstInput, end);
			const u32 outputEnd = std::min(firstInput, end);
			insert.m_OutputSocket = FindFeedingOutputSocket(graph, link.m_ToSocket, row.m_FirstSocket, outputEnd);

			if (insert.m_InputSocket != INVALID_INDEX && insert.m_OutputSocket != INVALID_INDEX)
			{
				best = insert;
				bestDistance = distance;
			}
		}

		return best;
	}

	u32 HitTestFrameHeader(const GraphView& graph, core::Vec2 world)
	{
		for (u32 f = static_cast<u32>(graph.m_Frames.size()); f-- > 0;)
		{
			if (IsOnFrameHeader(graph, f, world))
			{
				return f;
			}
		}

		return INVALID_INDEX;
	}

	u32 HitTestFrameHeader(const CanvasState& state, const GraphView& graph, core::Vec2 world)
	{
		HitCell cell;

		if (!FindHitCell(state.m_HitGrid, state.m_HitGrid.m_Cards, world, cell))
		{
			return HitTestFrameHeader(graph, world);
		}

		// the frame run is the tail of the cell, ascending: topmost first from the end
		for (const u32* id = cell.m_End; id != cell.m_Begin && *(id - 1) >= HIT_ID_FRAME;)
		{
			const u32 frame = *--id & HIT_ID_INDEX_MASK;

			if (IsOnFrameHeader(graph, frame, world))
			{
				return frame;
			}
		}

		return INVALID_INDEX;
	}

	void ClearSelection(CanvasState& state)
	{
		state.m_IsNodeSelected.ClearAll();
		state.m_IsFrameSelected.ClearAll();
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
		const std::size_t socketCount = graph.m_Sockets.size();
		const std::size_t linkCount = graph.m_Links.size();
		const bool isSameView = selection.m_Revision == graph.m_Revision &&
			selection.m_SocketCount == socketCount &&
			selection.m_LinkCount == linkCount;

		if (!isSameView || selection.m_Link >= linkCount)
		{
			return INVALID_INDEX;
		}

		const bool isAnyNodeSelected = state.m_IsNodeSelected.Any();

		if (isAnyNodeSelected)
		{
			return INVALID_INDEX;
		}

		const bool isAnyFrameSelected = state.m_IsFrameSelected.Any();

		if (isAnyFrameSelected)
		{
			return INVALID_INDEX;
		}

		return selection.m_Link;
	}

	void SelectAll(CanvasState& state, const GraphView& graph)
	{
		state.m_IsNodeSelected.Assign(static_cast<u32>(graph.m_Nodes.size()), true);
		state.m_IsFrameSelected.Assign(static_cast<u32>(graph.m_Frames.size()), true);
	}

	u32 SelectedNodeCount(const CanvasState& state)
	{
		return state.m_IsNodeSelected.Count();
	}

	// The edit goes on with the expected change. A drag that has not moved yet starts from the value the change left.
	static void AcceptRevision(ValueFieldEdit& edit, const GraphView& graph)
	{
		const bool isChanged = edit.m_Revision != graph.m_Revision;

		if (isChanged && edit.m_DragPixels == 0.0f)
		{
			edit.m_StartValue = SocketComponent(graph.m_Sockets[edit.m_Socket], edit.m_Component);
		}

		edit.m_Revision = graph.m_Revision;
		edit.m_IsOwnChangePending = false;
	}

	void CancelStaleDrag(CanvasState& state, const GraphView& graph)
	{
		const std::size_t nodeCount = graph.m_Nodes.size();
		const std::size_t socketCount = graph.m_Sockets.size();
		const std::size_t linkCount = graph.m_Links.size();

		if (state.m_PressedNode != INVALID_INDEX && state.m_PressedNode >= nodeCount)
		{
			state.m_PressedNode = INVALID_INDEX;
		}

		if (state.m_DragType == DragType::LINK ||
			state.m_DragType == DragType::MOVE ||
			state.m_DragType == DragType::BOX_SELECT)
		{
			// The counts also protect a view that never sets its revision from an index past its rows.
			const bool isSameShape = state.m_DragSocketCount == socketCount && state.m_DragLinkCount == linkCount;

			const bool isExpectedRevision = state.m_DragRevision == graph.m_Revision || state.m_IsDragChangeExpected;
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
			const bool isSameShape = edit.m_SocketCount == socketCount && edit.m_LinkCount == linkCount;

			// A document applies a reported value as one revision step; any other step is a change from elsewhere.
			const bool isOwnChange = edit.m_IsOwnChangePending && graph.m_Revision == edit.m_Revision + 1;
			const bool isExpectedRevision = edit.m_Revision == graph.m_Revision || isOwnChange;

			if (!isSameShape || !isExpectedRevision || edit.m_Socket >= socketCount)
			{
				EndValueEdit(state);
			}
			else
			{
				AcceptRevision(edit, graph);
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
		state.m_PressedFrame = INVALID_INDEX;
		state.m_PressedLink = INVALID_INDEX;
		state.m_LinkSourceSocket = INVALID_INDEX;
		state.m_DetachedLink = INVALID_INDEX;
		state.m_BreakSocket = INVALID_INDEX;
	}

	void BeginValueEdit(CanvasState& state, const GraphView& graph, u32 socket, ValueEditType type, u32 component)
	{
		ValueFieldEdit& edit = state.m_ValueEdit;
		edit = {};
		edit.m_Type = type;
		edit.m_Socket = socket;
		edit.m_Component = component;
		edit.m_Revision = graph.m_Revision;
		edit.m_SocketCount = static_cast<u32>(graph.m_Sockets.size());
		edit.m_LinkCount = static_cast<u32>(graph.m_Links.size());
		edit.m_IsOwnChangePending = true; // the press may apply a number typed in a field that it leaves
		edit.m_IsPopupOpenRequested = type == ValueEditType::TEXT_INPUT || type == ValueEditType::COLOR_PICKER;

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
		const std::size_t socketCount = graph.m_Sockets.size();
		const std::size_t ownerCount = state.m_SocketOwnerNodes.size();

		if (socket >= socketCount || socket >= ownerCount)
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

		return row.m_HasValue &&
			row.m_Type != SocketType::SHADER &&
			row.m_Type != SocketType::TEXTURE &&
			row.m_Type != SocketType::STRING &&
			row.m_Type != SocketType::UNKNOWN;
	}

	Rect ValueFieldRect(const CanvasState& state, u32 socket, u32 component)
	{
		const Rect& card = state.m_NodeLayouts[state.m_SocketOwnerNodes[socket]].m_Rect;
		const f32 width = card.max.x - card.min.x;
		const f32 centerY = state.m_SocketPositions[socket].y + static_cast<f32>(component) * NODE_ROW_HEIGHT;
		const f32 halfHeight = NODE_ROW_HEIGHT * VALUE_FIELD_HALF_HEIGHT_FRACTION;

		return
		{
			.min =
			{
				.x = card.min.x + width * VALUE_FIELD_LEFT_FRACTION,
				.y = centerY - halfHeight,
			},
			.max = { .x = card.max.x - VALUE_FIELD_RIGHT_MARGIN, .y = centerY + halfHeight },
		};
	}

	bool IsValueFieldEditable(SocketType type)
	{
		return type == SocketType::FLOAT ||
			type == SocketType::INT ||
			type == SocketType::BOOL ||
			type == SocketType::COLOR ||
			type == SocketType::VECTOR;
	}

	u32 HitTestValueField(const CanvasState& state, const GraphView& graph, core::Vec2 world, u32* component)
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

			const u32 field = FindHitValueComponent(state, graph, socket, world);

			if (field == INVALID_INDEX)
			{
				continue;
			}

			if (component != nullptr)
			{
				*component = field;
			}

			return socket;
		}

		return INVALID_INDEX;
	}

	void FormatGraphCounts(char* text, size_t size, const CanvasStats& stats)
	{
		std::snprintf
		(
			text,
			size,
			"%u %s   %u %s",
			stats.m_NodeCount,
			stats.m_NodeCount == 1 ? "node" : "nodes",
			stats.m_LinkCount,
			stats.m_LinkCount == 1 ? "link" : "links"
		);
	}

	void FitView(CanvasState& state, const GraphView& graph, bool selectionOnly)
	{
		ComputeLayout(state, graph);
		bool hasBox = false;
		Rect fitBounds{};

		if (selectionOnly)
		{
			state.m_IsNodeSelected.ForEachSetBit
			(
				[&](u32 i)
				{
					fitBounds = hasBox
						? RectUnion(fitBounds, state.m_NodeLayouts[i].m_Rect)
						: state.m_NodeLayouts[i].m_Rect;
					hasBox = true;
				}
			);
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
			state.m_View = FitViewToRect(fitBounds, state.m_ScreenSize, FIT_MARGIN * pixelScale, 1.0f, pixelScale);
		}
	}
} // namespace ui
