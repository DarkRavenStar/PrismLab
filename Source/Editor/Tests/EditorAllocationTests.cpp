// Source/Editor/Tests/EditorAllocationTests.cpp
// operator new calls of the editor work that runs on every frame of a drag: the material recompile of a value edit
// (MaterialDocument::SetSocketValue and Update) and the outliner inspector's read of the active node (scene::FindNodeRecord).
// Allocations that bypass operator new (the scratch arena, malloc in third-party code) are not counted.
// Its own executable, because it replaces the global operator new to count. Counts only, no timing.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>

#include "doctest/doctest.h"

#include "Editor/MaterialDocument.h"
#include "Scene/Scene.h"

namespace
{
	constexpr u32 WARM_UP_FRAMES = 4; // the reused buffers reach their size
	constexpr u32 COUNTED_FRAMES = 3;
	// operator new calls a warmed recompile still made in the msvc Debug build (2026-12-19, after the IR swap and the validation
	// message stopped building temporaries; 13 before): their source is not traced yet (Unverified).
	constexpr u64 UNTRACED_RECOMPILE_ALLOCATIONS = 2;
	// Regression guard: a recompile of the pbr_error scene in the msvc Debug build on 2026-12-19 (132 before the fixes).
	constexpr u64 DIAGNOSTICS_RECOMPILE_OPERATOR_NEW_LIMIT = 14;
	constexpr f32 DRAG_START_VALUE = 0.25f;
	constexpr f32 DRAG_STEP_VALUE = 0.01f;
	constexpr u32 DRAG_VALUE_COUNT = 2;
	// longer than the small-string buffer of every standard library (15 characters on MSVC, 22 on libc++)
	constexpr const char* LONG_NODE_NAME = "a node name long enough to live on the heap";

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
			throw std::bad_alloc();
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

	// A warmed recompile: each frame writes a value on input socket 0 (not counted) and recompiles (counted). The values
	// alternate between DRAG_VALUE_COUNT, so the node thumbnail cache (one picture per distinct result, up to
	// THUMBNAIL_CACHE_LIMIT, MaterialDocument.cpp) already holds every result. Returns the most operator new calls of one
	// counted recompile.
	u64 CountWarmedRecompile(editor::IDocument& document)
	{
		document.Update();
		u64 most = 0;

		for (u32 frame = 0; frame < WARM_UP_FRAMES + COUNTED_FRAMES; ++frame)
		{
			const f32 step = static_cast<f32>(frame % DRAG_VALUE_COUNT);
			const u32 revisionBefore = document.Revision();
			document.SetSocketValue(0, DRAG_START_VALUE + DRAG_STEP_VALUE * step);

			if (frame >= WARM_UP_FRAMES)
			{
				// without an edit Update returns at once and the count would be zero for the wrong reason
				REQUIRE(document.Revision() != revisionBefore);
			}

			const u64 count = CountAllocations
			(
				[&]
				{
					document.Update();
				}
			);

			most = frame < WARM_UP_FRAMES ? most : std::max(most, count);
		}

		return most;
	}

	// A real drag: every frame writes a value not seen before and recompiles, both counted, so the edit and the thumbnail
	// cache growth are in the count. Returns the most operator new calls of one counted frame.
	u64 CountDragFrames(editor::IDocument& document)
	{
		document.Update();
		u64 most = 0;

		for (u32 frame = 0; frame < WARM_UP_FRAMES + COUNTED_FRAMES; ++frame)
		{
			const f32 value = DRAG_START_VALUE + DRAG_STEP_VALUE * static_cast<f32>(frame + 1);
			const u32 revisionBefore = document.Revision();
			const u64 count = CountAllocations
			(
				[&]
				{
					document.SetSocketValue(0, value);
					document.Update();
				}
			);

			REQUIRE(document.Revision() != revisionBefore);
			most = frame < WARM_UP_FRAMES ? most : std::max(most, count);
		}

		return most;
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

TEST_CASE("MaterialWarmedRecompileAlmostCallsNoOperatorNew")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const std::unique_ptr<editor::IDocument> document = editor::MakeMaterialScene("pbr");
	REQUIRE(document != nullptr);
	const u64 count = CountWarmedRecompile(*document);
	REQUIRE(document->Material()->m_IsOk);
	MESSAGE("MaterialDocument::Update, warmed recompile (pbr scene): ", count, " operator new");
	CHECK(count <= UNTRACED_RECOMPILE_ALLOCATIONS);
}

// Reported, not bounded: the thumbnail cache grows with every new value until THUMBNAIL_CACHE_LIMIT, so the count depends
// on how far the drag has gone.
TEST_CASE("MaterialValueDragFrameCountsItsOperatorNew")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const std::unique_ptr<editor::IDocument> document = editor::MakeMaterialScene("pbr");
	REQUIRE(document != nullptr);
	const u64 count = CountDragFrames(*document);
	REQUIRE(document->Material()->m_IsOk);
	MESSAGE("SetSocketValue+Update of a drag frame with a new value (pbr scene): ", count, " operator new");
}

// The scene whose output is not linked: every recompile reports its diagnostics again.
TEST_CASE("MaterialRecompileWithDiagnosticsCountsItsAllocations")
{
	REQUIRE(editor::IsMaterialSceneAvailable());
	const std::unique_ptr<editor::IDocument> document = editor::MakeMaterialScene("pbr_error");
	REQUIRE(document != nullptr);
	const u64 count = CountWarmedRecompile(*document);
	REQUIRE(!document->Material()->m_IsOk);
	const u32 errorCount = document->Material()->m_ErrorCount;
	MESSAGE("MaterialDocument::Update with ", errorCount, " diagnostics (pbr_error scene): ", count, " operator new");
	CHECK(count <= DIAGNOSTICS_RECOMPILE_OPERATOR_NEW_LIMIT);
}

TEST_CASE("NodeRecordReadOfALongNameDoesNotAllocate")
{
	scene::SceneTables scene;
	const scene::NodeHandle node = scene::CreateNode(scene, { .m_Name = LONG_NODE_NAME });
	scene::NodeRecord record;
	u64 most = 0;
	bool isFound = true;

	for (u32 frame = 0; frame < WARM_UP_FRAMES + COUNTED_FRAMES; ++frame)
	{
		const u64 count = CountAllocations
		(
			[&]
			{
				isFound = scene::FindNodeRecord(scene, node, record) && isFound;
			}
		);

		most = frame < WARM_UP_FRAMES ? most : std::max(most, count);
	}

	CHECK(isFound);
	CHECK(record.m_Name == LONG_NODE_NAME);
	MESSAGE("scene::FindNodeRecord into a reused record: ", most, " operator new per frame");
	CHECK(most == 0);
}
