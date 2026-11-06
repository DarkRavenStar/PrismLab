// engine/ui/include/ui/GlyphPacking.h
// Rectangle packing for the glyph atlas: shelves, tallest first. Plain data in, plain data out, no allocation of its own except
// one index array; deterministic (the same input always gives the same placement).
#pragma once

#include <core/BasicTypes.h>

namespace ui
{
struct PackRect
{
    u16 m_Width = 0;
    u16 m_Height = 0;
    u16 m_X = 0;  // output
    u16 m_Y = 0;  // output
    bool m_IsPacked = false;  // output
};

// Places every rectangle inside `atlasWidth` x `atlasHeight` with `spacing` empty texels between neighbours and to the right and
// below each one. A rectangle with a zero width or height is "packed" at (0, 0) and takes no room. Returns false when some rectangle
// did not fit (those keep m_IsPacked = false; the others are placed).
bool PackRects(PackRect* rects, u32 count, u32 atlasWidth, u32 atlasHeight, u32 spacing);

// The smallest size of the ladder 256x256, 512x256, 512x512, 1024x512, ... (width doubles first) up to `maxSize` in which all
// rectangles fit; the rectangles are left packed at that size. Returns false when even maxSize x maxSize is too small.
bool PackRectsGrowing(PackRect* rects, u32 count, u32 spacing, u32 maxSize, u32& atlasWidth, u32& atlasHeight);
}  // namespace ui
