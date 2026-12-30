// Source/UI/CanvasGPU.h
// The data of the GPU-driven node canvas (native Vulkan renderer).
//
// Contents:
//   - Packed std430 records of cards, wires and pins in graph space.
//   - Persistent tables with dirty ranges, and the draw commands a frame records.
//
// Updates:
//   - Panning and zooming change only CanvasGPUView (the camera uniform).
//   - The tables are written only when a graph edit, a hover or a selection changes a record.
//
// No Dear ImGui and no Vulkan here: the editor's VulkanCanvas.cpp reads these tables and draws them.

#pragma once

#include <cstddef>
#include <cstring>
#include <vector>

#include "Core/BasicTypes.h"

struct ImDrawList;
struct ImDrawCmd;

namespace ui
{
	// Frames the GPU may still read while the CPU writes the next one: every table keeps one pending-range list per slot.
	inline constexpr u32 CANVAS_GPU_FRAME_SLOTS = 2;

	// A run of records [m_First, m_First + m_Count) of a table that a GPU copy of one frame slot still lacks.
	struct CanvasGPURange
	{
		u32 m_First = 0;
		u32 m_Count = 0;
	};

	// Above this many pending ranges of one slot they collapse into one covering range (bounded bookkeeping).
	inline constexpr u32 CANVAS_GPU_MAX_RANGES = 64;

	// Card, 64 bytes (std430, 16-byte rows). Rect and radii are graph-space units; the border width is in screen pixels (UI scale 1).
	struct alignas(16) NodeGPU
	{
		f32 m_X = 0.0f; // rect: x, y, width, height
		f32 m_Y = 0.0f;
		f32 m_Width = 0.0f;
		f32 m_Height = 0.0f;
		f32 m_Radius = 0.0f; // shape: corner radius, header height, border width (pixels), shadow colour
		f32 m_HeaderHeight = 0.0f;
		f32 m_BorderWidth = 0.0f;
		u32 m_ShadowColor = 0; // the theme's contact shadow
		u32 m_BodyColor = 0; // colours (Dear ImGui byte order: red is the low byte): body, header, border, selection glow
		u32 m_HeaderColor = 0;
		u32 m_BorderColor = 0;
		u32 m_GlowColor = 0;
		u32 m_Flags = 0; // meta: flags, z order, first pin, pin count
		u32 m_ZOrder = 0;
		u32 m_FirstPin = 0;
		u32 m_PinCount = 0;
	};

	// Bezier wire, 64 bytes. Control points are graph-space; width scale and extras are multipliers and pixels.
	struct alignas(16) WireGPU
	{
		f32 m_P0X = 0.0f; // p01: p0.xy, p1.xy
		f32 m_P0Y = 0.0f;
		f32 m_P1X = 0.0f;
		f32 m_P1Y = 0.0f;
		f32 m_P2X = 0.0f; // p23: p2.xy, p3.xy
		f32 m_P2Y = 0.0f;
		f32 m_P3X = 0.0f;
		f32 m_P3Y = 0.0f;
		f32 m_Width = 0.0f; // style: width (graph units), width scale, extra outline width (pixels), reserved
		f32 m_WidthScale = 1.0f;
		f32 m_OutlineExtra = 0.0f;
		f32 m_Reserved = 0.0f;
		u32 m_FromColor = 0; // meta: colour of the first half, flags, z order, colour of the second half
		u32 m_Flags = 0;
		u32 m_ZOrder = 0;
		u32 m_ToColor = 0;
	};

	// Socket pin, 48 bytes.
	struct alignas(16) PinGPU
	{
		f32 m_CenterX = 0.0f; // geometry: centre, outer radius, inner radius (graph units)
		f32 m_CenterY = 0.0f;
		f32 m_OuterRadius = 0.0f;
		f32 m_InnerRadius = 0.0f;
		u32 m_FillColor = 0; // colours: fill, ring, glow, reserved
		u32 m_RingColor = 0;
		u32 m_GlowColor = 0;
		u32 m_ReservedColor = 0;
		u32 m_Flags = 0; // meta: flags (shape in the low bits), node index, z order, reserved
		u32 m_NodeIndex = 0;
		u32 m_ZOrder = 0;
		u32 m_Reserved = 0;
	};

	inline constexpr std::size_t NODE_GPU_BYTES = 64;
	inline constexpr std::size_t WIRE_GPU_BYTES = 64;
	inline constexpr std::size_t PIN_GPU_BYTES = 48;
	static_assert(sizeof(NodeGPU) == NODE_GPU_BYTES && alignof(NodeGPU) == 16);
	static_assert(sizeof(WireGPU) == WIRE_GPU_BYTES && alignof(WireGPU) == 16);
	static_assert(sizeof(PinGPU) == PIN_GPU_BYTES && alignof(PinGPU) == 16);
	static_assert
	(
		offsetof(NodeGPU, m_Radius) == 16 && offsetof(NodeGPU, m_BodyColor) == 32 && offsetof(NodeGPU, m_Flags) == 48
	);
	static_assert(offsetof(WireGPU, m_P2X) == 16 && offsetof(WireGPU, m_Width) == 32 && offsetof(WireGPU, m_FromColor) == 48);
	static_assert(offsetof(PinGPU, m_FillColor) == 16 && offsetof(PinGPU, m_Flags) == 32);

	// NodeGPU::m_Flags
	inline constexpr u32 NODE_GPU_SELECTED = 1u << 0; // draws the glow
	inline constexpr u32 NODE_GPU_COLLAPSED = 1u << 1;
	inline constexpr u32 NODE_GPU_BYPASSED = 1u << 2; // no header depth lines
	inline constexpr u32 NODE_GPU_REROUTE = 1u << 3; // a disc (m_BodyColor ring, m_HeaderColor fill, m_BorderColor hover ring)
	inline constexpr u32 NODE_GPU_HOVERED = 1u << 4; // reroute: the hover ring
	inline constexpr u32 NODE_GPU_HIDDEN = 1u << 5; // not drawn

	// WireGPU::m_Flags
	inline constexpr u32 WIRE_GPU_OUTLINED = 1u << 0; // selection-coloured outline under the body
	inline constexpr u32 WIRE_GPU_HALO = 1u << 1; // dark halo under the body
	inline constexpr u32 WIRE_GPU_TWO_COLOR = 1u << 2; // m_FromColor on the first half, m_ToColor on the second
	inline constexpr u32 WIRE_GPU_HIDDEN = 1u << 3; // not drawn

	// PinGPU::m_Flags: the low 4 bits are the shape
	inline constexpr u32 PIN_GPU_SHAPE_MASK = 0xfu;
	inline constexpr u32 PIN_GPU_SHAPE_CIRCLE = 0;
	inline constexpr u32 PIN_GPU_SHAPE_DIAMOND = 1;
	inline constexpr u32 PIN_GPU_SHAPE_DIAMOND_DOT = 2;
	inline constexpr u32 PIN_GPU_SHAPE_SQUARE = 3;
	inline constexpr u32 PIN_GPU_GLOW = 1u << 4;
	inline constexpr u32 PIN_GPU_HIDDEN = 1u << 5;

	// A table of records with the ranges each frame slot's GPU copy still lacks.
	template <class Record>
	struct CanvasGPUTable
	{
		std::vector<Record> m_Records;
		std::vector<CanvasGPURange> m_Pending[CANVAS_GPU_FRAME_SLOTS];
	};

	// Ignores empty ranges; merges one starting inside or at the end of the last range; excess ranges collapse to their cover.
	inline void AddPendingRange(std::vector<CanvasGPURange>& ranges, u32 first, u32 count)
	{
		if (count == 0)
		{
			return;
		}

		bool isMergeable = false;

		if (!ranges.empty())
		{
			const CanvasGPURange& lastRange = ranges.back();
			isMergeable = first <= lastRange.m_First + lastRange.m_Count && first >= lastRange.m_First;
		}

		if (isMergeable)
		{
			const u32 end = first + count;
			const u32 oldEnd = ranges.back().m_First + ranges.back().m_Count;
			ranges.back().m_Count = (end > oldEnd ? end : oldEnd) - ranges.back().m_First;

			return;
		}

		ranges.push_back(CanvasGPURange{ .m_First = first, .m_Count = count });

		if (ranges.size() > CANVAS_GPU_MAX_RANGES)
		{
			// ranges of one slot arrive in any order across frames: the cover needs the lowest start of all of them
			u32 lowest = ranges.front().m_First;
			u32 highest = 0;

			for (const CanvasGPURange& range : ranges)
			{
				lowest = range.m_First < lowest ? range.m_First : lowest;
				highest = range.m_First + range.m_Count > highest ? range.m_First + range.m_Count : highest;
			}

			ranges.assign(1, CanvasGPURange{ .m_First = lowest, .m_Count = highest - lowest });
		}
	}

	// Marks the record range pending for every frame slot; the caller supplies a valid table range.
	template <class Record>
	void MarkTableDirty(CanvasGPUTable<Record>& table, u32 first, u32 count)
	{
		for (std::vector<CanvasGPURange>& slot : table.m_Pending)
		{
			AddPendingRange(slot, first, count);
		}
	}

	// Sets the table to `count` records; new ones are marked pending. Capacity is kept.
	template <class Record>
	void ResizeTable(CanvasGPUTable<Record>& table, u32 count)
	{
		const u32 oldCount = static_cast<u32>(table.m_Records.size());
		table.m_Records.resize(count);

		if (count > oldCount)
		{
			MarkTableDirty(table, oldCount, count - oldCount);
		}
	}

	// Writes `record` at `index` (inside the table) when it differs from what is there; returns true when it did.
	template <class Record>
	bool StoreRecord(CanvasGPUTable<Record>& table, u32 index, const Record& record)
	{
		Record& slot = table.m_Records[index];

		if (std::memcmp(&slot, &record, sizeof(Record)) == 0)
		{
			return false;
		}

		slot = record;
		MarkTableDirty(table, index, 1);

		return true;
	}

	// Which pipeline run a draw command stands for.
	enum class CanvasGPUCommandType : u8
	{
		GRID,
		WIRES,
		NODES, // cards [m_First, m_First + m_Count) and the pins of those cards
	};

	struct CanvasGPUCommand
	{
		CanvasGPUCommandType m_Type = CanvasGPUCommandType::GRID;
		u32 m_First = 0;
		u32 m_Count = 0;
		u32 m_FirstPin = 0;
		u32 m_PinCount = 0;
	};

	// The camera: everything that changes while panning and zooming. screen = graph * m_Scale + (m_TranslateX, m_TranslateY).
	struct CanvasGPUView
	{
		f32 m_Scale = 1.0f; // pixels per graph unit (zoom times UI scale)
		f32 m_TranslateX = 0.0f;
		f32 m_TranslateY = 0.0f;
		f32 m_PixelScale = 1.0f; // UI scale: screen sizes written for scale 1
		f32 m_CanvasMinX = 0.0f; // the canvas rectangle in framebuffer pixels
		f32 m_CanvasMinY = 0.0f;
		f32 m_CanvasMaxX = 0.0f;
		f32 m_CanvasMaxY = 0.0f;
		f32 m_GridSpacing = 24.0f; // graph units between grid dots (doubled while denser than the minimum)
		u32 m_GridMajorEvery = 4;
		u32 m_MinorDotColor = 0;
		u32 m_MajorDotColor = 0;
		u32 m_SelectionColor = 0; // outline of a selected wire
		u32 m_IsLowZoom = 0; // simplified cards and wires
		u32 m_ShowsGrid = 0;
	};

	struct CanvasGPUScene
	{
		CanvasGPUTable<NodeGPU> m_Nodes;
		CanvasGPUTable<WireGPU> m_Wires;
		CanvasGPUTable<PinGPU> m_Pins;
		CanvasGPUView m_View;
		std::vector<CanvasGPUCommand> m_Commands; // this frame's, in draw order
		// Bytes the last renderer upload wrote into the tables (0 while only the camera changes).
		u64 m_LastUploadBytes = 0;
	};

	// What an ImDrawList callback receives (copied into the draw list by AddCallback).
	struct CanvasGPUCallbackData
	{
		CanvasGPUScene* m_Scene = nullptr;
		void* m_Context = nullptr; // the renderer, from CanvasOptions
		u32 m_CommandIndex = 0;
		u32 m_Reserved = 0;
	};

	// How the canvas asks the host to draw: when m_DrawCallback is set (an ImDrawCallback), DrawCanvas fills the scene of its state and
	// adds callbacks instead of tessellating the grid, cards, reroutes, sockets and links.
	struct CanvasGPUHost
	{
		void (*m_DrawCallback)(const ImDrawList* drawList, const ImDrawCmd* drawCommand) = nullptr;
		void* m_Context = nullptr;
	};
} // namespace ui
