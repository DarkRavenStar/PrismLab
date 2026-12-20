// Source/Editor/Tests/MemorySoakTests.cpp
// A memory soak: 10,000 frames of graph edits (add, move, wrap in a frame, undo, redo) and the per-frame view build, all
// through one AllocationTracker. A document is closed and a new one opened every 500 frames, as a person does; the undo tree of
// an open document keeps every branch by design (bounded by its byte limit), so its arrays grow slowly while it is open.
// What must hold: after a warm-up the number of live blocks inside a document stays exactly flat (a block leaked per frame would
// add hundreds), and closing a document returns every byte (no leaked block, no broken guard). Runs in about a second.

#include <vector>

#include "doctest/doctest.h"

#include "Core/TrackingAllocator.h"
#include "Editor/GraphDocument.h"
#include "UI/Canvas.h"
#include "Undo/UndoHistory.h"

namespace
{
	constexpr u32 SOAK_FRAME_COUNT = 10000;
	// A document is closed and a new one opened after this many frames.
	constexpr u32 SOAK_FRAMES_PER_DOCUMENT = 500;
	// frames before the live blocks are counted: the pools and vectors have grown to what one frame needs
	constexpr u32 SOAK_WARMUP_FRAMES = 100;
	constexpr u32 NODE_TYPE = 0;
	constexpr f32 NODE_SPACING = 40.0f;
	// bytes of guard before and after every block; the guards are scanned while the blocks are live
	constexpr u32 SOAK_GUARD_BYTES = 16;
	// frames between two guard scans of the live blocks
	constexpr u32 SOAK_GUARD_CHECK_INTERVAL = 50;

	// One frame of editing: every edit is undone before the frame ends, so a frame leaves the document as it found it.
	void EditFrame(editor::GraphDocument& document, u32 frame)
	{
		const f32 x = static_cast<f32>(frame % 16) * NODE_SPACING;
		const u32 first = document.AddNode(NODE_TYPE, { .x = x, .y = 0.0f });
		const u32 second = document.AddNode(NODE_TYPE, { .x = x, .y = NODE_SPACING });
		REQUIRE(first != ui::INVALID_INDEX);
		REQUIRE(second != ui::INVALID_INDEX);
		document.MoveSelection(std::vector<u32>{ first, second }, std::vector<u32>{}, { .x = 3.0f, .y = 2.0f });

		document.EndCoalescing();
		CHECK(!document.View().m_Nodes.empty());

		if (frame % 4 == 0)
		{
			ui::SelectionBitset selected;
			selected.Resize(second + 1);
			selected.Set(first);
			selected.Set(second);
			document.WrapInFrame(selected, "soak");
		}

		while (document.CanUndo())
		{
			REQUIRE(document.Undo());
		}

		// the per-frame view build, as the canvas does it each frame
		MARK_UNUSED(document.View());

		if (frame % 2 == 0 && document.CanRedo())
		{
			REQUIRE(document.Redo());
			REQUIRE(document.Undo());
		}
	}
} // namespace

TEST_CASE("MemorySoakTenThousandEditFramesLeaveNoBlockBehind")
{
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "soak",
		.m_GuardSize = SOAK_GUARD_BYTES,
	};

	u32 totalFrames = 0;

	while (totalFrames < SOAK_FRAME_COUNT)
	{
		{
			editor::GraphDocument document("soak", nullptr, nullptr, core::TrackingAllocator(tracker));

			core::AllocationStats afterWarmup;

			for (u32 frame = 0; frame < SOAK_FRAMES_PER_DOCUMENT; ++frame, ++totalFrames)
			{
				EditFrame(document, frame);

				if (frame % SOAK_GUARD_CHECK_INTERVAL == 0)
				{
					CHECK(core::CheckGuards(tracker) == 0);
				}

				if (frame + 1 == SOAK_WARMUP_FRAMES)
				{
					afterWarmup = core::GetAllocationStats(tracker);
				}
			}

			const core::AllocationStats end = core::GetAllocationStats(tracker);
			CHECK(end.m_AllocationCount != 0); // the soak really went through the tracker
			CHECK(end.m_LiveCount == afterWarmup.m_LiveCount);
			CHECK(core::CheckGuards(tracker) == 0);

			// the undo tree stays inside its limits: no unbounded growth of steps or payload bytes
			const undo::UndoHistory* history = document.History();
			REQUIRE(history != nullptr);
			CHECK(undo::StepCount(*history) <= undo::DEFAULT_STEP_LIMIT + 1);
			CHECK(history->m_Bytes.size() <= undo::DEFAULT_BYTE_LIMIT);
		}

		// closing the document returns every byte
		CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
		CHECK(core::ReportLeaks(tracker) == 0);
	}

	CHECK(totalFrames == SOAK_FRAME_COUNT);
	CHECK(core::CheckGuards(tracker) == 0);
	CHECK(core::GetAllocationStats(tracker).m_GuardFailureCount == 0);
}

TEST_CASE("MemorySoakTrackerSeesAnIntentionalLeak")
{
	core::AllocationTracker tracker
	{
		.m_Parent = core::HeapAllocator(),
		.m_Name = "leak",
		.m_GuardSize = SOAK_GUARD_BYTES,
	};

	const core::Allocator allocator = core::TrackingAllocator(tracker);
	void* leaked = core::Allocate(allocator, 64, alignof(u64));
	REQUIRE(leaked != nullptr);

	CHECK(core::GetAllocationStats(tracker).m_LiveBytes > 0);
	CHECK(core::ReportLeaks(tracker, false) == 1);

	core::Free(allocator, leaked, 64, alignof(u64));
	CHECK(core::GetAllocationStats(tracker).m_LiveBytes == 0);
}
