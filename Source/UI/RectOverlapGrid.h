// Source/UI/RectOverlapGrid.h
// A uniform grid of screen rectangles that answers "does this rectangle overlap any added one?" by testing only the rectangles
// filed in the grid cells it touches, so N adds and N queries cost about O(N), not O(N^2).
//
// The canvas uses it to keep the draw order of batched text exact: the cards whose MSDF text is queued (MSDFTextBatch, UI/MSDFCanvasText.h) are
// added; a later card that overlaps one of them flushes the text first, so text never shows through a card drawn above it.
//
// Fixed capacity and no heap: lives on the stack for one frame. AddRectToGrid returns false when full; the caller then empties
// the grid (ResetRectOverlapGrid) the same way it does after a flush. Reset is O(1): cells carry the generation that filled them.

#pragma once

#include "Core/BasicTypes.h"
#include "UI/CanvasMath.h"

namespace ui
{
	inline constexpr u32 RECT_GRID_CELLS_PER_AXIS = 32;
	inline constexpr u32 RECT_GRID_CELL_COUNT = RECT_GRID_CELLS_PER_AXIS * RECT_GRID_CELLS_PER_AXIS;
	inline constexpr u32 RECT_GRID_MAX_RECTS = 512;
	// cell entries (a rectangle is filed in every cell it touches)
	inline constexpr u32 RECT_GRID_MAX_ENTRIES = 4096;
	inline constexpr u16 RECT_GRID_NO_ENTRY = 0xffff;

	struct RectOverlapGrid
	{
		// the screen area the cells divide; rectangles outside it are clamped to the border cells
		Rect m_Area;
		Vec2 m_CellsPerPixel;
		u32 m_Generation = 1;
		// a cell's list is valid when this equals m_Generation
		u32 m_CellGenerations[RECT_GRID_CELL_COUNT] = {};
		u16 m_CellFirstEntries[RECT_GRID_CELL_COUNT]; // first entry of each cell's list
		Rect m_Rects[RECT_GRID_MAX_RECTS];
		u32 m_RectCount = 0;
		u16 m_EntryRects[RECT_GRID_MAX_ENTRIES]; // rectangle of each entry
		u16 m_EntryNext[RECT_GRID_MAX_ENTRIES]; // next entry of the same cell
		u32 m_EntryCount = 0;
	};

	// Sets the area and empties the grid.
	void InitRectOverlapGrid(RectOverlapGrid& grid, const Rect& area);

	// Empties the grid in O(1).
	void ResetRectOverlapGrid(RectOverlapGrid& grid);

	bool IsRectOverlapGridEmpty(const RectOverlapGrid& grid);

	// Files `rect`; false (nothing filed) when the grid is full.
	bool AddRectToGrid(RectOverlapGrid& grid, const Rect& rect);

	// True when `rect` overlaps (touching counts, as DoRectsOverlap) any filed rectangle.
	bool DoesRectOverlapGrid(const RectOverlapGrid& grid, const Rect& rect);
} // namespace ui
