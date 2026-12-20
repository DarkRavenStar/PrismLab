// Source/UI/Tests/RectOverlapGridTests.cpp
// RectOverlapGrid: overlap answers equal a test against every added rectangle; reset, clamping and the full grid.

#include <limits>
#include <memory>

#include "doctest/doctest.h"

#include "UI/RectOverlapGrid.h"

namespace
{
	constexpr ui::Rect GRID_AREA =
	{
		.min = { .x = 0.0f, .y = 0.0f },
		.max = { .x = 1000.0f, .y = 500.0f },
	};

	ui::Rect MakeTestRect(f32 x, f32 y, f32 width, f32 height)
	{
		return ui::Rect
		{
			.min = { .x = x, .y = y },
			.max = { .x = x + width, .y = y + height },
		};
	}
} // namespace

TEST_CASE("RectOverlapGrid finds overlaps and only overlaps")
{
	auto grid = std::make_unique<ui::RectOverlapGrid>();
	ui::InitializeRectOverlapGrid(*grid, GRID_AREA);
	CHECK(ui::IsRectOverlapGridEmpty(*grid));
	CHECK_FALSE(ui::DoesRectOverlapGrid(*grid, GRID_AREA));

	REQUIRE(ui::AddRectToGrid(*grid, MakeTestRect(100.0f, 100.0f, 50.0f, 50.0f)));
	CHECK(ui::DoesRectOverlapGrid(*grid, MakeTestRect(140.0f, 140.0f, 50.0f, 50.0f)));
	// touching counts, as DoRectsOverlap
	CHECK(ui::DoesRectOverlapGrid(*grid, MakeTestRect(150.0f, 100.0f, 10.0f, 10.0f)));
	// same grid cell, no overlap: the exact test decides
	CHECK_FALSE(ui::DoesRectOverlapGrid(*grid, MakeTestRect(151.0f, 100.0f, 1.0f, 1.0f)));
	CHECK_FALSE(ui::DoesRectOverlapGrid(*grid, MakeTestRect(600.0f, 300.0f, 50.0f, 50.0f)));
	// a big rectangle that contains the added one
	CHECK(ui::DoesRectOverlapGrid(*grid, GRID_AREA));
}

TEST_CASE("RectOverlapGrid agrees with a brute-force test on a dense layout")
{
	auto grid = std::make_unique<ui::RectOverlapGrid>();
	ui::InitializeRectOverlapGrid(*grid, GRID_AREA);
	ui::Rect added[64];
	u32 addedCount = 0;
	u32 seed = 12345u;
	const auto next = [&seed]()
	{
		seed = seed * 1664525u + 1013904223u; // Numerical Recipes LCG

		return static_cast<f32>(seed >> 8) / static_cast<f32>(1u << 24);
	};

	for (u32 i = 0; i < 64; ++i)
	{
		const ui::Rect query = MakeTestRect(next() * 1100.0f - 50.0f, next() * 600.0f - 50.0f, next() * 80.0f, next() * 80.0f);

		bool isExpected = false;

		for (u32 j = 0; j < addedCount; ++j)
		{
			isExpected = isExpected || ui::DoRectsOverlap(added[j], query);
		}

		CHECK(ui::DoesRectOverlapGrid(*grid, query) == isExpected);
		REQUIRE(ui::AddRectToGrid(*grid, query));
		added[addedCount++] = query;
	}
}

TEST_CASE("RectOverlapGrid reset forgets every rectangle and a full grid refuses more")
{
	auto grid = std::make_unique<ui::RectOverlapGrid>();
	ui::InitializeRectOverlapGrid(*grid, GRID_AREA);
	REQUIRE(ui::AddRectToGrid(*grid, GRID_AREA));
	CHECK(ui::DoesRectOverlapGrid(*grid, MakeTestRect(10.0f, 10.0f, 1.0f, 1.0f)));
	ui::ResetRectOverlapGrid(*grid);
	CHECK(ui::IsRectOverlapGridEmpty(*grid));
	CHECK_FALSE(ui::DoesRectOverlapGrid(*grid, MakeTestRect(10.0f, 10.0f, 1.0f, 1.0f)));

	// rectangles outside the area land in the border cells and still compare exactly
	REQUIRE(ui::AddRectToGrid(*grid, MakeTestRect(-500.0f, -500.0f, 10.0f, 10.0f)));
	CHECK(ui::DoesRectOverlapGrid(*grid, MakeTestRect(-495.0f, -495.0f, 1.0f, 1.0f)));
	CHECK_FALSE(ui::DoesRectOverlapGrid(*grid, MakeTestRect(1.0f, 1.0f, 1.0f, 1.0f)));
	ui::ResetRectOverlapGrid(*grid);

	// every rectangle covers all cells: the entries run out after RECT_GRID_MAX_ENTRIES / RECT_GRID_CELL_COUNT of them
	const u32 fitting = ui::RECT_GRID_MAX_ENTRIES / ui::RECT_GRID_CELL_COUNT;

	for (u32 i = 0; i < fitting; ++i)
	{
		REQUIRE(ui::AddRectToGrid(*grid, GRID_AREA));
	}

	CHECK_FALSE(ui::AddRectToGrid(*grid, GRID_AREA));
}

TEST_CASE("RectOverlapGrid files a non-finite rectangle without an undefined cast")
{
	constexpr f32 NOT_A_NUMBER = std::numeric_limits<f32>::quiet_NaN();
	auto grid = std::make_unique<ui::RectOverlapGrid>();
	ui::InitializeRectOverlapGrid(*grid, GRID_AREA);

	REQUIRE(ui::AddRectToGrid(*grid, MakeTestRect(NOT_A_NUMBER, NOT_A_NUMBER, 10.0f, 10.0f)));
	// a NaN rectangle overlaps nothing, as DoRectsOverlap says
	CHECK_FALSE(ui::DoesRectOverlapGrid(*grid, GRID_AREA));
	CHECK_FALSE(ui::DoesRectOverlapGrid(*grid, MakeTestRect(NOT_A_NUMBER, 0.0f, 10.0f, 10.0f)));

	REQUIRE(ui::AddRectToGrid(*grid, MakeTestRect(100.0f, 100.0f, 50.0f, 50.0f)));
	CHECK(ui::DoesRectOverlapGrid(*grid, MakeTestRect(140.0f, 140.0f, 50.0f, 50.0f)));
}

TEST_CASE("RectOverlapGrid files a rectangle whose maximum is NaN or below its minimum in a few cells, not a wrapped range")
{
	constexpr f32 NOT_A_NUMBER = std::numeric_limits<f32>::quiet_NaN();
	auto grid = std::make_unique<ui::RectOverlapGrid>();
	ui::InitializeRectOverlapGrid(*grid, GRID_AREA);

	// a finite minimum with a NaN maximum used to give an inverted cell range whose count wrapped around
	ui::Rect nanMaximum =
	{
		{ 100.0f, 100.0f },
		{ NOT_A_NUMBER, 110.0f },
	};

	REQUIRE(ui::AddRectToGrid(*grid, nanMaximum));
	CHECK(grid->m_EntryCount >= 1);
	CHECK(grid->m_EntryCount <= ui::RECT_GRID_CELLS_PER_AXIS);

	// a rectangle with its corners swapped is also filed, in the cell of its minimum
	ui::Rect swapped =
	{
		{ 200.0f, 200.0f },
		{ 100.0f, 100.0f },
	};

	const u32 entriesBeforeSwapped = grid->m_EntryCount;

	REQUIRE(ui::AddRectToGrid(*grid, swapped));
	CHECK(grid->m_EntryCount > entriesBeforeSwapped);
	CHECK(grid->m_EntryCount - entriesBeforeSwapped <= ui::RECT_GRID_CELLS_PER_AXIS);

	// the grid stays usable: it still takes rectangles up to its entry capacity and then refuses
	u32 added = 0;

	while (added < ui::RECT_GRID_MAX_RECTS && ui::AddRectToGrid(*grid, MakeTestRect(10.0f, 10.0f, 5.0f, 5.0f)))
	{
		++added;
	}

	CHECK(added > 0);
	CHECK(added <= ui::RECT_GRID_MAX_RECTS);
}
