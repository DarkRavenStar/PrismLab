// Source/UI/RectOverlapGrid.cpp
// Uniform-grid overlap queries of screen rectangles: see UI/RectOverlapGrid.h.

#include "UI/RectOverlapGrid.h"

#include <algorithm>
#include <cstring>
#include <iterator>

namespace
{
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
		const f32 lastCell = static_cast<f32>(ui::RECT_GRID_CELLS_PER_AXIS - 1);

		// `!(cell > 0)` is also true for NaN, so a non-finite coordinate files into the first cell, not an undefined cast.
		if (!(cell > 0.0f))
		{
			return 0;
		}

		return static_cast<u32>(std::min(cell, lastCell));
	}

	// A range never runs backwards: a rectangle with a NaN or smaller maximum would otherwise count its cells with an
	// unsigned subtraction that wraps and slips past the capacity check.
	CellRange OrderedCellRange(CellRange cells)
	{
		cells.m_LastX = std::max(cells.m_LastX, cells.m_FirstX);
		cells.m_LastY = std::max(cells.m_LastY, cells.m_FirstY);

		return cells;
	}

	CellRange CellsOf(const ui::RectOverlapGrid& grid, const ui::Rect& rect)
	{
		const ui::Rect& area = grid.m_Area;
		const f32 areaMinX = area.min.x;
		const f32 areaMinY = area.min.y;

		return OrderedCellRange(CellRange
		{
			.m_FirstX = CellOf(rect.min.x, areaMinX, grid.m_CellsPerPixel.x),
			.m_FirstY = CellOf(rect.min.y, areaMinY, grid.m_CellsPerPixel.y),
			.m_LastX = CellOf(rect.max.x, areaMinX, grid.m_CellsPerPixel.x),
			.m_LastY = CellOf(rect.max.y, areaMinY, grid.m_CellsPerPixel.y),
		});
	}

	u32 CellCount(const CellRange& cells)
	{
		return (cells.m_LastX - cells.m_FirstX + 1) * (cells.m_LastY - cells.m_FirstY + 1);
	}

	// True when a rectangle filed in `cell` overlaps `rect`.
	bool DoesCellHoldOverlap(const ui::RectOverlapGrid& grid, u32 cell, const ui::Rect& rect)
	{
		if (grid.m_CellGenerations[cell] != grid.m_Generation)
		{
			return false;
		}

		for (u16 entry = grid.m_CellFirstEntries[cell]; entry != ui::RECT_GRID_NO_ENTRY; entry = grid.m_EntryNext[entry])
		{
			if (ui::DoRectsOverlap(grid.m_Rects[grid.m_EntryRects[entry]], rect))
			{
				return true;
			}
		}

		return false;
	}

	CellRange HitCellsOf(const ui::HitGrid& grid, const ui::Rect& rect)
	{
		const ui::Rect& area = grid.m_Area;
		const f32 areaMinX = area.min.x;
		const f32 areaMinY = area.min.y;

		return OrderedCellRange(CellRange
		{
			.m_FirstX = CellOf(rect.min.x, areaMinX, grid.m_CellsPerUnit.x),
			.m_FirstY = CellOf(rect.min.y, areaMinY, grid.m_CellsPerUnit.y),
			.m_LastX = CellOf(rect.max.x, areaMinX, grid.m_CellsPerUnit.x),
			.m_LastY = CellOf(rect.max.y, areaMinY, grid.m_CellsPerUnit.y),
		});
	}

	// True when a rectangle filed in a cell of row `y`, from column `firstX` to `lastX`, overlaps `rect`.
	bool DoesRowHoldOverlap(const ui::RectOverlapGrid& grid, u32 y, u32 firstX, u32 lastX, const ui::Rect& rect)
	{
		for (u32 x = firstX; x <= lastX; ++x)
		{
			if (DoesCellHoldOverlap(grid, y * ui::RECT_GRID_CELLS_PER_AXIS + x, rect))
			{
				return true;
			}
		}

		return false;
	}
} // namespace

namespace ui
{
	void InitializeRectOverlapGrid(RectOverlapGrid& grid, const Rect& area)
	{
		grid.m_Area = area;
		const f32 width = std::max(area.max.x - area.min.x, 1.0f);
		const f32 height = std::max(area.max.y - area.min.y, 1.0f);
		grid.m_CellsPerPixel = Vec2
		{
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

		const u32 cellCount = CellCount(cells);

		if (grid.m_RectCount == RECT_GRID_MAX_RECTS || grid.m_EntryCount + cellCount > RECT_GRID_MAX_ENTRIES)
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
				grid.m_EntryNext[entry] = isCellCurrent ? grid.m_CellFirstEntries[cell] : RECT_GRID_NO_ENTRY;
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
			if (DoesRowHoldOverlap(grid, y, cells.m_FirstX, cells.m_LastX, rect))
			{
				return true;
			}
		}

		return false;
	}

	void InvalidateHitGrid(HitGrid& grid)
	{
		grid.m_EntryCount = 0;
		grid.m_WasBuilt = false;
		grid.m_WasLinkLayerTried = false;
		grid.m_Cards.m_IsReady = false;
		grid.m_Links.m_IsReady = false;
	}

	void InitializeHitGrid(HitGrid& grid, const Rect& area, f32 pinRadius, f32 linkMargin)
	{
		grid.m_Area = area;
		const f32 width = std::max(area.max.x - area.min.x, 1.0f);
		const f32 height = std::max(area.max.y - area.min.y, 1.0f);
		grid.m_CellsPerUnit = Vec2
		{
			.x = static_cast<f32>(RECT_GRID_CELLS_PER_AXIS) / width,
			.y = static_cast<f32>(RECT_GRID_CELLS_PER_AXIS) / height,
		};

		grid.m_PinRadius = pinRadius;
		grid.m_LinkMargin = linkMargin;
		InvalidateHitGrid(grid);
	}

	HitLayerBuilder::HitLayerBuilder(HitGrid& grid, HitLayer& layer)
		: m_Grid(grid)
		, m_Layer(layer)
	{
		layer.m_IsReady = false;
		std::fill(std::begin(layer.m_Starts), std::end(layer.m_Starts), u32(0));
	}

	void HitLayerBuilder::Count(const Rect& rect)
	{
		if (!DoRectsOverlap(rect, m_Grid.m_Area))
		{
			return;
		}

		const CellRange cells = HitCellsOf(m_Grid, rect);
		m_Total += CellCount(cells);

		if (m_Total > UINT32_MAX)
		{
			return;
		}

		for (u32 y = cells.m_FirstY; y <= cells.m_LastY; ++y)
		{
			for (u32 x = cells.m_FirstX; x <= cells.m_LastX; ++x)
			{
				++m_Layer.m_Starts[y * RECT_GRID_CELLS_PER_AXIS + x];
			}
		}
	}

	bool HitLayerBuilder::Seal()
	{
		const u64 required = static_cast<u64>(m_Grid.m_EntryCount) + m_Total;

		if (required > UINT32_MAX)
		{
			return false;
		}

		if (required > m_Grid.m_Entries.size())
		{
			m_Grid.m_Entries.resize(static_cast<size_t>(required));
		}

		// counts to the end (exclusive) of each cell's range; Place then moves each start down to the cell's first entry
		u32 end = m_Grid.m_EntryCount;

		for (u32 cell = 0; cell < RECT_GRID_CELL_COUNT; ++cell)
		{
			end += m_Layer.m_Starts[cell];
			m_Layer.m_Starts[cell] = end;
		}

		m_Layer.m_Starts[RECT_GRID_CELL_COUNT] = end;

		return true;
	}

	void HitLayerBuilder::Place(u32 id, const Rect& rect)
	{
		if (!DoRectsOverlap(rect, m_Grid.m_Area))
		{
			return;
		}

		const CellRange cells = HitCellsOf(m_Grid, rect);

		for (u32 y = cells.m_FirstY; y <= cells.m_LastY; ++y)
		{
			for (u32 x = cells.m_FirstX; x <= cells.m_LastX; ++x)
			{
				m_Grid.m_Entries[--m_Layer.m_Starts[y * RECT_GRID_CELLS_PER_AXIS + x]] = id;
			}
		}
	}

	void HitLayerBuilder::Finish()
	{
		m_Grid.m_EntryCount += static_cast<u32>(m_Total);
		m_Layer.m_IsReady = true;
	}

	bool FindHitCell(const HitGrid& grid, const HitLayer& layer, Vec2 world, HitCell& cell)
	{
		const bool isInsideArea = ContainsPoint(grid.m_Area, world);

		if (!layer.m_IsReady || !isInsideArea)
		{
			return false;
		}

		const ui::Rect& area = grid.m_Area;
		const f32 areaMinX = area.min.x;
		const f32 areaMinY = area.min.y;
		const u32 x = CellOf(world.x, areaMinX, grid.m_CellsPerUnit.x);
		const u32 y = CellOf(world.y, areaMinY, grid.m_CellsPerUnit.y);
		const u32 index = y * RECT_GRID_CELLS_PER_AXIS + x;
		cell.m_Begin = grid.m_Entries.data() + layer.m_Starts[index];
		cell.m_End = grid.m_Entries.data() + layer.m_Starts[index + 1];

		return true;
	}
} // namespace ui
