// Source/Render/Shaders/CanvasSSBO.hlsl
// GPU-driven node canvas (native Vulkan editor): procedural dotted grid, analytic SDF cards (shadow, glow, body, header, border),
// reroute discs, socket pins and bounded-Bezier wires.
//
// Data:
//   - Records are the std430 tables of Source/UI/CanvasGPU.h (NodeGPU 64 B, WireGPU 64 B, PinGPU 48 B).
//   - They are read as float4 rows from three storage buffers.
//   - The camera (graph to framebuffer pixels) is a push constant, so panning and zooming upload nothing else.
//   - One instanced triangle strip per table run, no vertex buffers.
//
// Colour and units:
//   - Colours are Dear ImGui bytes (red is the low byte), straight alpha in the tables.
//   - The output is premultiplied alpha and the pipeline blends with one / one minus source alpha.
//   - All distances are framebuffer pixels (g_P.pixelUnit scales "pixels").
//
// shader: VSCanvasGrid vs vulkan1.3
// shader: PSCanvasGrid ps vulkan1.3
// shader: VSCanvasNode vs vulkan1.3
// shader: PSCanvasNode ps vulkan1.3
// shader: VSCanvasPin vs vulkan1.3
// shader: PSCanvasPin ps vulkan1.3
// shader: VSCanvasWire vs vulkan1.3
// shader: PSCanvasWire ps vulkan1.3

#include "PreRotation.hlsli"

struct CanvasParams
{
	float scale; // framebuffer pixels per graph unit
	float translateX;
	float translateY;
	float pixelUnit; // framebuffer pixels per logical pixel
	float4 canvas; // min xy, max xy in framebuffer pixels
	float framebufferWidth;
	float framebufferHeight;
	float uiScale;
	uint flags; // bit 0 low zoom, bit 1 grid shown
	float gridSpacing;
	uint gridMajorEvery;
	uint minorDotColor;
	uint majorDotColor;
	uint selectionColor;
	uint firstInstance;
	uint surfaceQuarterTurns; // editor::SurfaceRotation of the swapchain (PreRotation.hlsli)
	uint reserved1;
};

[[vk::push_constant]] CanvasParams g_P;
[[vk::binding(0, 0)]] StructuredBuffer<float4> g_Nodes;
[[vk::binding(1, 0)]] StructuredBuffer<float4> g_Wires;
[[vk::binding(2, 0)]] StructuredBuffer<float4> g_Pins;

static const uint FLAG_LOW_ZOOM = 1u;

static const uint NODE_SELECTED = 1u << 0;
static const uint NODE_COLLAPSED = 1u << 1;
static const uint NODE_BYPASSED = 1u << 2;
static const uint NODE_REROUTE = 1u << 3;
static const uint NODE_HOVERED = 1u << 4;
static const uint NODE_HIDDEN = 1u << 5;

static const uint WIRE_OUTLINED = 1u << 0;
static const uint WIRE_HALO = 1u << 1;
static const uint WIRE_TWO_COLOR = 1u << 2;
static const uint WIRE_HIDDEN = 1u << 3;

static const uint PIN_SHAPE_MASK = 0xfu;
static const uint PIN_DIAMOND = 1u;
static const uint PIN_DIAMOND_DOT = 2u;
static const uint PIN_SQUARE = 3u;
static const uint PIN_GLOW = 1u << 4;
static const uint PIN_HIDDEN = 1u << 5;

static const float CARD_REACH = 12.0; // graph units a card's shadow and glow reach (CARD_DRAW_REACH)
static const float SOCKET_GLOW_RADIUS = 9.5; // SOCKET_RADIUS + 4
static const float LINK_LOW_ZOOM_WIDTH = 1.8;
static const float LINK_HALO_EXTRA = 3.0;
static const float CULLED = 2.0; // a clip coordinate outside every view: the quad is dropped

struct VertexOutput
{
	float4 clip : SV_Position;
	nointerpolation uint id : TEXCOORD0;
};

// framebufferWidth and framebufferHeight are the upright size; on a turned display the clip position is turned into the swapchain
// image (PreRotation.hlsli)
float4 ToClip(float2 pixel)
{
	const float2 upright = float2(pixel.x / g_P.framebufferWidth * 2.0 - 1.0, pixel.y / g_P.framebufferHeight * 2.0 - 1.0);

	return float4(SwapchainClipOfDisplayClip(upright, g_P.surfaceQuarterTurns), 0.0, 1.0);
}

// The upright framebuffer pixel under SV_Position (which is in swapchain pixels).
float2 UprightPixel(float4 position)
{
	const float2 display = float2(g_P.framebufferWidth, g_P.framebufferHeight);

	return DisplayPointOfSwapchainPoint(position.xy, display, g_P.surfaceQuarterTurns);
}

VertexOutput Culled()
{
	VertexOutput output;
	output.clip = float4(CULLED, CULLED, CULLED, 1.0);
	output.id = 0;

	return output;
}

// Corner of a triangle strip quad: 0 min,min  1 max,min  2 min,max  3 max,max.
float2 Corner(uint vertex)
{
	return float2((float)(vertex & 1u), (float)(vertex >> 1));
}

bool IsOutsideCanvas(float2 low, float2 high)
{
	return high.x < g_P.canvas.x || high.y < g_P.canvas.y || low.x > g_P.canvas.z || low.y > g_P.canvas.w;
}

float2 ToPixel(float2 graph)
{
	return graph * g_P.scale + float2(g_P.translateX, g_P.translateY);
}

float4 Unpack(uint color)
{
	return float4((float)(color & 255u), (float)((color >> 8) & 255u), (float)((color >> 16) & 255u), (float)(color >> 24)) /
		255.0;
}

// Straight-alpha `color` with coverage `coverage` over the premultiplied accumulator.
void Over(inout float4 accumulated, float4 color, float coverage)
{
	const float alpha = color.a * saturate(coverage);
	accumulated.rgb = color.rgb * alpha + accumulated.rgb * (1.0 - alpha);
	accumulated.a = alpha + accumulated.a * (1.0 - alpha);
}

float Coverage(float distance)
{
	return saturate(0.5 - distance);
}

// Signed distance to a rounded box with a radius per corner (x top-left, y top-right, z bottom-right, w bottom-left).
float RoundBox(float2 p, float2 halfSize, float4 radii)
{
	float2 pick = p.x > 0.0 ? radii.yz : radii.xw;
	const float radius = p.y > 0.0 ? pick.y : pick.x;
	const float2 q = abs(p) - halfSize + radius;

	return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - radius;
}

float RoundBox(float2 p, float2 halfSize, float radius)
{
	return RoundBox(p, halfSize, float4(radius, radius, radius, radius));
}

// ---- grid -------------------------------------------------------------------------------------------------------------------

VertexOutput VSCanvasGrid(uint vertex : SV_VertexID)
{
	if ((g_P.flags & 2u) == 0u)
	{
		return Culled();
	}

	VertexOutput output;
	const float2 corner = Corner(vertex);
	output.clip = ToClip(lerp(g_P.canvas.xy, g_P.canvas.zw, corner));
	output.id = 0;

	return output;
}

float Span(float pixel, float center, float halfSize)
{
	return saturate(min(pixel + 0.5, center + halfSize) - max(pixel - 0.5, center - halfSize));
}

float4 PSCanvasGrid(VertexOutput input)
	: SV_Target
{
	const float2 pixel = UprightPixel(input.clip);
	const float step = g_P.scale * g_P.gridSpacing;
	const float2 origin = float2(g_P.translateX, g_P.translateY);
	const float2 index = round((pixel - origin) / step);
	// dots lie on pixel centres
	const float2 center = floor(index * step + origin) + 0.5;
	const int majorEvery = (int)g_P.gridMajorEvery;
	const bool isMajor = ((int)index.x % majorEvery) == 0 && ((int)index.y % majorEvery) == 0;
	const float halfSize = (isMajor ? 1.3 : 0.9) * g_P.pixelUnit;
	const float coverage = Span(pixel.x, center.x, halfSize) * Span(pixel.y, center.y, halfSize);
	float4 color = Unpack(isMajor ? g_P.majorDotColor : g_P.minorDotColor);
	float4 result = float4(0.0, 0.0, 0.0, 0.0);
	Over(result, color, coverage);

	return result;
}

// ---- cards and reroutes -----------------------------------------------------------------------------------------------------

struct NodeRecord
{
	float4 rect;
	float4 shape; // radius, header height, border width, shadow colour (bits)
	uint4 colors;
	uint4 meta;
};

NodeRecord LoadNode(uint index)
{
	NodeRecord node;
	node.rect = g_Nodes[index * 4u];
	node.shape = g_Nodes[index * 4u + 1u];
	node.colors = asuint(g_Nodes[index * 4u + 2u]);
	node.meta = asuint(g_Nodes[index * 4u + 3u]);

	return node;
}

VertexOutput VSCanvasNode(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	const uint index = g_P.firstInstance + instance;
	const NodeRecord node = LoadNode(index);

	if ((node.meta.x & NODE_HIDDEN) != 0u)
	{
		return Culled();
	}

	const bool isLow = (g_P.flags & FLAG_LOW_ZOOM) != 0u;
	const float reach = (isLow ? 6.0 : CARD_REACH) * g_P.scale + 4.0 * g_P.pixelUnit;
	const float2 low = ToPixel(node.rect.xy) - reach;
	const float2 high = ToPixel(node.rect.xy + node.rect.zw) + reach;

	if (IsOutsideCanvas(low, high))
	{
		return Culled();
	}

	VertexOutput output;
	output.clip = ToClip(lerp(low, high, Corner(vertex)));
	output.id = index;

	return output;
}

float4 ShadeReroute(NodeRecord node, float2 pixel)
{
	const float2 center = ToPixel(node.rect.xy + node.rect.zw * 0.5);
	const float radius = node.shape.x * g_P.scale;
	const float distance = length(pixel - center);
	float4 result = float4(0.0, 0.0, 0.0, 0.0);
	Over(result, Unpack(node.colors.x), Coverage(distance - (radius + 2.0 * g_P.scale)));
	Over(result, Unpack(node.colors.y), Coverage(distance - radius));

	if ((node.meta.x & NODE_HOVERED) != 0u)
	{
		const float ring = abs(distance - (radius + 4.0 * g_P.scale)) - 0.75 * g_P.pixelUnit;
		Over(result, Unpack(node.colors.z), Coverage(ring));
	}

	return result;
}

// An outline of `thickness` pixels around a rounded box (centred on the box edge).
float Ring(float distance, float thickness)
{
	return Coverage(abs(distance) - thickness * 0.5);
}

void ShadeShadow(NodeRecord node, float2 pixel, float2 low, float2 high, float radius, inout float4 result)
{
	const float unit = g_P.scale;
	// the soft outer shadow, then the offset contact shadow
	const float2 outerLow = low - float2(3.0, 1.0) * unit;
	const float2 outerHigh = high + float2(3.0, 8.0) * unit;
	const float2 outerHalf = (outerHigh - outerLow) * 0.5;
	Over
	(
		result,
		float4(0.0, 0.0, 0.0, 26.0 / 255.0),
		Coverage(RoundBox(pixel - (outerLow + outerHigh) * 0.5, outerHalf, radius + 4.0 * unit))
	);

	const float2 contactLow = low + float2(1.0, 3.0) * unit;
	const float2 contactHigh = high + float2(1.0, 5.0) * unit;
	const float contact = RoundBox(pixel - (contactLow + contactHigh) * 0.5, (contactHigh - contactLow) * 0.5, radius);
	Over(result, Unpack(asuint(node.shape.w)), Coverage(contact));
}

void ShadeGlow(NodeRecord node, float2 pixel, float2 center, float2 halfSize, float radius, inout float4 result)
{
	const float unit = g_P.scale;
	float4 glow = Unpack(node.colors.w);
	const float thickness = 2.0 * g_P.pixelUnit;
	const float near = RoundBox(pixel - center, halfSize + 3.0 * unit, radius + 3.0 * unit);
	const float far = RoundBox(pixel - center, halfSize + 6.0 * unit, radius + 6.0 * unit);
	float4 nearColor = glow;
	nearColor.a *= 70.0 / 255.0;
	float4 farColor = glow;
	farColor.a *= 30.0 / 255.0;
	Over(result, nearColor, Ring(near, thickness));
	Over(result, farColor, Ring(far, thickness));
}

float Box(float2 pixel, float2 low, float2 high)
{
	const float2 inside = saturate(min(pixel + 0.5, high) - max(pixel - 0.5, low));

	return inside.x * inside.y;
}

void ShadeHeader(NodeRecord node, float2 pixel, float2 low, float2 high, float radius, float headerHeight, inout float4 result)
{
	const bool isCollapsed = (node.meta.x & NODE_COLLAPSED) != 0u;
	const bool isLow = (g_P.flags & FLAG_LOW_ZOOM) != 0u;
	const float headerBottom = isCollapsed ? high.y : min(low.y + headerHeight, high.y);
	const float2 headerLow = low;
	const float2 headerHigh = float2(high.x, isLow ? headerBottom : low.y + headerHeight);
	const float cornerBottom = isCollapsed ? radius : 0.0;
	const float4 radii = float4(radius, radius, cornerBottom, cornerBottom);
	const float distance = RoundBox(pixel - (headerLow + headerHigh) * 0.5, (headerHigh - headerLow) * 0.5, radii);
	Over(result, Unpack(node.colors.y), Coverage(distance));

	if (isLow || (node.meta.x & NODE_BYPASSED) != 0u)
	{
		return;
	}

	// soft depth on the lower half of the header, a top highlight, and the line under the header
	const float depthTop = low.y + headerHeight * 0.45;
	const float depthBottom = low.y + headerHeight - (isCollapsed ? radius : 0.0);
	const float ramp = saturate((pixel.y - depthTop) / max(depthBottom - depthTop, 1.0));
	Over(result, float4(0.0, 0.0, 0.0, 46.0 / 255.0), Box(pixel, float2(low.x, depthTop), float2(high.x, depthBottom)) * ramp);
	Over
	(
		result,
		float4(1.0, 1.0, 1.0, 38.0 / 255.0),
		Box(pixel, float2(low.x + radius, low.y), float2(high.x - radius, low.y + 1.0))
	);

	if (!isCollapsed)
	{
		const float lineY = low.y + headerHeight;
		Over(result, float4(0.0, 0.0, 0.0, 70.0 / 255.0), Box(pixel, float2(low.x, lineY - 0.5), float2(high.x, lineY + 0.5)));
	}
}

float4 PSCanvasNode(VertexOutput input)
	: SV_Target
{
	const NodeRecord node = LoadNode(input.id);
	const float2 pixel = UprightPixel(input.clip);

	if ((node.meta.x & NODE_REROUTE) != 0u)
	{
		return ShadeReroute(node, pixel);
	}

	const bool isLow = (g_P.flags & FLAG_LOW_ZOOM) != 0u;
	const float2 low = ToPixel(node.rect.xy);
	const float2 high = ToPixel(node.rect.xy + node.rect.zw);
	const float2 center = (low + high) * 0.5;
	const float2 halfSize = (high - low) * 0.5;
	const float rounded = node.shape.x * g_P.scale;
	const float radius = isLow ? 0.0 : rounded;
	float4 result = float4(0.0, 0.0, 0.0, 0.0);

	if (!isLow)
	{
		ShadeShadow(node, pixel, low, high, radius, result);
	}

	if ((node.meta.x & NODE_SELECTED) != 0u)
	{
		ShadeGlow(node, pixel, center, halfSize, rounded, result);
	}

	const float distance = RoundBox(pixel - center, halfSize, radius);
	Over(result, Unpack(node.colors.x), Coverage(distance));
	ShadeHeader(node, pixel, low, high, radius, node.shape.y * g_P.scale, result);
	// Dear ImGui's AddRect runs its path half a pixel inside the rectangle
	Over(result, Unpack(node.colors.z), Ring(distance + 0.5 * g_P.pixelUnit, node.shape.z * g_P.pixelUnit));

	return result;
}

// ---- pins ------------------------------------------------------------------------------------------------------------------

struct PinRecord
{
	float4 geometry;
	uint4 colors;
	uint4 meta;
};

PinRecord LoadPin(uint index)
{
	PinRecord pin;
	pin.geometry = g_Pins[index * 3u];
	pin.colors = asuint(g_Pins[index * 3u + 1u]);
	pin.meta = asuint(g_Pins[index * 3u + 2u]);

	return pin;
}

VertexOutput VSCanvasPin(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	const uint index = g_P.firstInstance + instance;
	const PinRecord pin = LoadPin(index);
	const bool isGlowing = (pin.meta.x & PIN_GLOW) != 0u;
	const bool isLow = (g_P.flags & FLAG_LOW_ZOOM) != 0u;

	if ((pin.meta.x & PIN_HIDDEN) != 0u || (isLow && !isGlowing))
	{
		return Culled();
	}

	const float extent = max(pin.geometry.z, isGlowing ? SOCKET_GLOW_RADIUS : 0.0) * g_P.scale + 3.0 * g_P.pixelUnit;
	const float2 center = ToPixel(pin.geometry.xy);

	if (IsOutsideCanvas(center - extent, center + extent))
	{
		return Culled();
	}

	VertexOutput output;
	output.clip = ToClip(center + (Corner(vertex) * 2.0 - 1.0) * extent);
	output.id = index;

	return output;
}

float4 PSCanvasPin(VertexOutput input)
	: SV_Target
{
	const PinRecord pin = LoadPin(input.id);
	const float2 p = UprightPixel(input.clip) - ToPixel(pin.geometry.xy);
	const float inner = pin.geometry.w * g_P.scale;
	const float outer = pin.geometry.z * g_P.scale;
	const uint shape = pin.meta.x & PIN_SHAPE_MASK;
	float4 result = float4(0.0, 0.0, 0.0, 0.0);

	if ((pin.meta.x & PIN_GLOW) != 0u)
	{
		const float ring = abs(length(p) - SOCKET_GLOW_RADIUS * g_P.scale) - g_P.pixelUnit;
		Over(result, Unpack(pin.colors.z), Coverage(ring));
	}

	float ringDistance = length(p) - outer;
	float fillDistance = length(p) - inner;

	if (shape == PIN_DIAMOND || shape == PIN_DIAMOND_DOT)
	{
		ringDistance = (abs(p.x) + abs(p.y) - outer) * 0.70710678;
		fillDistance = (abs(p.x) + abs(p.y) - inner) * 0.70710678;
	}
	else if (shape == PIN_SQUARE)
	{
		ringDistance = RoundBox(p, float2(outer, outer), 3.0 * g_P.scale);
		fillDistance = RoundBox(p, float2(inner, inner), 2.0 * g_P.scale);
	}

	const float4 ringColor = Unpack(pin.colors.y);
	Over(result, ringColor, Coverage(ringDistance));
	Over(result, Unpack(pin.colors.x), Coverage(fillDistance));

	if (shape == PIN_DIAMOND_DOT)
	{
		// the dot is 0.38 of the socket radius; the half diagonal is 1.3 of it
		Over(result, ringColor, Coverage(length(p) - inner * (0.38 / 1.3)));
	}

	return result;
}

// ---- wires ------------------------------------------------------------------------------------------------------------------

struct WireRecord
{
	float4 p01;
	float4 p23;
	float4 style;
	uint4 meta;
};

WireRecord LoadWire(uint index)
{
	WireRecord wire;
	wire.p01 = g_Wires[index * 4u];
	wire.p23 = g_Wires[index * 4u + 1u];
	wire.style = g_Wires[index * 4u + 2u];
	wire.meta = asuint(g_Wires[index * 4u + 3u]);

	return wire;
}

// Body width in pixels: the CPU rule, at least one pixel, or a fixed width at low zoom.
float WireWidth(WireRecord wire)
{
	const bool isLow = (g_P.flags & FLAG_LOW_ZOOM) != 0u;
	const float base = isLow ? LINK_LOW_ZOOM_WIDTH * g_P.uiScale * g_P.pixelUnit : max(wire.style.x * g_P.scale, g_P.pixelUnit);

	return base * wire.style.y;
}

float WireReach(WireRecord wire)
{
	return WireWidth(wire) + max(wire.style.z * g_P.uiScale * g_P.pixelUnit, LINK_HALO_EXTRA * g_P.pixelUnit) + 3.0;
}

VertexOutput VSCanvasWire(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	const uint index = g_P.firstInstance + instance;
	const WireRecord wire = LoadWire(index);

	if ((wire.meta.y & WIRE_HIDDEN) != 0u)
	{
		return Culled();
	}

	const float2 a = ToPixel(wire.p01.xy);
	const float2 b = ToPixel(wire.p01.zw);
	const float2 c = ToPixel(wire.p23.xy);
	const float2 d = ToPixel(wire.p23.zw);
	const float reach = WireReach(wire);
	const float2 low = min(min(a, b), min(c, d)) - reach;
	const float2 high = max(max(a, b), max(c, d)) + reach;

	if (IsOutsideCanvas(low, high))
	{
		return Culled();
	}

	VertexOutput output;
	output.clip = ToClip(lerp(low, high, Corner(vertex)));
	output.id = index;

	return output;
}

float2 CubicPoint(float2 a, float2 b, float2 c, float2 d, float t)
{
	const float s = 1.0 - t;

	return s * s * s * a + 3.0 * s * s * t * b + 3.0 * s * t * t * c + t * t * t * d;
}

float2 CubicTangent(float2 a, float2 b, float2 c, float2 d, float t)
{
	const float s = 1.0 - t;

	return 3.0 * s * s * (b - a) + 6.0 * s * t * (c - b) + 3.0 * t * t * (d - c);
}

static const int WIRE_COARSE_SAMPLES = 16;
static const int WIRE_REFINE_STEPS = 3;

// Distance from `p` to the cubic and the parameter of the nearest point: a coarse polyline scan picks the segment, Newton steps on
// the real curve refine it (clamped to [0, 1], so the ends are checked), and a degenerate derivative keeps the coarse result.
float2 CubicDistance(float2 p, float2 a, float2 b, float2 c, float2 d)
{
	float bestT = 0.0;
	float bestSquared = 1e30;

	for (int i = 0; i <= WIRE_COARSE_SAMPLES; ++i)
	{
		const float t = (float)i / (float)WIRE_COARSE_SAMPLES;
		const float2 offset = CubicPoint(a, b, c, d, t) - p;
		const float squared = dot(offset, offset);
		bestT = squared < bestSquared ? t : bestT;
		bestSquared = min(squared, bestSquared);
	}

	float t = bestT;

	for (int step = 0; step < WIRE_REFINE_STEPS; ++step)
	{
		const float2 offset = CubicPoint(a, b, c, d, t) - p;
		const float2 tangent = CubicTangent(a, b, c, d, t);
		const float slope = dot(tangent, tangent);
		t = slope > 1e-6 ? clamp(t - dot(offset, tangent) / slope, 0.0, 1.0) : t;
	}

	const float refined = length(CubicPoint(a, b, c, d, t) - p);
	const float coarse = sqrt(bestSquared);

	return refined <= coarse ? float2(refined, t) : float2(coarse, bestT);
}

// Distance from `p` to segment a-b.
float SegmentDistance(float2 p, float2 a, float2 b)
{
	const float2 ab = b - a;
	const float t = saturate(dot(p - a, ab) / max(dot(ab, ab), 1e-6));

	return length(p - (a + ab * t));
}

// A lower bound of the distance from `p` to the cubic, cheap enough to run on every fragment of the bounding box: the distance to the
// 4-segment polyline through the curve minus the most the curve can bend away from it (a chord of parameter length d lies within
// d^2 / 8 * max|B''| of the curve, and |B''| <= 6 * max(|a - 2b + c|, |b - 2c + d|)).
float CubicDistanceLowerBound(float2 p, float2 a, float2 b, float2 c, float2 d)
{
	const float bend = max(length(a - 2.0 * b + c), length(b - 2.0 * c + d));
	const float flatness = 6.0 * bend / (16.0 * 8.0);
	const float2 q1 = CubicPoint(a, b, c, d, 0.25);
	const float2 q2 = CubicPoint(a, b, c, d, 0.5);
	const float2 q3 = CubicPoint(a, b, c, d, 0.75);
	const float first = min(SegmentDistance(p, a, q1), SegmentDistance(p, q1, q2));
	const float second = min(SegmentDistance(p, q2, q3), SegmentDistance(p, q3, d));

	return min(first, second) - flatness;
}

float4 PSCanvasWire(VertexOutput input)
	: SV_Target
{
	const WireRecord wire = LoadWire(input.id);
	const float2 pixel = UprightPixel(input.clip);
	const float2 a = ToPixel(wire.p01.xy);
	const float2 b = ToPixel(wire.p01.zw);
	const float2 c = ToPixel(wire.p23.xy);
	const float2 d = ToPixel(wire.p23.zw);

	// most fragments of a long wire's bounding box are far from the curve: skip the full solve for them
	if (CubicDistanceLowerBound(pixel, a, b, c, d) > WireReach(wire))
	{
		return float4(0.0, 0.0, 0.0, 0.0);
	}

	const float2 nearest = CubicDistance(pixel, a, b, c, d);
	const bool isLow = (g_P.flags & FLAG_LOW_ZOOM) != 0u;
	const float width = WireWidth(wire);
	const uint flags = wire.meta.y;
	float4 result = float4(0.0, 0.0, 0.0, 0.0);

	if ((flags & WIRE_OUTLINED) != 0u)
	{
		const float outlineWidth = width + wire.style.z * g_P.uiScale * g_P.pixelUnit;
		Over(result, Unpack(g_P.selectionColor), Coverage(nearest.x - outlineWidth * 0.5));
	}
	else if ((flags & WIRE_HALO) != 0u && !isLow)
	{
		Over
		(
			result,
			float4(0.0, 0.0, 0.0, 80.0 / 255.0),
			Coverage(nearest.x - (width + LINK_HALO_EXTRA * g_P.pixelUnit) * 0.5)
		);
	}

	const bool isSecondHalf = (flags & WIRE_TWO_COLOR) != 0u && !isLow && nearest.y >= 0.5;
	Over(result, Unpack(isSecondHalf ? wire.meta.w : wire.meta.x), Coverage(nearest.x - width * 0.5));

	return result;
}
