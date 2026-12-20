// Source/Editor/DocumentEditConstants.h
// Constants that every document implementation (DocumentTables for graph documents, MockDocument for the plain-array
// comparison document) must agree on, so the two cannot drift apart.

#pragma once

#include <cstddef>

#include "Core/BasicTypes.h"

namespace editor
{
	// Coalesce keys of drags (equal keys on consecutive edits merge into one undo step); the low bits are the slot or row.
	constexpr u64 COALESCE_NODE_WIDTH = 1ull << 40;
	constexpr u64 COALESCE_SOCKET_VALUE = 2ull << 40;
	constexpr u64 COALESCE_SOCKET_COLOR = 3ull << 40;

	// Space between the selected nodes and the frame that wraps them, in canvas units.
	constexpr f32 FRAME_PADDING = 28.0f;

	// Number of frame hues (violet, teal, amber) a new frame cycles through.
	constexpr u32 FRAME_HUE_COUNT = 3;

	// The nesting depth (hue) of a new frame when `frameCount` frames exist already.
	constexpr u8 NextFrameNestingDepth(std::size_t frameCount)
	{
		return static_cast<u8>(frameCount % FRAME_HUE_COUNT);
	}
} // namespace editor
