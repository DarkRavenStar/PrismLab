// Source/UI/GraphView.h
// The plain data the node canvas reads: arrays of node, socket, link and frame rows. The canvas never owns or mutates them;
// a document fills the rows each frame and applies the CanvasEvents the canvas returns.

#pragma once

#include <array>
#include <span>

#include "Core/BasicTypes.h"
#include "UI/CanvasMath.h"
#include "UI/Color.h"

namespace ui
{
	// Data type of a socket: picks the socket and link colour.
	enum class SocketType : u8
	{
		FLOAT,
		VECTOR,
		COLOR,
		INT,
		BOOL,
		SHADER,
		TEXTURE,
		MASK,
		STRING,
		UNKNOWN,
		COUNT,
	};

	// Meaning of a socket: circle = one value for the material, diamond = varying per pixel, square = resource handle.
	// With CanvasOptions::m_AreSocketsResources: circle = buffer, diamond = depth texture, square = color texture.
	enum class SocketShape : u8
	{
		CIRCLE,
		DIAMOND,
		DIAMOND_DOT,
		SQUARE,
	};

	// Node category: picks the header colour.
	enum class NodeCategory : u8
	{
		OUTPUT,
		INPUT,
		TEXTURE,
		COLOR,
		VECTOR,
		SHADER,
		UTILITY,
		LAYOUT,
		COUNT,
	};

	inline constexpr u32 NODE_BYPASSED = 1u << 0;
	inline constexpr u32 NODE_ERROR = 1u << 1;
	inline constexpr u32 NODE_ACTIVE = 1u << 2; // the node whose output the preview shows (orange outline)
	inline constexpr u32 NODE_SHOW_PREVIEW = 1u << 3; // show the inline thumbnail area
	inline constexpr u32 NODE_COLLAPSED = 1u << 4; // header only
	inline constexpr u32 NODE_REROUTE = 1u << 5; // a dot with one input and one output socket, no card
	inline constexpr u32 NODE_COMPILING = 1u << 6; // spinner badge
	inline constexpr u32 NODE_SEARCH_MATCH = 1u << 7; // search match outline
	inline constexpr u32 NODE_PREVIEW_SPHERE = 1u << 8; // the thumbnail is a lit sphere in m_PreviewColor (surface results)

	// Value of SocketRow::m_TypeId that means "use the numeric value of m_Type".
	inline constexpr u32 NO_TYPE_ID = 0xffffffffu;

	// Most components a VECTOR socket can have (x, y and z).
	inline constexpr u32 MAX_VECTOR_COMPONENTS = 3;
	// What the fields of a vector socket are called, in component order.
	inline constexpr std::array<const char*, MAX_VECTOR_COMPONENTS> VECTOR_COMPONENT_NAMES =
	{
		"x",
		"y",
		"z",
	};

	// One socket. Outputs of a node come first in the socket array, then its inputs.
	struct SocketRow
	{
		const char* m_Name = "";
		SocketType m_Type = SocketType::FLOAT;
		SocketShape m_Shape = SocketShape::CIRCLE;
		bool m_HasValue = true; // unlinked inputs show an inline value field
		f32 m_Value = 0.0f; // FLOAT/INT/BOOL display value; 0..1 also drives the fill bar
		ColorRGBA m_Color = { 0.502f, 0.502f, 0.502f, 1.0f }; // COLOR display value
		// The document's own socket type id, the index into GraphView::m_TypeCompatibility. NO_TYPE_ID = the numeric value of
		// m_Type (documents that use the widget's own socket types need not fill it).
		u32 m_TypeId = NO_TYPE_ID;
		// VECTOR display value: x, y and z, of which the first m_ComponentCount exist.
		std::array<f32, MAX_VECTOR_COMPONENTS> m_Vector{};
		u8 m_ComponentCount = MAX_VECTOR_COMPONENTS; // components of a VECTOR socket
	};

	struct NodeRow
	{
		const char* m_Title = "";
		NodeCategory m_Category = NodeCategory::UTILITY;
		u32 m_Flags = 0;
		Vec2 m_Position; // world position of the top-left corner
		f32 m_Width = 0.0f; // 0 = default card width
		u32 m_FirstSocket = 0; // index into the socket array
		u16 m_OutputCount = 0;
		u16 m_InputCount = 0;
		ColorRGBA m_PreviewColor = { 0.376f, 0.376f, 0.376f, 1.0f }; // thumbnail base colour
		const char* m_Badge = nullptr; // small chip in the header ("GPU", "CPU")
		// Thumbnail of the node's own result: m_PreviewResolution x m_PreviewResolution packed colours (Rgba layout, row-major), owned by the
		// document and valid until its next mutation. nullptr = draw the m_PreviewColor placeholder.
		// The only producer is MaterialDocument (THUMBNAIL_SIZE = 12), so a card draws at most 144 sample rectangles.
		// Nothing clamps a larger resolution; a producer must keep it small.
		const u32* m_PreviewPixels = nullptr;
		u32 m_PreviewResolution = 0;
		// The name of a node that stays the same across undo and redo, while its row index may move; 0 = no key.
		u32 m_Key = 0;
	};

	// A link from an output socket to an input socket (indices into the socket array).
	struct LinkRow
	{
		u32 m_FromSocket = 0;
		u32 m_ToSocket = 0;
	};

	struct FrameRow
	{
		const char* m_Title = "";
		Vec2 m_Position;
		Vec2 m_Size;
		u8 m_NestingDepth = 0; // nesting depth: picks the hue (violet, teal, amber)
	};

	struct GraphView
	{
		// The nodes' socket blocks ascend: NodeRow::m_FirstSocket never decreases from one node to the next, so the node that owns a
		// socket is found by binary search.
		std::span<const NodeRow> m_Nodes;
		std::span<const SocketRow> m_Sockets;
		std::span<const LinkRow> m_Links;
		std::span<const FrameRow> m_Frames;
		// Which socket types may be linked, as data from the document: entry [from * m_TypeCount + to] is 1 when an output of
		// type id `from` may feed an input of type id `to`. The canvas highlights and emits exactly what the document will accept,
		// so the two can never disagree. Empty = only equal type ids connect.
		std::span<const u8> m_TypeCompatibility;
		u32 m_TypeCount = 0;
		// A new value whenever the document changes (an edit, undo, redo): an index kept from an earlier view may name
		// another row then, even when every count is the same. A view that never changes leaves it 0.
		u32 m_Revision = 0;
	};
} // namespace ui
