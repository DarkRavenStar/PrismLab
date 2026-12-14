// Source/UI/RectOverlapGrid.cpp
// Uniform-grid overlap queries of screen rectangles: see UI/RectOverlapGrid.h.
#include "UI/RectOverlapGrid.h"

#include <algorithm>
#include <cstring>

namespace
{
	using namespace ui;

	// The cells a rectangle touches, inclusive.
	struct CellRange
	{
		u32 m_FirstX = 0;
		u32 m_FirstY = 0;
		u32 m_LastX = 0;
		u32 m_LastY = 0;
	};

	u32 CellOf(f32 position, f32 areaStart, f32 cellsPerPixel)
	{
		const f32 cell = (position - areaStart) * cellsPerPixel;
		const f32 lastCell = static_cast<f32>(RECT_GRID_CELLS_PER_AXIS - 1);

		return static_cast<u32>(std::clamp(cell, 0.0f, lastCell));
	}

	CellRange CellsOf(const RectOverlapGrid& grid, const Rect& rect)
	{
		return CellRange{
			.m_FirstX = CellOf(rect.min.x, grid.m_Area.min.x, grid.m_CellsPerPixel.x),
			.m_FirstY = CellOf(rect.min.y, grid.m_Area.min.y, grid.m_CellsPerPixel.y),
			.m_LastX = CellOf(rect.max.x, grid.m_Area.min.x, grid.m_CellsPerPixel.x),
			.m_LastY = CellOf(rect.max.y, grid.m_Area.min.y, grid.m_CellsPerPixel.y),
		};
	}

	u32 CellCount(const CellRange& cells)
	{
		return (cells.m_LastX - cells.m_FirstX + 1) * (cells.m_LastY - cells.m_FirstY + 1);
	}

	// True when a rectangle filed in `cell` overlaps `rect`.
	bool DoesCellHoldOverlap(const RectOverlapGrid& grid, u32 cell, const Rect& rect)
	{
		if (grid.m_CellGenerations[cell] != grid.m_Generation)
		{
			return false;
		}

		for (u16 entry = grid.m_CellFirstEntries[cell]; entry != RECT_GRID_NO_ENTRY;
			 entry = grid.m_EntryNext[entry])
		{
			if (DoRectsOverlap(grid.m_Rects[grid.m_EntryRects[entry]], rect))
			{
				return true;
			}
		}

		return false;
	}
} // namespace

namespace ui
{
	void InitRectOverlapGrid(RectOverlapGrid& grid, const Rect& area)
	{
		grid.m_Area = area;
		const f32 width = std::max(area.max.x - area.min.x, 1.0f);
		const f32 height = std::max(area.max.y - area.min.y, 1.0f);
		grid.m_CellsPerPixel = Vec2{
			.x = static_cast<f32>(RECT_GRID_CELLS_PER_AXIS) / width,
			.y = static_cast<f32>(RECT_GRID_CELLS_PER_AXIS) / height,
		};

		ResetRectOverlapGrid(grid);
	}

	void ResetRectOverlapGrid(RectOverlapGrid& grid)
	{
		++grid.m_Generation;

		if (grid.m_Generation == 0) // wrapped: no cell may look current
		{
			std::memset(grid.m_CellGenerations, 0, sizeof grid.m_CellGenerations);
			grid.m_Generation = 1;
		}

		grid.m_RectCount = 0;
		grid.m_EntryCount = 0;
	}

	bool IsRectOverlapGridEmpty(const RectOverlapGrid& grid)
	{
		return grid.m_RectCount == 0;
	}

	bool AddRectToGrid(RectOverlapGrid& grid, const Rect& rect)
	{
		const CellRange cells = CellsOf(grid, rect);

		if (grid.m_RectCount == RECT_GRID_MAX_RECTS ||
			grid.m_EntryCount + CellCount(cells) > RECT_GRID_MAX_ENTRIES)
		{
			return false;
		}

		const u16 rectIndex = static_cast<u16>(grid.m_RectCount);
		grid.m_Rects[grid.m_RectCount++] = rect;

		for (u32 y = cells.m_FirstY; y <= cells.m_LastY; ++y)
		{
			for (u32 x = cells.m_FirstX; x <= cells.m_LastX; ++x)
			{
				const u32 cell = y * RECT_GRID_CELLS_PER_AXIS + x;
				const u16 entry = static_cast<u16>(grid.m_EntryCount++);
				const bool isCellCurrent = grid.m_CellGenerations[cell] == grid.m_Generation;
				grid.m_EntryRects[entry] = rectIndex;
				grid.m_EntryNext[entry] =
					isCellCurrent ? grid.m_CellFirstEntries[cell] : RECT_GRID_NO_ENTRY;
				grid.m_CellFirstEntries[cell] = entry;
				grid.m_CellGenerations[cell] = grid.m_Generation;
			}
		}

		return true;
	}

	bool DoesRectOverlapGrid(const RectOverlapGrid& grid, const Rect& rect)
	{
		if (grid.m_RectCount == 0)
		{
			return false;
		}

		const CellRange cells = CellsOf(grid, rect);

		for (u32 y = cells.m_FirstY; y <= cells.m_LastY; ++y)
		{
			for (u32 x = cells.m_FirstX; x <= cells.m_LastX; ++x)
			{
				if (DoesCellHoldOverlap(grid, y * RECT_GRID_CELLS_PER_AXIS + x, rect))
				{
					return true;
				}
			}
		}

		return false;
	}
} // namespace ui
