// Source/UI/CanvasGPUBuild.cpp

#include "UI/CanvasGPUBuild.h"

#include <algorithm>
#include <cmath>

#include "Core/Assert.h"
#include "UI/Theme.h"

namespace ui
{
	namespace canvas_gpu_build
	{
		constexpr u32 SOCKET_GLOW_ALPHA = 220;
		constexpr u32 DIMMED_FILL_ALPHA = 70;
		constexpr u32 DIMMED_RING_ALPHA = 90;
		constexpr u32 FULL_ALPHA = 255;
		constexpr u32 BYPASSED_HEADER_ALPHA = 110;
		constexpr f32 HEADER_BRIGHTNESS = 0.9f;
		constexpr f32 HIGHLIGHT_WHITE_MIX = 0.35f;
		constexpr f32 DIAMOND_DIAGONAL_SCALE = 1.3f;
		constexpr f32 SQUARE_HALF_SCALE = 0.95f;
		constexpr f32 REROUTE_HOVER_RING_ALPHA = 200.0f;
		constexpr u32 GRID_DOUBLINGS_MAX = 64;

		struct PinHighlight
		{
			bool m_IsGlowing = false;
			bool m_IsDimmed = false;
		};

		// While a link is dragged, whether this socket accepts it (glows) or not (dims).
		PinHighlight ClassifyPin(
			const CanvasState& state,
			const GraphView& graph,
			const CanvasGPUBuildInput& input,
			u32 socketIndex,
			bool isOutput
		)
		{
			PinHighlight highlight;

			if (input.m_DraggedLinkType == INVALID_INDEX || state.m_LinkSourceSocket == socketIndex)
			{
				return highlight;
			}

			const u32 socketTypeId = SocketTypeIDOf(graph.m_Sockets[socketIndex]);
			const bool isOppositeSide = input.m_IsLinkFromOutput != isOutput;
			const bool isAccepted = input.m_IsLinkFromOutput
				? AreTypeIdsCompatible(graph, input.m_DraggedLinkType, socketTypeId)
				: AreTypeIdsCompatible(graph, socketTypeId, input.m_DraggedLinkType);

			const bool isCompatible = isOppositeSide && isAccepted;
			highlight.m_IsDimmed = !isCompatible;
			highlight.m_IsGlowing = isCompatible;

			return highlight;
		}

		u32 PinShapeFlags(SocketShape shape)
		{
			switch (shape)
			{
				case SocketShape::DIAMOND: return PIN_GPU_SHAPE_DIAMOND;
				case SocketShape::DIAMOND_DOT: return PIN_GPU_SHAPE_DIAMOND_DOT;
				case SocketShape::SQUARE: return PIN_GPU_SHAPE_SQUARE;
				case SocketShape::CIRCLE:
				default: return PIN_GPU_SHAPE_CIRCLE;
			}
		}

		// The pin of one socket: shape extents in graph units (the ring is CANVAS_SOCKET_RING_WIDTH wider than the fill).
		PinGPU MakePin(
			const CanvasState& state,
			const GraphView& graph,
			const CanvasGPUBuildInput& input,
			u32 socketIndex,
			u32 nodeIndex,
			bool isOutput
		)
		{
			const SocketRow& socket = graph.m_Sockets[socketIndex];
			const PinHighlight highlight = ClassifyPin(state, graph, input, socketIndex, isOutput);
			const f32 radius = state.m_HoveredSocket == socketIndex ? SOCKET_RADIUS * CANVAS_SOCKET_HOVER_SCALE : SOCKET_RADIUS;
			const SocketShape shape = socket.m_Shape;
			f32 inner = radius;

			if (shape == SocketShape::DIAMOND || shape == SocketShape::DIAMOND_DOT)
			{
				inner = radius * DIAMOND_DIAGONAL_SCALE;
			}
			else if (shape == SocketShape::SQUARE)
			{
				inner = radius * SQUARE_HALF_SCALE;
			}

			const Vec2 position = state.m_SocketPositions[socketIndex];
			const u32 fill = SocketColor(socket.m_Type);
			const u32 ringBase = ThemeColor(ColorRole::CANVAS_BACKGROUND);
			PinGPU pin;
			pin.m_CenterX = position.x;
			pin.m_CenterY = position.y;
			pin.m_InnerRadius = inner;
			pin.m_OuterRadius = inner + CANVAS_SOCKET_RING_WIDTH;
			pin.m_FillColor = highlight.m_IsDimmed ? WithAlpha(fill, DIMMED_FILL_ALPHA) : fill;
			pin.m_RingColor = WithAlpha(ringBase, highlight.m_IsDimmed ? DIMMED_RING_ALPHA : FULL_ALPHA);
			pin.m_GlowColor = WithAlpha(ThemeColor(ColorRole::ACCENT_HOVERED), SOCKET_GLOW_ALPHA);
			pin.m_Flags = PinShapeFlags(shape) | (highlight.m_IsGlowing ? PIN_GPU_GLOW : 0u);
			pin.m_NodeIndex = nodeIndex;

			return pin;
		}

		bool HasPins(const NodeRow& node)
		{
			return (node.m_Flags & (NODE_REROUTE | NODE_COLLAPSED)) == 0;
		}

		// Sockets of `node` the view really has (a card may claim more than it holds).
		u32 PinCountOf(const GraphView& graph, const NodeRow& node)
		{
			const u32 claimed = static_cast<u32>(node.m_OutputCount) + node.m_InputCount;
			const u32 available = static_cast<u32>(graph.m_Sockets.size());

			return node.m_FirstSocket >= available ? 0u : std::min(claimed, available - node.m_FirstSocket);
		}

		u32 TotalPinCount(const GraphView& graph)
		{
			u32 total = 0;

			for (const NodeRow& node : graph.m_Nodes)
			{
				total += HasPins(node) ? PinCountOf(graph, node) : 0u;
			}

			return total;
		}

		NodeGPU MakeReroute(const CanvasState& state, const GraphView& graph, u32 index)
		{
			const NodeRow& node = graph.m_Nodes[index];
			const std::size_t socketCount = graph.m_Sockets.size();
			const bool hasOutput = node.m_OutputCount > 0 && node.m_FirstSocket < socketCount;
			const SocketType type = hasOutput ? graph.m_Sockets[node.m_FirstSocket].m_Type : SocketType::FLOAT;
			const bool isSelected = state.m_IsNodeSelected[index];
			const Rect& rect = state.m_NodeLayouts[index].m_Rect;
			NodeGPU gpu;
			gpu.m_X = rect.min.x;
			gpu.m_Y = rect.min.y;
			gpu.m_Width = rect.max.x - rect.min.x;
			gpu.m_Height = rect.max.y - rect.min.y;
			gpu.m_Radius = REROUTE_SIZE * 0.5f;
			gpu.m_BodyColor = ThemeColor(isSelected ? ColorRole::SELECTION : ColorRole::CANVAS_BACKGROUND);
			gpu.m_HeaderColor = SocketColor(type);
			gpu.m_BorderColor = WithAlpha(ThemeColor(ColorRole::ACCENT_HOVERED), static_cast<u32>(REROUTE_HOVER_RING_ALPHA));
			gpu.m_Flags = NODE_GPU_REROUTE | (state.m_HoveredNode == index ? NODE_GPU_HOVERED : 0u);

			return gpu;
		}

		NodeGPU MakeCard(const CanvasState& state, const GraphView& graph, u32 index)
		{
			const NodeRow& node = graph.m_Nodes[index];
			const bool isSelected = state.m_IsNodeSelected[index];
			const bool isBypassed = (node.m_Flags & NODE_BYPASSED) != 0;
			const NodeOutline outline = PickNodeOutline(node, isSelected, state.m_HoveredNode == index);
			const Rect& rect = state.m_NodeLayouts[index].m_Rect;
			const u32 category = NodeCategoryColor(node.m_Category);
			NodeGPU gpu;
			gpu.m_X = rect.min.x;
			gpu.m_Y = rect.min.y;
			gpu.m_Width = rect.max.x - rect.min.x;
			gpu.m_Height = rect.max.y - rect.min.y;
			gpu.m_Radius = NODE_ROUNDING;
			gpu.m_HeaderHeight = NODE_HEADER_HEIGHT;
			gpu.m_BorderWidth = outline.m_Width;
			gpu.m_ShadowColor = ThemeColor(ColorRole::NODE_SHADOW);
			gpu.m_BodyColor = ThemeColor(isBypassed ? ColorRole::NODE_BODY_DISABLED : ColorRole::NODE_BODY);
			gpu.m_HeaderColor =
				WithAlpha(ScaleBrightness(category, HEADER_BRIGHTNESS), isBypassed ? BYPASSED_HEADER_ALPHA : FULL_ALPHA);

			gpu.m_BorderColor = outline.m_Color;
			gpu.m_GlowColor = ThemeColor(ColorRole::ACCENT);
			gpu.m_Flags = (isSelected ? NODE_GPU_SELECTED : 0u) | (isBypassed ? NODE_GPU_BYPASSED : 0u) |
				((node.m_Flags & NODE_COLLAPSED) != 0 ? NODE_GPU_COLLAPSED : 0u);

			return gpu;
		}

		// Cards and reroutes, and the pins of the cards, in node order.
		void BuildNodesAndPins(CanvasState& state, const GraphView& graph, const CanvasGPUBuildInput& input)
		{
			CanvasGPUScene& scene = state.m_GpuScene;
			ResizeTable(scene.m_Nodes, static_cast<u32>(graph.m_Nodes.size()));
			ResizeTable(scene.m_Pins, TotalPinCount(graph));
			u32 pinCursor = 0;

			for (u32 index = 0; index < graph.m_Nodes.size(); ++index)
			{
				const NodeRow& node = graph.m_Nodes[index];
				const bool isReroute = (node.m_Flags & NODE_REROUTE) != 0;
				NodeGPU gpu = isReroute ? MakeReroute(state, graph, index) : MakeCard(state, graph, index);
				const u32 pinCount = HasPins(node) ? PinCountOf(graph, node) : 0u;
				gpu.m_ZOrder = index;
				gpu.m_FirstPin = pinCursor;
				gpu.m_PinCount = pinCount;
				StoreRecord(scene.m_Nodes, index, gpu);

				for (u32 offset = 0; offset < pinCount; ++offset)
				{
					const bool isOutput = offset < node.m_OutputCount;
					const PinGPU pin = MakePin(state, graph, input, node.m_FirstSocket + offset, index, isOutput);
					StoreRecord(scene.m_Pins, pinCursor + offset, pin);
				}

				pinCursor += pinCount;
			}
		}

		WireGPU MakeWire(const CanvasState& state, const GraphView& graph, u32 linkIndex, u32 selectedLink)
		{
			const LinkRow& link = graph.m_Links[linkIndex];
			WireGPU wire;

			if (!HasOwnedEnds(state, link))
			{
				wire.m_Flags = WIRE_GPU_HIDDEN;

				return wire;
			}

			const SocketType fromType = graph.m_Sockets[link.m_FromSocket].m_Type;
			const SocketType toType = graph.m_Sockets[link.m_ToSocket].m_Type;
			const bool isOutlined = selectedLink == linkIndex || state.m_InsertTarget.m_Link == linkIndex;
			const bool isHot = isOutlined || state.m_HoveredLink == linkIndex;
			const u32 fromNode = state.m_SocketOwnerNodes[link.m_FromSocket];
			const u32 toNode = state.m_SocketOwnerNodes[link.m_ToSocket];
			const bool isHighlighted = state.m_IsNodeSelected[fromNode] || state.m_IsNodeSelected[toNode];
			const u32 alpha = isHot || isHighlighted ? FULL_ALPHA : CANVAS_LINK_ALPHA;
			const u32 fromBase = SocketColor(fromType);
			const u32 fromColor = WithAlpha(isHot ? MixColors(fromBase, PACKED_WHITE, HIGHLIGHT_WHITE_MIX) : fromBase, alpha);
			const u32 toColor = fromType != toType ? WithAlpha(SocketColor(toType), alpha) : fromColor;
			const Vec2 from = state.m_SocketPositions[link.m_FromSocket];
			const Vec2 to = state.m_SocketPositions[link.m_ToSocket];
			const f32 handle = std::clamp(std::fabs(to.x - from.x) * 0.5f, MIN_LINK_HANDLE_LENGTH, MAX_LINK_HANDLE_LENGTH);
			wire.m_P0X = from.x;
			wire.m_P0Y = from.y;
			wire.m_P1X = from.x + handle;
			wire.m_P1Y = from.y;
			wire.m_P2X = to.x - handle;
			wire.m_P2Y = to.y;
			wire.m_P3X = to.x;
			wire.m_P3Y = to.y;
			wire.m_Width = CANVAS_LINK_WIDTH;
			wire.m_WidthScale = LinkWidthScale(isHot, isHighlighted);
			wire.m_OutlineExtra = CANVAS_SELECTED_LINK_OUTLINE_WIDTH;
			wire.m_FromColor = fromColor;
			wire.m_ToColor = toColor;
			wire.m_Flags = (isOutlined ? WIRE_GPU_OUTLINED : 0u) |
				((isHighlighted || isHot) && !isOutlined ? WIRE_GPU_HALO : 0u) |
				(fromColor != toColor ? WIRE_GPU_TWO_COLOR : 0u);

			return wire;
		}

		void BuildWires(CanvasState& state, const GraphView& graph)
		{
			CanvasGPUScene& scene = state.m_GpuScene;
			ResizeTable(scene.m_Wires, static_cast<u32>(graph.m_Links.size()));
			const u32 selectedLink = SelectedLink(state, graph);

			for (u32 index = 0; index < graph.m_Links.size(); ++index)
			{
				WireGPU wire = MakeWire(state, graph, index, selectedLink);
				wire.m_ZOrder = index;
				StoreRecord(scene.m_Wires, index, wire);
			}
		}

		void BuildView(CanvasState& state, const CanvasGPUBuildInput& input)
		{
			CanvasGPUView& view = state.m_GpuScene.m_View;
			const f32 scale = PixelsPerWorldUnit(state.m_View);
			const f32 pixelScale = state.m_View.m_PixelScale;
			view.m_Scale = scale;
			view.m_TranslateX = input.m_Origin.x - state.m_View.m_Pan.x * scale;
			view.m_TranslateY = input.m_Origin.y - state.m_View.m_Pan.y * scale;
			view.m_PixelScale = pixelScale;
			view.m_CanvasMinX = input.m_Origin.x;
			view.m_CanvasMinY = input.m_Origin.y;
			view.m_CanvasMaxX = input.m_Origin.x + input.m_ScreenSize.x;
			view.m_CanvasMaxY = input.m_Origin.y + input.m_ScreenSize.y;
			f32 spacing = GRID_SPACING;
			u32 majorEvery = CANVAS_GRID_MAJOR_INTERVAL;

			for (u32 doubling = 0;
				 doubling < GRID_DOUBLINGS_MAX && spacing * scale < CANVAS_GRID_MIN_SCREEN_SPACING * pixelScale;
				 ++doubling)
			{
				spacing *= 2.0f;
				majorEvery = std::max(majorEvery / 2, 1u);
			}

			view.m_GridSpacing = spacing;
			view.m_GridMajorEvery = majorEvery;
			view.m_MinorDotColor = ThemeColor(ColorRole::CANVAS_DOT);
			view.m_MajorDotColor = ThemeColor(ColorRole::CANVAS_DOT_MAJOR);
			view.m_SelectionColor = ThemeColor(ColorRole::SELECTION);
			view.m_IsLowZoom = input.m_IsLowZoom ? 1u : 0u;
			const bool hasVisibleDots = (view.m_MinorDotColor >> 24) != 0 || (view.m_MajorDotColor >> 24) != 0;
			view.m_ShowsGrid = input.m_ShowsGrid && hasVisibleDots && std::isfinite(spacing * scale) ? 1u : 0u;
		}
	} // namespace canvas_gpu_build

	NodeOutline PickNodeOutline(const NodeRow& node, bool isSelected, bool isHovered)
	{
		constexpr f32 EMPHASIS_WIDTH = 2.0f;
		NodeOutline outline;
		outline.m_Color = ThemeColor(ColorRole::NODE_BORDER);
		outline.m_Width = 1.0f;

		if (isSelected)
		{
			outline = { ThemeColor(ColorRole::SELECTION), EMPHASIS_WIDTH };
		}
		else if (node.m_Flags & NODE_ERROR)
		{
			outline = { ThemeColor(ColorRole::STATUS_ERROR), EMPHASIS_WIDTH };
		}
		else if (node.m_Flags & NODE_ACTIVE)
		{
			outline = { ThemeColor(ColorRole::ACTIVE_NODE), EMPHASIS_WIDTH };
		}
		else if (node.m_Flags & NODE_SEARCH_MATCH)
		{
			outline = { ThemeColor(ColorRole::ACCENT), EMPHASIS_WIDTH };
		}
		else if (isHovered)
		{
			outline.m_Color = ThemeColor(ColorRole::ACCENT_HOVERED);
		}

		return outline;
	}

	f32 LinkWidthScale(bool isHot, bool isHighlighted)
	{
		constexpr f32 HOT_WIDTH_SCALE = 1.6f;
		constexpr f32 HIGHLIGHTED_WIDTH_SCALE = 1.3f;

		if (isHot)
		{
			return HOT_WIDTH_SCALE;
		}

		return isHighlighted ? HIGHLIGHTED_WIDTH_SCALE : 1.0f;
	}

	void BuildCanvasGPUScene(CanvasState& state, const GraphView& graph, const CanvasGPUBuildInput& input)
	{
		CORE_ASSERT(state.m_NodeLayouts.size() == graph.m_Nodes.size());
		canvas_gpu_build::BuildNodesAndPins(state, graph, input);
		canvas_gpu_build::BuildWires(state, graph);
		canvas_gpu_build::BuildView(state, input);
		state.m_GpuScene.m_Commands.clear();
	}
} // namespace ui
