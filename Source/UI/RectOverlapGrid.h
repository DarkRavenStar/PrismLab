// Source/UI/RectOverlapGrid.h
// A uniform grid of screen rectangles that answers "does this rectangle overlap any added one?" by testing only the rectangles
// filed in the grid cells it touches, so N adds and N queries cost about O(N), not O(N^2).
//
// The canvas uses it to keep the draw order of batched text exact: the cards whose MSDF text is queued (MSDFTextBatch, UI/MSDFCanvasText.h) are
// added; a later card that overlaps one of them flushes the text first, so text never shows through a card drawn above it.
//
// Fixed capacity and no heap: lives on the stack for one frame. AddRectToGrid returns false when full; the caller then empties
// the grid (ResetRectOverlapGrid) the same way it does after a flush. Reset is O(1): cells carry the generation that filled them.
//
// HitGrid, further down, is the second use of the same 32 x 32 cells: it answers "which cards, frames and links are near this
// point?" for mouse hit tests, from a flat counting-sorted table that takes about 20 KB and sits in the L1 cache.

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

	// ---- HitGrid: candidates of a mouse hit test --------------------------------------------------------------------------
	// The cells divide a world rectangle (the part of the canvas on screen). Each cell lists, in ascending order, the ids of the
	// items whose rectangle touches it; a hit test reads the one cell under the cursor (1 to 3 ids on a normal canvas) and runs
	// its exact test on those, the topmost first, instead of on every item. The lists are packed in one array by a counting
	// sort (count, prefix sum, place), so there are no per-cell allocations and no pointers to chase; nothing is allocated once
	// the grid exists.
	//
	// A grid is a pruning step and never the answer: it is only ever asked for a superset of the items a test can hit. Whatever it
	// cannot hold (more than HIT_GRID_MAX_ENTRIES cell entries, an index past HIT_ID_INDEX_MASK, a point outside the area) is left
	// to the caller's brute-force test, so a hit test gives the same result with or without it.
	//
	// Two layers share the entry array: cards (node and frame ids, built together) and links (built when the first link test asks).
	inline constexpr u32 HIT_GRID_MAX_ENTRIES = 8192;
	// ids of a card layer: the kind in the top two bits, the index in the rest
	inline constexpr u32 HIT_ID_INDEX_BITS = 14;
	inline constexpr u32 HIT_ID_INDEX_MASK = (1u << HIT_ID_INDEX_BITS) - 1;
	inline constexpr u16 HIT_ID_NODE = 0;
	inline constexpr u16 HIT_ID_FRAME = static_cast<u16>(1u << HIT_ID_INDEX_BITS);

	struct HitLayer
	{
		// false until built; also false when the layer did not fit and its tests stay brute force
		bool m_IsReady = false;
		// First entry of each cell; cell c holds m_Entries[m_Starts[c] .. m_Starts[c + 1]).
		u16 m_Starts[RECT_GRID_CELL_COUNT + 1] = {};
	};

	struct HitGrid
	{
		Rect m_Area; // world rectangle the cells divide
		Vec2 m_CellsPerUnit;
		// Cards are filed expanded by this (the socket hit radius), so one list serves node and socket tests.
		f32 m_PinRadius = 0.0f;
		// Links are filed expanded by this (the link hover distance in world units, plus a margin).
		f32 m_LinkMargin = 0.0f;
		u32 m_EntryCount = 0;
		// the cards were built (or found not to fit) for m_Area, m_PinRadius and m_LinkMargin
		bool m_WasBuilt = false;
		// the link layer was tried since the grid was last emptied (it stays not ready when it did not fit; do not retry)
		bool m_WasLinkLayerTried = false;
		HitLayer m_Cards;
		HitLayer m_Links;
		u16 m_Entries[HIT_GRID_MAX_ENTRIES] = {};
	};

	// Empties both layers without touching the area: the cards they were built from moved.
	void InvalidateHitGrid(HitGrid& grid);

	// Sets the area and empties both layers.
	void InitHitGrid(HitGrid& grid, const Rect& area, f32 pinRadius, f32 linkMargin);

	// Fills one layer: Count every item (the same items, the same rectangles) and Seal, then Place every item in descending
	// id order and Finish. Items that do not touch the grid area are skipped by both. Seal says false when the layer does
	// not fit; the layer is then left not ready and nothing else may be called on the builder.
	class HitLayerBuilder
	{
	public:
		HitLayerBuilder(HitGrid& grid, HitLayer& layer);

		void Count(const Rect& rect);

		bool Seal();

		void Place(u16 id, const Rect& rect);

		void Finish();

	private:
		HitGrid& m_Grid;
		HitLayer& m_Layer;
		u32 m_Total = 0;
	};

	// The ids filed in the cell of `world`, ascending; false (and no ids) when the layer is not ready or `world` is outside the
	// area, so the caller must test everything.
	struct HitCell
	{
		const u16* m_Begin = nullptr;
		const u16* m_End = nullptr;
	};

	bool FindHitCell(const HitGrid& grid, const HitLayer& layer, Vec2 world, HitCell& cell);
} // namespace ui
