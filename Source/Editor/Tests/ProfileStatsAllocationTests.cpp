// Source/Editor/Tests/ProfileStatsAllocationTests.cpp
// operator new calls of the per-frame profile plotting.
//
// What is tested:
//   - reflect::PlotStats, called by the editor host for render::FrameStats and ui::CanvasStats once per frame.
//   - After a warm-up it walks the series it already built and reads their numbers, so a frame must not allocate.
//   - The series tables must not grow while the same types are plotted.
//
// How it counts:
//   - Allocations that bypass operator new (Tracy's own allocator, malloc in third-party code) are not counted.
//   - It is its own executable, because it replaces the global operator new to count.
//   - Counts only, no timing.
//
// What it cannot reach:
//   - The host's timing-report mode (EditorHostFrameLoop.cpp appends samples to vectors, inside the frame loop of a window).
//   - That needs a device and a window.

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <new>
#include <string>

#include "doctest/doctest.h"

#include "Reflect/ProfileStats.h"
#include "Reflect/Registry.h"
#include "Render/Cull.h"
#include "Render/RenderReflection.h"
#include "UI/Canvas.h"
#include "UI/UIReflection.h"

namespace
{
	constexpr u32 WARM_UP_FRAMES = 16; // the first call builds the series of each type; Tracy sets itself up on the first plot
	constexpr u32 COUNTED_FRAMES = 1000;
	// operator new calls one warmed frame may make: none, the series are built and the names are stored already.
	constexpr u64 WARMED_FRAME_OPERATOR_NEW_LIMIT = 0;
	// `plot` fields of render::FrameStats (Render/Cull.h) and of ui::CanvasStats (UI/Canvas.h).
	constexpr u32 FRAME_STATS_PLOT_FIELDS = 3;
	constexpr u32 CANVAS_STATS_PLOT_FIELDS = 3;
	constexpr f32 CPU_MILLISECONDS_STEP = 0.25f;

	// Counts the global heap allocations of this test executable while m_IsCounting is set. The replaced operator new
	// below forwards to the C runtime. Atomics only keep a stray thread from tearing the numbers.
	struct HeapAllocationCounter
	{
		std::atomic<bool> m_IsCounting{ false };
		std::atomic<u64> m_Count{ 0 };
	};

	HeapAllocationCounter g_HeapCounter;

	void* CountedAllocate(std::size_t size, std::size_t alignment)
	{
		if (g_HeapCounter.m_IsCounting.load(std::memory_order_relaxed))
		{
			g_HeapCounter.m_Count.fetch_add(1, std::memory_order_relaxed);
		}

		void* memory = nullptr;
#if defined(_WIN32)
		memory = _aligned_malloc(size == 0 ? 1 : size, alignment);
#else
		memory = std::aligned_alloc(alignment, ((size == 0 ? 1 : size) + alignment - 1) / alignment * alignment);
#endif
		if (memory == nullptr)
		{
			std::abort(); // a test executable has no way to continue without memory
		}

		return memory;
	}

	void CountedFree(void* memory)
	{
#if defined(_WIN32)
		_aligned_free(memory);
#else
		std::free(memory);
#endif
	}

	template <typename Body>
	u64 CountAllocations(Body&& body)
	{
		g_HeapCounter.m_Count.store(0);
		g_HeapCounter.m_IsCounting.store(true);
		body();
		g_HeapCounter.m_IsCounting.store(false);

		return g_HeapCounter.m_Count.load();
	}
} // namespace

// Replacement global allocation functions (the whole test executable): count, then allocate. The default alignment goes through
// the same path so one release function matches every form.
void* operator new(std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new[](std::size_t size)
{
	return CountedAllocate(size, alignof(std::max_align_t));
}

void* operator new(std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
	return CountedAllocate(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete(void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept
{
	CountedFree(memory);
}

TEST_CASE("PlottingFrameStatsForAThousandFramesAllocatesNothingAfterWarmUp")
{
	reflect::Registry registry = reflect::MakeRegistry();
	render::RegisterRenderReflection(registry);
	ui::RegisterUIReflection(registry);
	std::string errors;
	REQUIRE(reflect::FinalizeRegistry(registry, &errors));
	const reflect::TypeInfo* frameStatsType = reflect::FindType(registry, "render::FrameStats");
	const reflect::TypeInfo* canvasStatsType = reflect::FindType(registry, "ui::CanvasStats");
	REQUIRE(frameStatsType != nullptr);
	REQUIRE(canvasStatsType != nullptr);

	reflect::PlotNames names;
	render::FrameStats frameStats;
	ui::CanvasStats canvasStats;
	u64 most = 0;
	u64 total = 0;
	std::size_t namesAfterWarmUp = 0;
	std::size_t seriesAfterWarmUp = 0;
	bool areSeriesComplete = true;

	for (u32 frame = 0; frame < WARM_UP_FRAMES + COUNTED_FRAMES; ++frame)
	{
		// the values change every frame, as the statistics of a running scene do
		frameStats.m_DrawCalls = frame;
		frameStats.m_CpuMs = CPU_MILLISECONDS_STEP * static_cast<f32>(frame);
		canvasStats.m_VisibleNodeCount = frame;
		u32 plottedCount = 0;
		const u64 count = CountAllocations
		(
			[&]
			{
				plottedCount = reflect::PlotStats(names, *frameStatsType, &frameStats) +
					reflect::PlotStats(names, *canvasStatsType, &canvasStats);
			}
		);

		areSeriesComplete = areSeriesComplete && plottedCount == FRAME_STATS_PLOT_FIELDS + CANVAS_STATS_PLOT_FIELDS;

		if (frame + 1 == WARM_UP_FRAMES)
		{
			namesAfterWarmUp = names.m_Names.size();
			seriesAfterWarmUp = names.m_Series.size();
		}

		if (frame >= WARM_UP_FRAMES)
		{
			most = count > most ? count : most;
			total += count;
		}
	}

	MESSAGE
	(
		"PlotStats of FrameStats and CanvasStats, ",
		COUNTED_FRAMES,
		" frames after warm-up: ",
		total,
		" operator new in all, ",
		most,
		" in the worst frame"
	);

	CHECK(areSeriesComplete);
	CHECK(namesAfterWarmUp == FRAME_STATS_PLOT_FIELDS + CANVAS_STATS_PLOT_FIELDS);
	CHECK(names.m_Names.size() == namesAfterWarmUp);
	CHECK(names.m_Series.size() == seriesAfterWarmUp);
	CHECK(most <= WARMED_FRAME_OPERATOR_NEW_LIMIT);
}
