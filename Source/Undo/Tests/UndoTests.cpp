// Source/Undo/Tests/UndoTests.cpp
// The undo tree without a window.
//
// Covered:
//   - Branches are kept, Redo follows the branch you came from, jumps across branches.
//   - Earlier / Later by creation order, time jumps, coalescing, cancel, dropped drags, the saved state.
//   - Reflected round trips (every field kind), rows diffs, the history panel rows.
//   - The release hook, pruning, and the saved form (UndoFile.h).

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "doctest/doctest.h"

#include "UndoTestTypes.h"

#include "Core/Hash.h"
#include "Core/VirtualMemory.h"
#include "Reflect/Registry.h"
#include "Undo/HistoryRows.h"
#include "Undo/UndoFile.h"
#include "Undo/UndoHistory.h"
#include "Undo/UndoReflect.h"
#include "Undo/UndoRows.h"

REFLECT_DECLARE_MODULE(EngineUndoTests);

namespace
{
	// The data the navigation tests edit: one integer, so the state after any jump is easy to check.
	struct Counter
	{
		i32 m_Value = 0;
	};

	u32 g_ReleasedCount = 0;

	void CountRelease(void*, const undo::UndoHistory&, const undo::UndoChange&)
	{
		++g_ReleasedCount;
	}

	const undo::ChangeDomain COUNTED_FIELDS =
	{
		.m_Name = "counted fields",
		.m_Release = &CountRelease,
	};

	// Sets the counter as one undo step, recording the old and new bytes as a byte patch of `domain`.
	void SetValue
	(
		undo::UndoHistory& history,
		Counter& counter,
		i32 value,
		const char* label,
		u64 coalesceKey = undo::NO_COALESCE_KEY,
		const undo::ChangeDomain* domain = &undo::OBJECT_FIELDS
	)
	{
		undo::BeginStep(history, label, coalesceKey);
		undo::ChangeDesc desc;
		desc.m_Domain = domain;
		desc.m_Offset = offsetof(Counter, m_Value);
		desc.m_Path = "m_Value";
		const i32 oldValue = counter.m_Value;
		counter.m_Value = value;
		undo::RecordChange
		(
			history,
			desc,
			{ reinterpret_cast<const u8*>(&oldValue), sizeof(i32) },
			{ reinterpret_cast<const u8*>(&value), sizeof(i32) }
		);

		undo::EndStep(history);
	}

	const reflect::Registry& TestRegistry()
	{
		static reflect::Registry registry = []
		{
			reflect::Registry newRegistry = reflect::MakeRegistry();
			REFLECT_MODULE_FUNCTION(EngineUndoTests)(newRegistry);
			std::string errors;
			reflect::FinalizeRegistry(newRegistry, &errors);

			return newRegistry;
		}();

		return registry;
	}

	const reflect::TypeInfo& MaterialType()
	{
		return *reflect::FindType(TestRegistry(), "undo_test::Material");
	}

	bool SameMaterial(const undo_test::Material& a, const undo_test::Material& b)
	{
		return a.m_Roughness == b.m_Roughness &&
			a.m_IsVisible == b.m_IsVisible &&
			a.m_Blend == b.m_Blend &&
			a.m_Base.r == b.m_Base.r &&
			a.m_Base.g == b.m_Base.g &&
			a.m_Base.b == b.m_Base.b &&
			std::memcmp(a.m_Weights, b.m_Weights, sizeof(a.m_Weights)) == 0 &&
			a.m_Name == b.m_Name &&
			a.m_Layers == b.m_Layers;
	}

	// Builds the tree of the picture in UndoHistory.h: 0 -> 1 -> 2 -> 3, undo 3, then 2 -> 4.
	void BuildBranchedHistory(undo::UndoHistory& history, Counter& counter, std::span<const undo::DomainBinding> bindings)
	{
		SetValue(history, counter, 10, "Add node");
		SetValue(history, counter, 20, "Move");
		SetValue(history, counter, 30, "Edit Roughness");
		undo::Undo(history, bindings);
		SetValue(history, counter, 40, "Connect");
	}

	// What one SetValue step adds to HistoryBytes: its row, its change and the old and new value.
	constexpr u64 VALUE_STEP_BYTES = sizeof(undo::UndoStep) + sizeof(undo::UndoChange) + 2 * sizeof(i32);

	// HistoryBytes of a root and `stepCount` SetValue steps.
	constexpr u64 ValueHistoryBytes(u32 stepCount)
	{
		return sizeof(undo::UndoStep) + stepCount * VALUE_STEP_BYTES;
	}

	// A row recorded as bytes (undo::RecordRowsDiff): a drag over it changes other bytes of it in each frame.
	struct DragRow
	{
		u8 m_Bytes[16] = {};
	};

	constexpr u64 ROW_DRAG_KEY = 5;

	undo::UndoError ApplyDragRowChange
	(
		void* context,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		return undo::ApplyRowsChange(*static_cast<std::vector<DragRow>*>(context), history, change, direction);
	}

	const undo::ChangeDomain DRAG_ROWS =
	{
		.m_Name = "dragged rows",
		.m_Apply = &ApplyDragRowChange,
	};

	// A small fixed random sequence, the same on every platform.
	u32 NextRandom(u32& state)
	{
		state = state * 1664525u + 1013904223u;

		return state >> 16;
	}

	// One frame of a drag: overwrites a random byte range of the row and records the difference.
	void DragRandomBytes(undo::UndoHistory& history, std::vector<DragRow>& rows, u32& random)
	{
		const u32 first = NextRandom(random) % sizeof(DragRow);
		const u32 size = 1 + NextRandom(random) % (static_cast<u32>(sizeof(DragRow)) - first);
		const u32 value = NextRandom(random);
		const std::vector<DragRow> before = rows;

		for (u32 i = first; i < first + size; ++i)
		{
			rows[0].m_Bytes[i] = static_cast<u8>(value + i);
		}

		undo::RecordRowsDiff(history, &DRAG_ROWS, 0, "rows", std::span<const DragRow>(before), std::span<const DragRow>(rows));
	}

	// `frameCount` frames of one coalesced drag, each its own edit as a widget makes them.
	void DragRandomly(undo::UndoHistory& history, std::vector<DragRow>& rows, u32& random, u32 frameCount)
	{
		for (u32 frame = 0; frame < frameCount; ++frame)
		{
			undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
			DragRandomBytes(history, rows, random);
			undo::EndStep(history);
		}
	}

	bool SameRow(const DragRow& a, const DragRow& b)
	{
		return std::memcmp(a.m_Bytes, b.m_Bytes, sizeof(a.m_Bytes)) == 0;
	}

	bool SameTable(const std::vector<DragRow>& a, const std::vector<DragRow>& b)
	{
		return a.size() == b.size() &&
			std::memcmp(a.data(), b.data(), a.size() * sizeof(DragRow)) == 0;
	}

	// Overlapping patches of one drag: patch k writes OVERLAP_PATCH_BYTES bytes from byte k, so each reaches one byte past the
	// one before it and is recorded as one patch over everything it touches.
	constexpr u32 OVERLAP_PATCH_BYTES = 8;
	constexpr u32 LARGEST_OVERLAP_PATCH_COUNT = 1000;
	constexpr u64 OVERLAP_DRAG_KEY = 11;
	constexpr u32 NONZERO_BYTE_VALUE_COUNT = 255; // the values 1 to 255: a written byte always differs from the zero start

	struct OverlapBuffer
	{
		u8 m_Bytes[LARGEST_OVERLAP_PATCH_COUNT + OVERLAP_PATCH_BYTES] = {};
	};

	// One frame of the drag: writes `value` over bytes [first, first + OVERLAP_PATCH_BYTES) and records that patch.
	void WriteOverlapPatch(undo::UndoHistory& history, OverlapBuffer& buffer, u32 first, u8 value)
	{
		undo::BeginStep(history, "Drag", OVERLAP_DRAG_KEY);
		undo::ChangeDesc desc;
		desc.m_Domain = &undo::OBJECT_FIELDS;
		desc.m_Offset = static_cast<u32>(offsetof(OverlapBuffer, m_Bytes)) + first;
		desc.m_Path = "m_Bytes";
		u8 before[OVERLAP_PATCH_BYTES];
		std::memcpy(before, buffer.m_Bytes + first, OVERLAP_PATCH_BYTES);
		std::memset(buffer.m_Bytes + first, value, OVERLAP_PATCH_BYTES);
		undo::RecordChange(history, desc, { before, OVERLAP_PATCH_BYTES }, { buffer.m_Bytes + first, OVERLAP_PATCH_BYTES });

		undo::EndStep(history);
	}

	// `count` frames that each write a non-zero value one byte further along.
	void WriteOverlapPatches(undo::UndoHistory& history, OverlapBuffer& buffer, u32 count)
	{
		for (u32 k = 0; k < count; ++k)
		{
			WriteOverlapPatch(history, buffer, k, static_cast<u8>(k % NONZERO_BYTE_VALUE_COUNT + 1));
		}
	}

	// Sets the first byte of the first row and records the difference as a change of operation `op`.
	void SetFirstByte(undo::UndoHistory& history, std::vector<DragRow>& rows, u16 op, u8 value)
	{
		const DragRow before = rows[0];
		rows[0].m_Bytes[0] = value;
		undo::RecordRowDiff(history, &DRAG_ROWS, op, 0, "rows[0]", before, rows[0]);
	}

	// One frame of a coalesced drag that leaves the table as `next`.
	void DragTable(undo::UndoHistory& history, std::vector<DragRow>& rows, const std::vector<DragRow>& next)
	{
		undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
		undo::RecordRowsDiff(history, &DRAG_ROWS, 0, "rows", std::span<const DragRow>(rows), std::span<const DragRow>(next));

		undo::EndStep(history);
		rows = next;
	}

	// Writes the checksum of a damaged file again, so the reader reaches the check meant for the damage.
	void SealUndoFile(std::vector<u8>& file)
	{
		const std::size_t bodyBytes = file.size() - undo::UNDO_FILE_CHECKSUM_BYTES;
		const u64 checksum = core::HashBytes64(file.data(), bodyBytes);
		std::memcpy(file.data() + bodyBytes, &checksum, sizeof(checksum));
	}

	// Bytes of an undo file before the domain table: magic, version, document hash and eight u32 counts and states.
	constexpr std::size_t FILE_HEADER_BYTES = 4 + 4 + 8 + 4 * 8;

	constexpr std::size_t HALF_OF_THE_LIMIT = 0x40000000; // old and new side together make 2 GiB, and the guard doubles that

	// Reserved address space that nothing ever reads or writes (a heap allocation would be filled by a debug runtime, and
	// committing 1 GiB does not fit the 1 GB per-process commit cap every test runs under in Tools/Check.py, so the test would
	// never run there). Only the guard's size arithmetic sees the span. Released on every way out, a failed REQUIRE included.
	struct HugeMemory
	{
		void* m_Bytes = nullptr;

		HugeMemory()
		{
			m_Bytes = core::ReserveVirtualMemory(HALF_OF_THE_LIMIT);
		}

		HugeMemory(const HugeMemory&) = delete;
		HugeMemory& operator=(const HugeMemory&) = delete;

		~HugeMemory()
		{
			if (m_Bytes != nullptr)
			{
				core::ReleaseVirtualMemory(m_Bytes, HALF_OF_THE_LIMIT);
			}
		}
	};
} // namespace

TEST_CASE("UndoAfterEditKeepsTheOldBranch")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	CHECK(undo::StepCount(history) == 5); // root + 4 steps: nothing was thrown away
	CHECK((history.m_Current == 4 && counter.m_Value == 40));
	CHECK((history.m_Steps[4].m_Parent == 2 && history.m_Steps[3].m_Parent == 2));
	CHECK(undo::ChildCount(history, 2) == 2);
	CHECK((history.m_Steps[2].m_FirstChild == 4 && history.m_Steps[4].m_NextSibling == 3));
	CHECK(!undo::CanRedo(history));
	CHECK(std::strcmp(undo::UndoLabel(history), "Connect") == 0);
}

TEST_CASE("RedoFollowsTheBranchYouCameFrom")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 20);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 40); // the newer branch, the one just undone
	// Visit the old branch, come back up: Redo now goes down the old branch.
	REQUIRE(undo::JumpToStep(history, bindings, 3) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 30);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK((counter.m_Value == 30 && history.m_Current == 3));
	// SelectRedoChild switches the branch without moving.
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(undo::SelectRedoChild(history, 2, 4) == undo::UndoError::NONE);
	CHECK(std::strcmp(undo::RedoLabel(history), "Connect") == 0);
	CHECK(undo::SelectRedoChild(history, 2, 1) == undo::UndoError::NO_SUCH_STEP);
}

TEST_CASE("ADroppedStepLeavesTheRedoBranchAsItWas")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	// Leave Redo at state 2 pointing at the older branch (step 3), not the newest one.
	REQUIRE(undo::JumpToStep(history, bindings, 3) == undo::UndoError::NONE);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	// An edit that records nothing, and one that is cancelled, make no step and change no branch.
	undo::BeginStep(history, "Nothing");
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	CHECK(history.m_Steps[2].m_RedoChild == 3);
	undo::BeginStep(history, "Cancelled");
	REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
	CHECK(history.m_Steps[2].m_RedoChild == 3);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK((history.m_Current == 3 && counter.m_Value == 30));
}

TEST_CASE("AJumpWhoseRedoFailsKeepsTheBranchTheStepPointedDown")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	REQUIRE((history.m_Current == 2 && history.m_Steps[2].m_RedoChild == 4));
	// A binding that holds no bytes refuses every write, so the redo down to step 3 fails.
	undo::DomainBinding refusing = bindings[0];
	refusing.m_ObjectSize = 0;

	CHECK(undo::JumpToStep(history, { &refusing, 1 }, 3) == undo::UndoError::APPLY_FAILED);
	CHECK(history.m_Current == 2);
	CHECK(counter.m_Value == 20);
	CHECK(history.m_Steps[2].m_RedoChild == 4); // not 3: the redo to 3 did not happen
	CHECK(undo::JumpToStep(history, bindings, 3) == undo::UndoError::NONE);
	CHECK((history.m_Current == 3 && counter.m_Value == 30));
}

TEST_CASE("JumpAcrossBranchesEqualsReplaying")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	const i32 expected[] = { 0, 10, 20, 30, 40 };
	const u32 order[] = { 3, 0, 4, 1, 3, 4, 2 };

	for (u32 step : order)
	{
		REQUIRE(undo::JumpToStep(history, bindings, step) == undo::UndoError::NONE);
		CHECK((history.m_Current == step && counter.m_Value == expected[step]));
	}

	CHECK(undo::JumpToStep(history, bindings, 9) == undo::UndoError::NO_SUCH_STEP);
	CHECK(undo::CommonAncestor(history, 3, 4) == 2);
}

TEST_CASE("EarlierAndLaterWalkCreationOrder")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	// g-: 4 -> 3, another branch
	REQUIRE(undo::Earlier(history, bindings, 1) == undo::UndoError::NONE);

	CHECK((history.m_Current == 3 && counter.m_Value == 30));
	REQUIRE(undo::Earlier(history, bindings, 10) == undo::UndoError::NONE);
	CHECK((history.m_Current == 0 && counter.m_Value == 0));
	CHECK(undo::Earlier(history, bindings, 1) == undo::UndoError::NOTHING_TO_UNDO);
	REQUIRE(undo::Later(history, bindings, 2) == undo::UndoError::NONE);
	CHECK((history.m_Current == 2 && counter.m_Value == 20));
	REQUIRE(undo::Later(history, bindings, 10) == undo::UndoError::NONE);
	CHECK((history.m_Current == 4 && counter.m_Value == 40));
	CHECK(undo::Later(history, bindings, 1) == undo::UndoError::NOTHING_TO_REDO);
}

TEST_CASE("JumpToTimeFindsTheNewestStepAtThatTime")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	// The rows are plain data: give the steps known times (seconds apart) instead of waiting.
	const u64 times[] = { 0, 1000, 2000, 3000, 4000 };

	for (u32 i = 0; i < 5; ++i)
	{
		history.m_Steps[i].m_TimeMs = times[i];
	}

	REQUIRE(undo::JumpToTime(history, bindings, 2500) == undo::UndoError::NONE);
	CHECK(history.m_Current == 2);
	REQUIRE(undo::JumpToTime(history, bindings, 0) == undo::UndoError::NONE);
	CHECK((history.m_Current == 0 && counter.m_Value == 0));
	REQUIRE(undo::JumpToTime(history, bindings, 99999) == undo::UndoError::NONE);
	CHECK(history.m_Current == 4);
}

TEST_CASE("TimeAgoStopsAtTheStartOfAYoungHistory")
{
	undo::UndoHistory history = undo::CreateHistory();
	CHECK(undo::TimeAgoMs(history, ~u64{ 0 }) == 0);
	history.m_StartTicks -= 20000; // as if made twenty seconds ago
	CHECK(undo::TimeAgoMs(history, 10000) >= 10000);
	CHECK(undo::TimeAgoMs(history, 10000) <= undo::NowMs(history));
}

TEST_CASE("CoalescingMergesOneDragIntoOneStep")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	constexpr u64 DRAG_KEY = 7;

	for (i32 value = 1; value <= 50; ++value)
	{
		SetValue(history, counter, value, "Drag", DRAG_KEY);
	}

	CHECK((undo::StepCount(history) == 2 && history.m_Changes.size() == 1));
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 0);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 50);
	// After a navigation the same key starts a new step; so it does after EndCoalescing (mouse release).
	SetValue(history, counter, 60, "Drag", DRAG_KEY);
	CHECK(undo::StepCount(history) == 3);
	SetValue(history, counter, 65, "Drag", DRAG_KEY);
	CHECK(undo::StepCount(history) == 3);
	undo::EndCoalescing(history);
	SetValue(history, counter, 70, "Drag", DRAG_KEY);
	CHECK(undo::StepCount(history) == 4);
	// The saved state is never reopened.
	undo::MarkSaved(history);
	SetValue(history, counter, 80, "Drag", DRAG_KEY);
	CHECK((undo::StepCount(history) == 5 && undo::IsModified(history)));
}

TEST_CASE("SavingDuringAnEmptyStepKeepsTheParentSaved")
{
	undo::UndoHistory history = undo::CreateHistory();
	undo::BeginStep(history, "Empty");
	undo::MarkSaved(history);
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	CHECK_FALSE(undo::IsModified(history));
}

TEST_CASE("CoalescingTakesNewBytesOfAnotherSize")
{
	undo::UndoHistory history = undo::CreateHistory();
	undo_test::Material material;
	const undo::DomainBinding bindings[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, material, &MaterialType()),
	};

	const reflect::FieldInfo* name = reflect::FindField(MaterialType(), "m_Name");
	REQUIRE(name != nullptr);
	constexpr u64 TYPING_KEY = 3;

	for (const char* text : { "c", "co", "cop", "copp" })
	{
		const std::string before = material.m_Name;
		material.m_Name = text;
		undo::BeginStep(history, "Rename", TYPING_KEY);
		undo::RecordFieldChange(history, &undo::OBJECT_FIELDS, {}, *name, name->m_Offset, &before, &material.m_Name);

		undo::EndStep(history);
	}

	CHECK((undo::StepCount(history) == 2 && history.m_Changes.size() == 1));
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(material.m_Name == "copper");
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(material.m_Name == "copp");
}

TEST_CASE("CoalescedRowDragUndoesToTheRowBeforeIt")
{
	u32 random = 1;

	for (u32 drag = 0; drag < 200; ++drag)
	{
		CAPTURE(drag);
		undo::UndoHistory history = undo::CreateHistory();
		std::vector<DragRow> rows(1);
		const undo::DomainBinding bindings[] =
		{
			{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
		};

		const DragRow start = rows[0];
		DragRandomly(history, rows, random, 2 + drag % 12);
		const DragRow end = rows[0];
		REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
		CHECK(SameRow(rows[0], start));
		CHECK(!undo::CanUndo(history));
		REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
		CHECK(SameRow(rows[0], end));
	}
}

TEST_CASE("CancellingAfterOverlappingPatchesOfOneEditKeepsThem")
{
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<DragRow> rows(1);
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
	};

	const auto fill = [&](u32 first, u32 end, u8 value)
	{
		const std::vector<DragRow> before = rows;
		std::memset(rows[0].m_Bytes + first, value, end - first);
		undo::RecordRowsDiff(history, &DRAG_ROWS, 0, "rows", std::span<const DragRow>(before), std::span<const DragRow>(rows));
	};

	// The first edit leaves two patches that overlap in bytes 4 to 7; the second writes only into the older one.
	undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
	fill(0, 8, 1);
	fill(4, 12, 2);
	undo::EndStep(history);
	const DragRow kept = rows[0];
	undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
	fill(0, 4, 3);
	REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
	CHECK(SameRow(rows[0], kept));
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameRow(rows[0], DragRow{}));
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameRow(rows[0], kept));
}

TEST_CASE("CancellingAReopenedRowDragKeepsTheEarlierFrames")
{
	u32 random = 2;

	for (u32 drag = 0; drag < 200; ++drag)
	{
		CAPTURE(drag);
		undo::UndoHistory history = undo::CreateHistory();
		std::vector<DragRow> rows(1);
		const undo::DomainBinding bindings[] =
		{
			{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
		};

		const DragRow start = rows[0];
		DragRandomly(history, rows, random, 1 + drag % 7);
		const DragRow kept = rows[0];
		undo::BeginStep(history, "Drag", ROW_DRAG_KEY);

		for (u32 frame = 0; frame < 1 + drag % 5; ++frame)
		{
			DragRandomBytes(history, rows, random);
		}

		REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
		CHECK(SameRow(rows[0], kept));
		REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
		CHECK(SameRow(rows[0], start));
		REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
		CHECK(SameRow(rows[0], kept));
	}
}

TEST_CASE("CancellingAReopenedStepPutsItsMergedChangesBack")
{
	undo::UndoHistory history = undo::CreateHistory();
	undo_test::Material material;
	const undo::DomainBinding bindings[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, material, &MaterialType()),
	};

	const reflect::FieldInfo* name = reflect::FindField(MaterialType(), "m_Name");
	const reflect::FieldInfo* roughness = reflect::FindField(MaterialType(), "m_Roughness");
	REQUIRE((name != nullptr && roughness != nullptr));
	constexpr u64 EDIT_KEY = 9;
	const auto rename = [&](const char* text)
	{
		const std::string before = material.m_Name;
		material.m_Name = text;
		undo::RecordFieldChange(history, &undo::OBJECT_FIELDS, {}, *name, name->m_Offset, &before, &material.m_Name);
	};

	undo::BeginStep(history, "Edit", EDIT_KEY);
	rename("brass");
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	const std::size_t byteCount = history.m_Bytes.size();

	// The reopened edit appends a change of another field, then writes over the older one: same length, then longer.
	undo::BeginStep(history, "Edit", EDIT_KEY);
	const f32 oldRoughness = material.m_Roughness;
	material.m_Roughness = 0.25f;
	undo::RecordFieldChange
	(
		history,
		&undo::OBJECT_FIELDS,
		{},
		*roughness,
		roughness->m_Offset,
		&oldRoughness,
		&material.m_Roughness
	);

	rename("steel");
	rename("polished steel");
	REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);

	CHECK((material.m_Name == "brass" && material.m_Roughness == oldRoughness));
	REQUIRE((history.m_Changes.size() == 1 && history.m_Bytes.size() == byteCount));
	CHECK(history.m_Changes[0].m_NewBegin + history.m_Changes[0].m_NewSize <= history.m_Bytes.size());

	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(material.m_Name == "copper");
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(material.m_Name == "brass");

	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context =
	{
		.m_Domains = domains,
		.m_Registry = &TestRegistry(),
		.m_DocumentHash = 1,
	};

	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	undo::UndoHistory loaded;
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
}

// A later change of the step may overlap the one a cancelled edit wrote into: the data goes back to what the whole
// step held, not to the older change alone.
TEST_CASE("CancellingADragKeepsTheLaterChangesOfItsStep")
{
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<DragRow> rows(1);
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
	};

	undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
	SetFirstByte(history, rows, 0, 1);
	SetFirstByte(history, rows, 1, 2);
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
	SetFirstByte(history, rows, 0, 3);
	REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
	CHECK(rows[0].m_Bytes[0] == 2);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(rows[0].m_Bytes[0] == 0);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(rows[0].m_Bytes[0] == 2);
}

TEST_CASE("ADragThatEndsWhereItBeganIsDropped")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&COUNTED_FIELDS, counter) };
	SetValue(history, counter, 10, "Set", undo::NO_COALESCE_KEY, &COUNTED_FIELDS);
	undo::MarkSaved(history);
	const std::size_t byteCount = history.m_Bytes.size();
	constexpr u64 DRAG_KEY = 7;
	SetValue(history, counter, 20, "Drag", DRAG_KEY, &COUNTED_FIELDS);
	CHECK(!undo::DropUnchangedStep(history, bindings)); // not back yet
	SetValue(history, counter, 10, "Drag", DRAG_KEY, &COUNTED_FIELDS);

	g_ReleasedCount = 0;
	REQUIRE(undo::DropUnchangedStep(history, bindings));
	CHECK(g_ReleasedCount == 1);
	CHECK(counter.m_Value == 10);
	CHECK((undo::StepCount(history) == 2 && history.m_Current == 1 && !undo::CanRedo(history)));
	CHECK((history.m_Changes.size() == 1 && history.m_Bytes.size() == byteCount));
	CHECK(!undo::IsModified(history)); // back on the saved state
}

TEST_CASE("OnlyAStepThatCanStillMergeIsDropped")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	constexpr u64 DRAG_KEY = 7;
	CHECK(!undo::DropUnchangedStep(history, bindings)); // the root

	// Without a key, a step stays although it wrote the value it found.
	SetValue(history, counter, 0, "Set");
	CHECK(!undo::DropUnchangedStep(history, bindings));

	// A drag that ends on its start value stays while a step is open, without a binding, when it is saved and after
	// EndCoalescing.
	SetValue(history, counter, 1, "Drag", DRAG_KEY);
	SetValue(history, counter, 0, "Drag", DRAG_KEY);
	undo::BeginStep(history, "Drag", DRAG_KEY);
	CHECK(!undo::DropUnchangedStep(history, bindings));
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	CHECK(!undo::DropUnchangedStep(history, {}));
	undo::MarkSaved(history);
	CHECK(!undo::DropUnchangedStep(history, bindings));
	history.m_Saved = undo::NO_STEP;
	undo::EndCoalescing(history);
	CHECK(!undo::DropUnchangedStep(history, bindings));

	CHECK((undo::StepCount(history) == 3 && history.m_Current == 2 && history.m_Changes.size() == 2));

	CHECK(!undo::IsStepOpen(history));
}

TEST_CASE("ADroppedDragLeavesTheRedoBranchAsItWas")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	// Leave Redo at state 2 pointing at the older branch (step 3), not the newest one.
	REQUIRE(undo::JumpToStep(history, bindings, 3) == undo::UndoError::NONE);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	constexpr u64 DRAG_KEY = 7;
	const auto drag = [&]()
	{
		SetValue(history, counter, 25, "Drag", DRAG_KEY);
		SetValue(history, counter, 20, "Drag", DRAG_KEY);
	};

	drag();
	REQUIRE(undo::DropUnchangedStep(history, bindings));
	CHECK((history.m_Current == 2 && history.m_Steps[2].m_RedoChild == 3));
	CHECK((history.m_Steps[2].m_FirstChild == 4 && undo::ChildCount(history, 2) == 2));

	// Pruning renumbers the rows during the drag; the branch is still the same one.
	drag();
	undo::SetStepLimit(history, 4);
	REQUIRE(undo::PruneHistory(history, bindings) == 1);
	REQUIRE(undo::DropUnchangedStep(history, bindings));
	CHECK((history.m_Current == 1 && history.m_Steps[1].m_RedoChild == 2));

	// A step opened and dropped during the drag overwrites the remembered branch: Redo then follows the newest older one.
	drag();
	undo::BeginStep(history, "Nothing");
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	REQUIRE(undo::DropUnchangedStep(history, bindings));
	CHECK(history.m_Steps[1].m_RedoChild == 3);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 40);
}

TEST_CASE("ADragOverRowBytesIsDroppedOnlyWhenEveryByteIsBack")
{
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<DragRow> rows(1);
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
	};

	std::vector<DragRow> next = rows;
	const auto setByte = [&](u32 index, u8 value)
	{
		next[0].m_Bytes[index] = value;
		DragTable(history, rows, next);
	};

	setByte(0, 1);
	setByte(9, 2);
	setByte(0, 0);
	CHECK(!undo::DropUnchangedStep(history, bindings)); // byte 9 is not back
	setByte(9, 0);
	REQUIRE(undo::DropUnchangedStep(history, bindings));
	CHECK((undo::StepCount(history) == 1 && history.m_Changes.empty() && history.m_Bytes.empty()));

	// A row added and taken away again: changes of the whole table.
	DragTable(history, rows, std::vector<DragRow>(2));
	CHECK(!undo::DropUnchangedStep(history, bindings));
	DragTable(history, rows, std::vector<DragRow>(1));
	REQUIRE(undo::DropUnchangedStep(history, bindings));
	CHECK(undo::StepCount(history) == 1);
}

TEST_CASE("AChangeWithoutBytesForADomainsOwnApplyKeepsItsStep")
{
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<DragRow> rows(1);
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
	};

	undo::ChangeDesc desc;
	desc.m_Domain = &DRAG_ROWS;
	undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
	undo::RecordChange(history, desc, {}, {});
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	CHECK(!undo::DropUnchangedStep(history, bindings));
	CHECK(undo::StepCount(history) == 2);
}

TEST_CASE("CancelWithAnUnboundDomainChangesNothing")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	std::vector<DragRow> rows(1);
	const undo::DomainBinding both[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, counter),
		{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
	};

	undo::BeginStep(history, "Edit both");
	SetValue(history, counter, 5, "Set");
	SetFirstByte(history, rows, 0, 1);
	const std::span<const undo::DomainBinding> onlyRows(both + 1, 1);
	CHECK(undo::CancelStep(history, onlyRows) == undo::UndoError::UNBOUND_DOMAIN);
	CHECK(counter.m_Value == 5);
	CHECK(rows[0].m_Bytes[0] == 1);
	CHECK(undo::IsStepOpen(history));
	CHECK(history.m_Changes.size() == 2);
	REQUIRE(undo::CancelStep(history, both) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 0);
	CHECK(rows[0].m_Bytes[0] == 0);
	CHECK(!undo::IsStepOpen(history));
	CHECK(undo::StepCount(history) == 1);
}

// The older edit left new bytes that hold no whole element of the vector, so they cannot be applied again.
TEST_CASE("CancelChecksTheKeptChangesBeforeItWritesAnything")
{
	undo::UndoHistory history = undo::CreateHistory();
	undo_test::Material material;
	const undo::DomainBinding bindings[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, material, &MaterialType()),
	};

	const reflect::FieldInfo* const layers = reflect::FindField(MaterialType(), "m_Layers");
	REQUIRE(layers != nullptr);
	undo::ChangeDesc desc;
	desc.m_Domain = &undo::OBJECT_FIELDS;
	desc.m_Encoding = undo::PayloadEncoding::VECTOR;
	desc.m_Field = layers;
	desc.m_Offset = layers->m_Offset;
	constexpr u64 EDIT_KEY = 9;
	const u8 partOfAnElement[3] = { 1, 2, 3 };
	undo::BeginStep(history, "Edit", EDIT_KEY);
	undo::RecordChange(history, desc, {}, partOfAnElement);
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);

	material.m_Layers = { 7 };
	undo::BeginStep(history, "Edit", EDIT_KEY);
	undo::RecordChange(history, desc, {}, { reinterpret_cast<const u8*>(material.m_Layers.data()), sizeof(u32) });

	CHECK(undo::CancelStep(history, bindings) == undo::UndoError::APPLY_FAILED);
	REQUIRE(material.m_Layers.size() == 1);
	CHECK(material.m_Layers[0] == 7u);
	CHECK(undo::IsStepOpen(history));
	REQUIRE(history.m_Changes.size() == 1);
	CHECK(history.m_Changes[0].m_NewSize == sizeof(u32));
	CHECK(undo::EndStep(history) == undo::UndoError::NONE);
}

TEST_CASE("ARowDragDoesNotMergeBackAcrossANewRow")
{
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<DragRow> rows(3);
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
	};

	const std::vector<DragRow> start = rows;
	std::vector<DragRow> next = rows;
	next[0].m_Bytes[0] = 1;
	DragTable(history, rows, next);
	next.push_back({});
	DragTable(history, rows, next);
	next[0].m_Bytes[0] = 2;
	DragTable(history, rows, next);
	CHECK(undo::StepCount(history) == 2);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameTable(rows, start));
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameTable(rows, next));
}

TEST_CASE("ATableResizeDoesNotMergeBackAcrossARowEdit")
{
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<DragRow> rows(3);
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
	};

	const std::vector<DragRow> start = rows;
	std::vector<DragRow> next = rows;
	next.push_back({});
	DragTable(history, rows, next);
	next[3].m_Bytes[0] = 1;
	DragTable(history, rows, next);
	next.pop_back();
	DragTable(history, rows, next);
	CHECK(undo::StepCount(history) == 2);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameTable(rows, start));
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameTable(rows, next));
}

// The reflected target holds strings, so a patch without its field would be refused.
TEST_CASE("OverlappingPatchesOfAReflectedObjectStillUndo")
{
	undo::UndoHistory history = undo::CreateHistory();
	undo_test::Material material;
	const undo::DomainBinding bindings[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, material, &MaterialType()),
	};

	const reflect::FieldInfo* const weights = reflect::FindField(MaterialType(), "m_Weights");
	const reflect::FieldInfo* const base = reflect::FindField(MaterialType(), "m_Base");
	REQUIRE(weights != nullptr);
	REQUIRE(base != nullptr);
	const reflect::FieldInfo* const green = reflect::FindField(*base->m_Type, "g");
	REQUIRE(green != nullptr);
	// One frame of a drag: fills `size` bytes of the object at `offset`, inside `field`.
	const auto drag = [&](const reflect::FieldInfo& field, u32 offset, u32 size, u8 value)
	{
		u8* const bytes = reinterpret_cast<u8*>(&material) + offset;
		const std::vector<u8> oldBytes(bytes, bytes + size);
		std::memset(bytes, value, size);
		undo::ChangeDesc desc;
		desc.m_Domain = &undo::OBJECT_FIELDS;
		desc.m_Field = &field;
		desc.m_Offset = offset;
		undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
		undo::RecordChange(history, desc, oldBytes, { bytes, size });
		undo::EndStep(history);
	};

	const undo_test::Material start = material;

	SUBCASE("two ranges of one field become one patch of it")
	{
		drag(*weights, weights->m_Offset, 4, 0x11);
		drag(*weights, weights->m_Offset + 2, 4, 0x22);
		CHECK(history.m_Changes.back().m_Field == weights);
		CHECK(history.m_Changes.back().m_NewSize == 6);
	}

	SUBCASE("ranges of two fields stay as they were recorded")
	{
		drag(*green, base->m_Offset + green->m_Offset, green->m_ElementSize, 0x11);
		drag(*base, base->m_Offset, base->m_ElementSize, 0x22);
		CHECK(history.m_Changes.back().m_Field == base);
		CHECK(history.m_Changes.back().m_NewSize == base->m_ElementSize);
	}

	const undo_test::Material end = material;
	CHECK(undo::StepCount(history) == 2);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameMaterial(material, start));
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameMaterial(material, end));
}

TEST_CASE("EmptyStepsAndCancelLeaveNoStep")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&COUNTED_FIELDS, counter) };
	undo::BeginStep(history, "Nothing");
	CHECK(undo::EndStep(history) == undo::UndoError::NONE);
	CHECK((undo::StepCount(history) == 1 && !undo::CanUndo(history)));
	CHECK(undo::EndStep(history) == undo::UndoError::NO_OPEN_STEP);

	// Nested: only the outer pair makes a step, and a cancel reverts everything recorded inside it.
	g_ReleasedCount = 0;
	undo::BeginStep(history, "Outer");
	undo::BeginStep(history, "Inner");
	undo::ChangeDesc desc;
	desc.m_Domain = &COUNTED_FIELDS;
	desc.m_Offset = offsetof(Counter, m_Value);
	const i32 oldValue = counter.m_Value;
	counter.m_Value = 5;
	undo::RecordChange
	(
		history,
		desc,
		{ reinterpret_cast<const u8*>(&oldValue), sizeof(i32) },
		{ reinterpret_cast<const u8*>(&counter.m_Value), sizeof(i32) }
	);

	CHECK(undo::Undo(history, bindings) == undo::UndoError::STEP_IS_OPEN);
	CHECK(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
	CHECK((counter.m_Value == 0 && undo::StepCount(history) == 1 && history.m_Changes.empty() && history.m_Bytes.empty()));

	CHECK(g_ReleasedCount == 1);
	CHECK((!undo::IsStepOpen(history) &&
		undo::CancelStep(history, bindings) == undo::UndoError::NO_OPEN_STEP));
}

TEST_CASE("UnboundDomainChangesNothing")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	SetValue(history, counter, 5, "Set");
	CHECK(undo::Undo(history, {}) == undo::UndoError::UNBOUND_DOMAIN);
	CHECK((counter.m_Value == 5 && history.m_Current == 1));
}

TEST_CASE("SavedStateMakesModified")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	CHECK(!undo::IsModified(history));
	SetValue(history, counter, 1, "One");
	CHECK(undo::IsModified(history));
	undo::MarkSaved(history);
	CHECK(!undo::IsModified(history));
	undo::Undo(history, bindings);
	CHECK(undo::IsModified(history));
	undo::Redo(history, bindings);
	CHECK(!undo::IsModified(history));
}

TEST_CASE("ASaveDuringAStepDoesNotCoverWhatChangesAfterIt")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	// Saved halfway through a step: what is recorded after that was not saved.
	undo::BeginStep(history, "Two edits");
	SetValue(history, counter, 1, "One");
	undo::MarkSaved(history);
	CHECK(!undo::IsModified(history));
	SetValue(history, counter, 2, "Two");
	CHECK(undo::IsModified(history));
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	CHECK(undo::IsModified(history));
	// Saved with nothing recorded after it: the step is the saved state.
	undo::BeginStep(history, "One edit");
	SetValue(history, counter, 3, "Three");
	undo::MarkSaved(history);
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	CHECK(!undo::IsModified(history));
	// A save inside an edit that is then cancelled: the saved value is reverted, so the data counts as modified.
	constexpr u64 DRAG_KEY = 4;
	SetValue(history, counter, 4, "Drag", DRAG_KEY);
	undo::BeginStep(history, "Drag", DRAG_KEY);
	SetValue(history, counter, 5, "Drag");
	undo::MarkSaved(history);
	REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 4);
	CHECK(undo::IsModified(history));
}

TEST_CASE("ClearHistoryKeepsUnsavedDataModified")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	SetValue(history, counter, 1, "One");
	undo::ClearHistory(history, bindings);
	CHECK(undo::IsModified(history));
	undo::ClearHistory(history, bindings);
	CHECK(undo::IsModified(history));
	undo::MarkSaved(history);
	undo::ClearHistory(history, bindings);
	CHECK(!undo::IsModified(history));
}

TEST_CASE("ClearHistoryReleasesEveryChange")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&COUNTED_FIELDS, counter) };

	for (i32 value = 1; value <= 3; ++value)
	{
		undo::ChangeDesc desc;
		desc.m_Domain = &COUNTED_FIELDS;
		const i32 oldValue = counter.m_Value;
		counter.m_Value = value;
		undo::RecordChange
		(
			history,
			desc,
			{ reinterpret_cast<const u8*>(&oldValue), sizeof(i32) },
			{ reinterpret_cast<const u8*>(&counter.m_Value), sizeof(i32) }
		);
	}

	CHECK(undo::StepCount(history) == 4); // a change outside a step is its own step
	g_ReleasedCount = 0;
	undo::ClearHistory(history, bindings);
	CHECK((g_ReleasedCount == 3 && undo::StepCount(history) == 1 && !undo::CanUndo(history) && counter.m_Value == 3));
}

TEST_CASE("PruneDropsTheOldestStatesAndOtherBranchesOfTheOldRoot")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] =
	{
		undo::BindObject(&COUNTED_FIELDS, counter),
		undo::BindObject(&undo::OBJECT_FIELDS, counter),
	};

	// 0 -> 1 -> 2 -> 3, and a branch 0 -> 4 made from the root after undoing everything.
	SetValue(history, counter, 10, "one");
	SetValue(history, counter, 20, "two");
	SetValue(history, counter, 30, "three");
	REQUIRE(undo::JumpToStep(history, bindings, 0) == undo::UndoError::NONE);
	SetValue(history, counter, 99, "side"); // step 4
	REQUIRE(undo::JumpToStep(history, bindings, 3) == undo::UndoError::NONE);
	CHECK((undo::StepCount(history) == 5 && counter.m_Value == 30));
	undo::MarkSaved(history);
	const u64 bytesBefore = undo::HistoryBytes(history);

	CHECK(undo::PruneHistory(history, bindings) == 0); // no limit: nothing happens
	undo::SetStepLimit(history, 1);
	const u32 dropped = undo::PruneHistory(history, bindings);
	// Root, the side branch and step 1 go; step 2 becomes the root; "three" stays as its only step.
	CHECK(dropped == 3);
	CHECK((undo::StepCount(history) == 2 && history.m_Current == 1 && counter.m_Value == 30));
	CHECK((history.m_Steps[0].m_Parent == undo::NO_STEP && history.m_Steps[0].m_Depth == 0 && history.m_Steps[1].m_Depth == 1));

	CHECK((history.m_Steps[1].m_Parent == 0 && history.m_Steps[0].m_FirstChild == 1 && history.m_Steps[0].m_RedoChild == 1));

	CHECK((std::strcmp(history.m_Steps[1].m_Label, "three") == 0 &&
		std::strcmp(history.m_Steps[0].m_Label, "Original") == 0));

	CHECK(undo::HistoryBytes(history) < bytesBefore);
	CHECK(history.m_StepLimit == 1);
	CHECK(!undo::IsModified(history)); // the saved state survived as the current one
	// What is left still works: undo reaches the new root, redo comes back.
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 20);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 30);
	CHECK(undo::CanUndo(history));
}

TEST_CASE("PruneReleasesTheForgottenChangesAndKeepsTheRedoSide")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&COUNTED_FIELDS, counter) };

	for (i32 value = 1; value <= 5; ++value)
	{
		undo::ChangeDesc desc;
		desc.m_Domain = &COUNTED_FIELDS;
		const i32 oldValue = counter.m_Value;
		counter.m_Value = value;
		undo::RecordChange
		(
			history,
			desc,
			{ reinterpret_cast<const u8*>(&oldValue), sizeof(i32) },
			{ reinterpret_cast<const u8*>(&counter.m_Value), sizeof(i32) }
		);
	}

	CHECK(undo::StepCount(history) == 6);
	// Current = 3 of 5: steps 4 and 5 are the redo side and must survive.
	history.m_Current = 3;
	undo::SetStepLimit(history, 3);
	g_ReleasedCount = 0;
	const u32 dropped = undo::PruneHistory(history, bindings);
	// The limit allows 3 steps besides the root: steps 0 and 1 go and step 2 becomes the root; 3 stays current, 4 and 5 stay.
	CHECK(dropped == 2);
	// step 1 (dropped) and step 2 (the new root: its change is part of the data now)
	CHECK(g_ReleasedCount == 2);

	CHECK((undo::StepCount(history) == 4 && history.m_Current == 1));
	CHECK(undo::ChildCount(history, 1) == 1);
}

TEST_CASE("PruningRemapsTheRedoBranchSavedBeforeOpeningANewStep")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	REQUIRE(undo::JumpToStep(history, bindings, 3) == undo::UndoError::NONE);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(history.m_Steps[2].m_RedoChild == 3); // choose the older branch before opening a sibling
	const u32 redoBranchId = history.m_Steps[3].m_Id;
	SetValue(history, counter, 50, "new branch");
	REQUIRE(history.m_RedoChildBeforeOpenStep == 3);

	undo::SetStepLimit(history, 3);
	CHECK(undo::PruneHistory(history, bindings) == 2);
	CHECK(history.m_RedoChildBeforeOpenStep != undo::NO_STEP);
	CHECK(history.m_Steps[history.m_RedoChildBeforeOpenStep].m_Id == redoBranchId);
}

TEST_CASE("PruneNeverDropsBelowTheCurrentState")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };

	for (i32 value = 1; value <= 6; ++value)
	{
		SetValue(history, counter, value, "step");
	}

	history.m_Current = 1; // most of the tree is redo side
	counter.m_Value = 1;
	undo::SetStepLimit(history, 2);
	CHECK(undo::PruneHistory(history, bindings) == 1); // only the old root can go
	CHECK((undo::StepCount(history) == 6 && history.m_Current == 0));
	// the current state is the root now: nothing more to drop
	CHECK(undo::PruneHistory(history, bindings) == 0);
}

TEST_CASE("PruneKeepsTheUndoOfAnEditMadeAfterGoingBackToTheOldestState")
{
	undo::UndoHistory history = undo::CreateHistory(3);
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };

	for (i32 value = 1; value <= 4; ++value)
	{
		SetValue(history, counter, value, "old branch");
	}

	REQUIRE(undo::JumpToStep(history, bindings, 0) == undo::UndoError::NONE);
	SetValue(history, counter, 99, "newest");

	// The old branch (4 steps) does not fit beside the new edit: it goes, the state before the edit stays.
	CHECK(undo::PruneHistory(history, bindings) == 4);
	REQUIRE(undo::CanUndo(history));
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK((counter.m_Value == 0 && undo::StepCount(history) == 2));
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 99);
}

TEST_CASE("PruneDropsTheOldestBranchBesideTheNewestEditFirst")
{
	undo::UndoHistory history = undo::CreateHistory(4);
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };

	// Three branches from the root: steps 1-3 (oldest), steps 4-5, and step 6.
	for (i32 value = 1; value <= 3; ++value)
	{
		SetValue(history, counter, value, "oldest");
	}

	REQUIRE(undo::JumpToStep(history, bindings, 0) == undo::UndoError::NONE);
	SetValue(history, counter, 11, "newer");
	SetValue(history, counter, 12, "newer");
	REQUIRE(undo::JumpToStep(history, bindings, 0) == undo::UndoError::NONE);
	SetValue(history, counter, 99, "newest");

	CHECK(undo::PruneHistory(history, bindings) == 3);
	REQUIRE((undo::StepCount(history) == 4 && history.m_Current == 3));
	CHECK(undo::ChildCount(history, 0) == 2);
	REQUIRE(undo::JumpToStep(history, bindings, 2) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 12);
	REQUIRE(undo::JumpToStep(history, bindings, 3) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 99);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 0);
}

TEST_CASE("RecordingKeepsWorkingAfterPrune")
{
	undo::UndoHistory history = undo::CreateHistory(3);
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };

	for (i32 value = 1; value <= 20; ++value)
	{
		SetValue(history, counter, value, "step");
		undo::PruneHistory(history, bindings);
	}

	CHECK((undo::StepCount(history) == 4 && counter.m_Value == 20));

	for (i32 expected = 19; expected >= 17; --expected)
	{
		REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
		CHECK(counter.m_Value == expected);
	}

	CHECK(!undo::CanUndo(history)); // the fourth-newest state is the root: older ones are gone
}

TEST_CASE("AStepIdNamesTheSameStateAfterPruningAndClearing")
{
	undo::UndoHistory history = undo::CreateHistory(3);
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	SetValue(history, counter, 1, "first");
	const u32 firstId = history.m_Steps[history.m_Current].m_Id;
	SetValue(history, counter, 2, "second");
	SetValue(history, counter, 3, "remembered");
	const u32 id = history.m_Steps[history.m_Current].m_Id;
	SetValue(history, counter, 4, "fourth");
	SetValue(history, counter, 5, "fifth");
	REQUIRE(undo::PruneHistory(history, bindings) == 2);
	const u32 step = undo::FindStepByID(history, id);
	REQUIRE(step != undo::NO_STEP);
	CHECK(std::strcmp(history.m_Steps[step].m_Label, "remembered") == 0);
	REQUIRE(undo::JumpToStep(history, bindings, step) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 3);
	CHECK(undo::FindStepByID(history, firstId) == undo::NO_STEP);

	undo::ClearHistory(history, bindings);
	CHECK(undo::FindStepByID(history, id) == undo::NO_STEP);
	CHECK(undo::FindStepByID(history, 0) == undo::NO_STEP);
	SetValue(history, counter, 6, "after clearing");
	CHECK(history.m_Steps[1].m_Id > history.m_Steps[0].m_Id);
}

TEST_CASE("ByteLimitDropsTheOldestStepsUntilTheHistoryFits")
{
	constexpr u32 EDIT_COUNT = 10;
	constexpr u32 LIMIT_STEPS = 3;
	constexpr u32 PRUNED_STEPS = 2; // what fits the lower mark a prune goes down to
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&COUNTED_FIELDS, counter) };
	undo::SetByteLimit(history, ValueHistoryBytes(LIMIT_STEPS));
	g_ReleasedCount = 0;

	for (u32 edit = 1; edit <= EDIT_COUNT; ++edit)
	{
		SetValue(history, counter, static_cast<i32>(edit), "step", undo::NO_COALESCE_KEY, &COUNTED_FIELDS);

		if (edit == 1)
		{
			undo::MarkSaved(history);
		}

		undo::PruneHistory(history, bindings);
		CHECK(undo::HistoryBytes(history) <= history.m_ByteLimit);
	}

	CHECK(undo::StepCount(history) == PRUNED_STEPS + 1);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(PRUNED_STEPS));
	CHECK(g_ReleasedCount == EDIT_COUNT - PRUNED_STEPS);
	CHECK(history.m_Saved == undo::NO_STEP); // the saved state was pruned
	CHECK(undo::IsModified(history));

	for (i32 expected = 9; expected >= 8; --expected)
	{
		REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
		CHECK(counter.m_Value == expected);
	}

	CHECK(!undo::CanUndo(history));
}

TEST_CASE("SmallEditsAtTheByteLimitRebuildTheHistoryRarely")
{
	constexpr u32 LIMIT_STEPS = 64;
	constexpr u32 EDIT_COUNT = 1000;
	// Each rebuild frees at least this many steps' worth, which the following edits fill again.
	constexpr u32 EDITS_PER_REBUILD = LIMIT_STEPS / static_cast<u32>(undo::BYTE_PRUNE_SLACK_DIVISOR);

	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	undo::SetByteLimit(history, ValueHistoryBytes(LIMIT_STEPS));
	const u64 lowerMark = history.m_ByteLimit - history.m_ByteLimit / undo::BYTE_PRUNE_SLACK_DIVISOR;
	u32 rebuildCount = 0;

	for (u32 edit = 1; edit <= EDIT_COUNT; ++edit)
	{
		SetValue(history, counter, static_cast<i32>(edit), "step");

		// Every edit is a step of its own, so a rebuild is a prune that drops steps.
		if (undo::PruneHistory(history, bindings) > 0)
		{
			++rebuildCount;
			CHECK(undo::HistoryBytes(history) <= lowerMark);
		}

		CHECK(undo::HistoryBytes(history) <= history.m_ByteLimit);
	}

	CHECK(rebuildCount > 0);
	CHECK(rebuildCount <= EDIT_COUNT / EDITS_PER_REBUILD);
	CHECK(undo::CanUndo(history));
}

TEST_CASE("ByteLimitKeepsTheNewestStepThatAloneIsAboveIt")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };

	for (i32 value = 1; value <= 3; ++value)
	{
		SetValue(history, counter, value, "step");
	}

	undo::SetByteLimit(history, 1);
	CHECK(undo::PruneHistory(history, bindings) == 2);
	CHECK(undo::StepCount(history) == 2);
	CHECK(history.m_Current == 1);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(1));
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 2);
	// The current state is the root now: the step on its redo side stays.
	CHECK(undo::PruneHistory(history, bindings) == 0);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 3);
}

TEST_CASE("ByteLimitDropsTheOldestBranchBesideTheNewestEditFirst")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&COUNTED_FIELDS, counter) };
	// Three branches from the root: steps 1-2 (oldest), step 3, and step 4.
	SetValue(history, counter, 1, "oldest", undo::NO_COALESCE_KEY, &COUNTED_FIELDS);
	SetValue(history, counter, 2, "oldest", undo::NO_COALESCE_KEY, &COUNTED_FIELDS);
	REQUIRE(undo::JumpToStep(history, bindings, 0) == undo::UndoError::NONE);
	SetValue(history, counter, 11, "newer", undo::NO_COALESCE_KEY, &COUNTED_FIELDS);
	REQUIRE(undo::JumpToStep(history, bindings, 0) == undo::UndoError::NONE);
	SetValue(history, counter, 99, "newest", undo::NO_COALESCE_KEY, &COUNTED_FIELDS);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(4));

	undo::SetByteLimit(history, ValueHistoryBytes(3)); // the lower mark holds two steps
	g_ReleasedCount = 0;
	CHECK(undo::PruneHistory(history, bindings) == 2);
	CHECK(g_ReleasedCount == 2);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(2));
	REQUIRE(undo::StepCount(history) == 3);
	CHECK(history.m_Current == 2);
	CHECK(undo::ChildCount(history, 0) == 2);
	REQUIRE(undo::JumpToStep(history, bindings, 1) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 11);
	REQUIRE(undo::JumpToStep(history, bindings, 0) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 0);
}

TEST_CASE("HistoryBytesFollowUndoRedoBranchesAndDroppedSteps")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(0));
	SetValue(history, counter, 1, "one");
	SetValue(history, counter, 2, "two");
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(2));
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(2));
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(2));
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	SetValue(history, counter, 3, "branch");
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(3));

	undo::BeginStep(history, "Cancelled");
	SetValue(history, counter, 4, "Cancelled");
	REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(3));
	undo::BeginStep(history, "Nothing");
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(3));

	undo::SetByteLimit(history, ValueHistoryBytes(3));
	CHECK(undo::PruneHistory(history, bindings) == 0); // exactly at the limit
	undo::ClearHistory(history, bindings);
	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(0));
	CHECK(history.m_ByteLimit == ValueHistoryBytes(3));
}

TEST_CASE("HistoryBytesGrowWithTheEditNotTheDocumentSize")
{
	constexpr u32 LARGE_PADDING_BYTES = 4096;
	constexpr u32 EDIT_COUNT = 5;

	struct LargeDocument
	{
		u8 m_Padding[LARGE_PADDING_BYTES] = {};
		i32 m_Value = 0;
	};

	LargeDocument document;
	undo::UndoHistory history = undo::CreateHistory();
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, document) };

	for (u32 step = 1; step <= EDIT_COUNT; ++step)
	{
		const i32 oldValue = document.m_Value;
		const i32 newValue = static_cast<i32>(step);
		document.m_Value = newValue;
		undo::BeginStep(history, "Edit field");
		undo::ChangeDesc desc;
		desc.m_Domain = &undo::OBJECT_FIELDS;
		desc.m_Offset = static_cast<u32>(offsetof(LargeDocument, m_Value));
		desc.m_Path = "m_Value";
		undo::RecordChange
		(
			history,
			desc,
			{ reinterpret_cast<const u8*>(&oldValue), sizeof(i32) },
			{ reinterpret_cast<const u8*>(&newValue), sizeof(i32) }
		);

		REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	}

	CHECK(undo::HistoryBytes(history) == ValueHistoryBytes(EDIT_COUNT));
	CHECK(undo::HistoryBytes(history) < sizeof(LargeDocument));

	for (i32 expected = static_cast<i32>(EDIT_COUNT) - 1; expected >= 0; --expected)
	{
		REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
		CHECK(document.m_Value == expected);
	}
}

TEST_CASE("ByteLimitPacksTheArenaOfACoalescedStep")
{
	undo::UndoHistory history = undo::CreateHistory();
	undo_test::Material material;
	material.m_Name = "copper";
	const undo::DomainBinding bindings[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, material, &MaterialType()),
	};

	const reflect::FieldInfo* name = reflect::FindField(MaterialType(), "m_Name");
	REQUIRE(name != nullptr);
	constexpr u64 TYPING_KEY = 3;
	const auto rename = [&](const char* text)
	{
		const std::string before = material.m_Name;
		material.m_Name = text;
		undo::RecordFieldChange(history, &undo::OBJECT_FIELDS, {}, *name, name->m_Offset, &before, &material.m_Name);
	};

	for (const char* text : { "c", "co", "cop", "copp" })
	{
		undo::BeginStep(history, "Rename", TYPING_KEY);
		rename(text);
		undo::EndStep(history);
	}

	// "copper" before the drag and "copp" now; the arena also holds the shorter texts typed on the way.
	constexpr u64 ORIGINAL_BYTES = 6;
	const auto packedBytesFor = [](const char* text)
	{
		return 2 * sizeof(undo::UndoStep) + sizeof(undo::UndoChange) + ORIGINAL_BYTES + std::strlen(text);
	};

	CHECK(undo::HistoryBytes(history) > packedBytesFor("copp"));

	// Cancelling an edit of the drag gives back what it added.
	const u64 bytesBeforeCancel = undo::HistoryBytes(history);
	undo::BeginStep(history, "Rename", TYPING_KEY);
	rename("copper pipe");
	REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
	CHECK(undo::HistoryBytes(history) == bytesBeforeCancel);

	// The newest step alone is over this limit, so no step can go. Small holes stay; once they pass a quarter of the
	// packed size, the arena is packed.
	undo::SetByteLimit(history, packedBytesFor("copp"));
	constexpr u32 EDIT_COUNT = 64;
	u32 keptCount = 0;
	u32 packedCount = 0;
	const char* lastText = "";

	for (u32 edit = 0; edit < EDIT_COUNT; ++edit)
	{
		lastText = edit % 2 == 0 ? "copper pipe" : "copper pan";
		undo::BeginStep(history, "Rename", TYPING_KEY);
		rename(lastText);
		undo::EndStep(history);

		const u64 held = undo::HistoryBytes(history);
		const u64 packedBytes = packedBytesFor(lastText);
		const bool expectsPack = held - packedBytes > packedBytes / undo::BYTE_PRUNE_SLACK_DIVISOR;
		CHECK(undo::PruneHistory(history, bindings) == 0);
		CHECK(undo::HistoryBytes(history) == (expectsPack ? packedBytes : held));
		keptCount += expectsPack ? 0 : 1;
		packedCount += expectsPack ? 1 : 0;
	}

	CHECK(packedCount > 0);
	CHECK(keptCount > packedCount); // one rebuild pays for several edits
	CHECK(undo::StepCount(history) == 2);
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(material.m_Name == "copper");
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(material.m_Name == lastText);
}

TEST_CASE("SavedHistoryLoadsWithItsBranchesAndNavigatesAgain")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	undo::MarkSaved(history);
	undo::SetStepLimit(history, 50);
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context =
	{
		.m_Domains = domains,
		.m_Registry = nullptr,
		.m_DocumentHash = 0xabcdef,
	};

	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);

	undo::UndoHistory loaded;
	constexpr u64 READER_BYTE_LIMIT = 4096;
	undo::SetByteLimit(loaded, READER_BYTE_LIMIT);
	constexpr u32 READER_STEP_LIMIT = 70;
	undo::SetStepLimit(loaded, READER_STEP_LIMIT);
	REQUIRE(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
	CHECK(loaded.m_ByteLimit == READER_BYTE_LIMIT); // not part of the file
	CHECK((loaded.m_Steps.size() == history.m_Steps.size() &&
		loaded.m_Changes.size() == history.m_Changes.size()));

	CHECK((loaded.m_Bytes == history.m_Bytes && loaded.m_Current == 4 && loaded.m_Saved == 4));
	CHECK(loaded.m_StepLimit == READER_STEP_LIMIT); // the file's 50 is the writer's setting

	CHECK(!undo::IsModified(loaded));

	for (std::size_t i = 0; i < history.m_Steps.size(); ++i)
	{
		const undo::UndoStep& a = history.m_Steps[i];
		const undo::UndoStep& b = loaded.m_Steps[i];
		CHECK
		(
			(std::strcmp(a.m_Label, b.m_Label) == 0 &&
				a.m_Parent == b.m_Parent &&
				a.m_FirstChild == b.m_FirstChild &&
				a.m_NextSibling == b.m_NextSibling &&
				a.m_RedoChild == b.m_RedoChild &&
				a.m_FirstChange == b.m_FirstChange &&
				a.m_ChangeCount == b.m_ChangeCount &&
				a.m_Id == b.m_Id)
		);

		// the file holds times of the wall clock: the distances between the steps stay
		CHECK(a.m_TimeMs - history.m_Steps[0].m_TimeMs == b.m_TimeMs - loaded.m_Steps[0].m_TimeMs);
	}

	CHECK(loaded.m_NextStepId == history.m_NextStepId);
	// the clock continues after the saved steps
	CHECK(undo::NowMs(loaded) >= loaded.m_Steps.back().m_TimeMs);

	// The restarted program has the document in its saved state (40); the loaded tree walks both branches.
	Counter restarted;
	restarted.m_Value = 40;
	const undo::DomainBinding restartedBindings[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, restarted),
	};

	REQUIRE(undo::JumpToStep(loaded, restartedBindings, 3) == undo::UndoError::NONE);
	CHECK(restarted.m_Value == 30);
	REQUIRE(undo::JumpToStep(loaded, restartedBindings, 0) == undo::UndoError::NONE);
	CHECK(restarted.m_Value == 0);
	SetValue(loaded, restarted, 7, "after restart");
	CHECK((undo::StepCount(loaded) == 6 && std::strcmp(undo::UndoLabel(loaded), "after restart") == 0));
}

TEST_CASE("SavedHistoryRefusesAChangedDocumentAnOldBuildAndDamage")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 11 };
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	undo::UndoHistory target = undo::CreateHistory();
	SetValue(target, counter, 1, "kept");

	// The document changed since: the history would patch the wrong data.
	context.m_DocumentHash = 12;
	CHECK(undo::ReadHistory(bytes, context, target) == undo::UndoFileStatus::DOCUMENT_CHANGED);
	CHECK(undo::StepCount(target) == 2); // untouched on failure
	context.m_DocumentHash = 11;

	// A domain this build does not know.
	static const undo::ChangeDomain OTHER = { .m_Name = "other" };
	const undo::ChangeDomain* const otherDomains[] = { &OTHER };
	const undo::UndoFileContext otherContext = { .m_Domains = otherDomains, .m_DocumentHash = 11 };
	CHECK(undo::ReadHistory(bytes, otherContext, target) == undo::UndoFileStatus::UNKNOWN_DOMAIN);
	std::vector<u8> unwritten;
	CHECK(undo::WriteHistory(history, otherContext, unwritten) == undo::UndoFileStatus::UNKNOWN_DOMAIN);

	CHECK(unwritten.empty());

	std::vector<u8> damaged = bytes;
	damaged[0] ^= 0xff;
	CHECK(undo::ReadHistory(damaged, context, target) == undo::UndoFileStatus::BAD_MAGIC);
	damaged = bytes;
	damaged[4] = static_cast<u8>(undo::UNDO_FILE_VERSION + 1); // a newer version
	CHECK(undo::ReadHistory(damaged, context, target) == undo::UndoFileStatus::UNSUPPORTED_VERSION);
	damaged = bytes;
	damaged[4] = static_cast<u8>(undo::UNDO_FILE_VERSION - 1); // an older version
	CHECK(undo::ReadHistory(damaged, context, target) == undo::UndoFileStatus::UNSUPPORTED_VERSION);
	damaged = bytes;
	// bytes after the payload arena
	damaged.insert(damaged.end() - undo::UNDO_FILE_CHECKSUM_BYTES, u8{ 0 });

	SealUndoFile(damaged);
	CHECK(undo::ReadHistory(damaged, context, target) == undo::UndoFileStatus::MALFORMED);

	// Every shorter file is refused, never read past its end.
	for (std::size_t length = 0; length < bytes.size(); ++length)
	{
		const std::span<const u8> prefix(bytes.data(), length);
		CHECK(undo::ReadHistory(prefix, context, target) != undo::UndoFileStatus::OK);
	}

	// A shorter body under a checksum that matches it gets past the checksum: the parser's own bounds refuse it.
	const std::size_t bodyBytes = bytes.size() - undo::UNDO_FILE_CHECKSUM_BYTES;
	constexpr std::size_t MAGIC_AND_VERSION_BYTES = 2 * sizeof(u32);

	for (std::size_t length = 0; length < bodyBytes; ++length)
	{
		CAPTURE(length);
		damaged = bytes;
		damaged.resize(length + undo::UNDO_FILE_CHECKSUM_BYTES);
		SealUndoFile(damaged);
		const undo::UndoFileStatus status = undo::ReadHistory(damaged, context, target);
		CHECK(status != undo::UndoFileStatus::OK);

		if (length >= MAGIC_AND_VERSION_BYTES)
		{
			const bool isRefusedByBounds =
				status == undo::UndoFileStatus::TRUNCATED ||
				status == undo::UndoFileStatus::MALFORMED;
			CHECK(isRefusedByBounds);
		}
	}

	// One payload byte short: only the bound of the payload arena can see it.
	damaged = bytes;
	damaged.resize(bytes.size() - 1);
	SealUndoFile(damaged);
	CHECK(undo::ReadHistory(damaged, context, target) == undo::UndoFileStatus::TRUNCATED);
	// A parent that comes after its child breaks the order the walks rely on.
	damaged = bytes;
	const std::size_t headerBytes = FILE_HEADER_BYTES;
	const std::size_t domainTableBytes = sizeof(u32) + std::strlen(undo::OBJECT_FIELDS.m_Name);
	const std::size_t stepBytes = undo::LABEL_CAPACITY + 8 * sizeof(u32) + 2 * sizeof(u64);
	const std::size_t secondStepParent = headerBytes + domainTableBytes + stepBytes + undo::LABEL_CAPACITY;
	const u32 badParent = 3;
	std::memcpy(damaged.data() + secondStepParent, &badParent, sizeof(badParent));
	SealUndoFile(damaged);
	CHECK(undo::ReadHistory(damaged, context, target) == undo::UndoFileStatus::MALFORMED);
	// Tree links recording never makes: they would send a walk past the table or round in a circle. The u32 fields
	// after the parent are the first child, the next sibling, the redo child, the depth and the first change.
	const u32 itself = 1;

	for (u32 field = 1; field <= 5; ++field)
	{
		damaged = bytes;
		const u32 badValue = field >= 4 ? 100 : itself;
		std::memcpy(damaged.data() + secondStepParent + field * sizeof(u32), &badValue, sizeof(badValue));

		SealUndoFile(damaged);
		CHECK(undo::ReadHistory(damaged, context, target) == undo::UndoFileStatus::MALFORMED);
	}

	// A step id that does not rise with the rows would send FindStepByID to the wrong state. It ends the record.
	damaged = bytes;
	const std::size_t secondStepId = headerBytes + domainTableBytes + 2 * stepBytes - sizeof(u32);
	const u32 rootId = 0;
	std::memcpy(damaged.data() + secondStepId, &rootId, sizeof(rootId));
	SealUndoFile(damaged);
	CHECK(undo::ReadHistory(damaged, context, target) == undo::UndoFileStatus::MALFORMED);
}

// Older files hold step times that count from the start of the session: the age of the file is added to them.
TEST_CASE("StepsOfAFileWithSessionTimesAreAsOldAsTheirFile")
{
	constexpr u64 FILE_AGE_MS = 2u * 60u * 60u * 1000u;
	constexpr u64 FIRST_STEP_TIME_MS = 1000;
	constexpr u64 LAST_STEP_AGE_LIMIT_MS = FILE_AGE_MS + 60u * 1000u; // far more than the test takes
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context =
	{
		.m_Domains = domains,
		.m_DocumentHash = 11,
		.m_FileAgeMs = FILE_AGE_MS,
	};

	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);

	// a step: label, seven u32, the time, the coalesce key and the id
	const std::size_t domainTableBytes = sizeof(u32) + std::strlen(undo::OBJECT_FIELDS.m_Name);
	const std::size_t stepBytes = undo::LABEL_CAPACITY + 8 * sizeof(u32) + 2 * sizeof(u64);
	const std::size_t firstTime = FILE_HEADER_BYTES + domainTableBytes + undo::LABEL_CAPACITY + 7 * sizeof(u32);

	for (std::size_t step = 0; step < history.m_Steps.size(); ++step)
	{
		const u64 timeMs = FIRST_STEP_TIME_MS + step;
		std::memcpy(bytes.data() + firstTime + step * stepBytes, &timeMs, sizeof(timeMs));
	}

	SealUndoFile(bytes);
	undo::UndoHistory loaded = undo::CreateHistory();
	REQUIRE(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
	REQUIRE(loaded.m_Steps.size() == history.m_Steps.size());
	CHECK(loaded.m_Steps[0].m_TimeMs == FIRST_STEP_TIME_MS);
	const u64 age = undo::NowMs(loaded) - loaded.m_Steps.back().m_TimeMs;
	CHECK(age >= FILE_AGE_MS);
	CHECK(age < LAST_STEP_AGE_LIMIT_MS);
}

// One changed byte anywhere, a change offset or a payload byte included, is refused: it would patch the wrong data.
TEST_CASE("SavedHistoryRefusesAFileWithOneChangedByte")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 11 };
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	undo::UndoHistory loaded;

	for (std::size_t position = 0; position < bytes.size(); ++position)
	{
		std::vector<u8> damaged = bytes;
		damaged[position] ^= 0x01;
		CHECK(undo::ReadHistory(damaged, context, loaded) != undo::UndoFileStatus::OK);
	}
}

TEST_CASE("ReflectedDiffRoundTripsEveryFieldType")
{
	undo::UndoHistory history = undo::CreateHistory();
	undo_test::Material material;
	material.m_Layers = { 1, 2 };
	material.m_Tags = { "metal" };
	const undo_test::Material before = material;
	material.m_Roughness = 0.25f;
	material.m_IsVisible = false;
	material.m_Blend = undo_test::Blend::MULTIPLY;
	material.m_Base.g = 0.75f;
	material.m_Weights[2] = 0.5f;
	material.m_Name = "brushed copper";
	material.m_Layers = { 4, 5, 6 };
	// a vector of strings cannot be recorded as bytes: skipped, and said so
	material.m_Tags.push_back("rough");

	const undo_test::Material after = material;
	undo::BeginStep(history, "Edit material");
	const undo::RecordedDiff diff =
		undo::RecordReflectedDiff(history, &undo::OBJECT_FIELDS, {}, MaterialType(), &before, &after);

	undo::EndStep(history);
	CHECK(diff.m_ChangeCount == 7);
	CHECK(diff.m_SkippedCount == 1);
	CHECK(std::strcmp(history.m_Changes[3].m_Path, "m_Base.g") == 0);
	CHECK((history.m_Changes[0].m_ValueType != nullptr &&
		std::strcmp(history.m_Changes[0].m_ValueType->m_Name, "f32") == 0));

	const undo::DomainBinding bindings[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, material, &MaterialType()),
	};

	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameMaterial(material, before));
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(SameMaterial(material, after));
	CHECK(!undo::IsTriviallyCopyable(MaterialType()));
	CHECK(undo::IsTriviallyCopyable(*reflect::FindType(TestRegistry(), "undo_test::Color")));
}

TEST_CASE("RowsDiffRecordsChangedRangesAndWholeTables")
{
	struct Row
	{
		f32 x = 0.0f;
		f32 y = 0.0f;
		u32 m_Flags = 0;
	};

	constexpr u16 ROW_TABLE = 0;
	static const undo::ChangeDomain ROWS = { .m_Name = "rows" };
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<Row> rows(4);
	std::vector<Row> before = rows;
	rows[2].y = 3.0f;
	undo::BeginStep(history, "Move");
	CHECK
	(
		undo::RecordRowsDiff(history, &ROWS, ROW_TABLE, "rows", std::span<const Row>(before), std::span<const Row>(rows)) == 1
	);

	undo::EndStep(history);
	// Only the bytes that differ are kept: inside y (0.0f and 3.0f share their low bytes).
	const undo::UndoChange& moved = history.m_Changes[0];
	CHECK
	(
		(moved.m_TargetIndex == 2 &&
			moved.m_Offset >= offsetof(Row, y) &&
			moved.m_Offset + moved.m_NewSize <= offsetof(Row, y) + sizeof(f32))
	);

	before = rows;
	rows.push_back
	(
		{
			.x = 9.0f,
			.y = 9.0f,
			.m_Flags = 1,
		}
	);

	undo::BeginStep(history, "Add");
	undo::RecordRowsDiff(history, &ROWS, ROW_TABLE, "rows", std::span<const Row>(before), std::span<const Row>(rows));

	undo::EndStep(history);
	CHECK(history.m_Changes[1].m_TargetIndex == undo::WHOLE_TABLE);
	// Write back through ApplyRowsChange, newest step first.
	CHECK(undo::ApplyRowsChange(rows, history, history.m_Changes[1], undo::ApplyDirection::REVERT) == undo::UndoError::NONE);

	CHECK(rows.size() == 4);
	CHECK(undo::ApplyRowsChange(rows, history, history.m_Changes[0], undo::ApplyDirection::REVERT) == undo::UndoError::NONE);

	CHECK(rows[2].y == 0.0f);
}

// A row type with padding (3 bytes between m_Small and m_Wide): padding that differs between two copies may record a
// spurious change but must never hide a real one, and the recorded range must restore the real field.
TEST_CASE("RowDiffWithDifferingPaddingStillRecordsTheRealChange")
{
	struct PaddedRow
	{
		u8 m_Small;
		u32 m_Wide;
	};

	static_assert(offsetof(PaddedRow, m_Wide) == 4, "the test needs padding between the members");
	constexpr u16 ROW_TABLE = 0;
	static const undo::ChangeDomain ROWS = { .m_Name = "padded" };
	PaddedRow before;
	PaddedRow after;
	std::memset(&before, 0x00, sizeof(before));
	std::memset(&after, 0xFF, sizeof(after)); // padding differs from `before`
	before.m_Small = 7;
	after.m_Small = 7;
	before.m_Wide = 1;
	after.m_Wide = 2;
	undo::UndoHistory history = undo::CreateHistory();
	undo::BeginStep(history, "Edit");
	CHECK(undo::RecordRowDiff(history, &ROWS, ROW_TABLE, 0, "padded[0]", before, after));
	undo::EndStep(history);
	REQUIRE(history.m_Changes.size() == 1);
	const undo::UndoChange& change = history.m_Changes[0];
	// What matters is what the range restores, not where it starts: writing either side back must give the real field,
	// whatever the padding does. The recorded range must stay inside the row.
	const std::size_t changeEnd = static_cast<std::size_t>(change.m_Offset) + change.m_NewSize;
	INFO("recorded range " << change.m_Offset << ".." << changeEnd << " of " << sizeof(PaddedRow) << " bytes");
	CHECK(changeEnd <= sizeof(PaddedRow));

	PaddedRow row = after;
	CHECK(undo::ApplyRowChange(row, history, change, undo::ApplyDirection::REVERT) == undo::UndoError::NONE);
	CHECK((row.m_Small == 7 && row.m_Wide == 1));

	PaddedRow forward = before;
	CHECK(undo::ApplyRowChange(forward, history, change, undo::ApplyDirection::APPLY) == undo::UndoError::NONE);
	CHECK((forward.m_Small == 7 && forward.m_Wide == 2));
}

TEST_CASE("HistoryRowsGiveEachBranchAColumn")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	undo::MarkSaved(history);
	std::vector<undo::HistoryRow> rows;
	const u32 columns = undo::BuildHistoryRows(history, rows);
	REQUIRE(rows.size() == 5);
	CHECK(columns == 2);
	CHECK((
		rows[0].m_Step == 4 && rows[0].m_Column == 1 && rows[0].m_ParentColumn == 0 && rows[0].m_IsCurrent && rows[0].m_IsSaved
	));

	CHECK((rows[1].m_Step == 3 && rows[1].m_Column == 0 && !rows[1].m_IsOnCurrentPath));
	CHECK((rows[2].m_Step == 2 && rows[2].m_IsOnCurrentPath && rows[4].m_Step == 0));
}

TEST_CASE("HistoryRowsKeepTheOldestChildInItsParentsColumn")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };

	// Three branches from the root (steps 1, 2, 3), then a second step on the middle one.
	for (i32 branch = 0; branch < 3; ++branch)
	{
		SetValue(history, counter, branch + 1, "Branch");
		undo::Undo(history, bindings);
	}

	undo::JumpToStep(history, bindings, 2);
	SetValue(history, counter, 10, "Continue");

	std::vector<undo::HistoryRow> rows;
	CHECK(undo::BuildHistoryRows(history, rows) == 3);
	REQUIRE(rows.size() == 5);
	CHECK((rows[3].m_Step == 1 && rows[3].m_Column == 0 && rows[3].m_ParentColumn == 0));
	CHECK((rows[2].m_Step == 2 && rows[2].m_Column == 1 && rows[2].m_ParentColumn == 0));
	CHECK((rows[1].m_Step == 3 && rows[1].m_Column == 2 && rows[1].m_ParentColumn == 0));
	CHECK((rows[0].m_Step == 4 && rows[0].m_Column == 1 && rows[0].m_ParentColumn == 1));
}

TEST_CASE("HistoryRowsMarkOnlyTheCurrentAndTheSavedState")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	SetValue(history, counter, 1, "One");
	SetValue(history, counter, 2, "Two");
	undo::MarkSaved(history);
	SetValue(history, counter, 3, "Three");
	std::vector<undo::HistoryRow> rows;
	undo::BuildHistoryRows(history, rows);
	REQUIRE(rows.size() == 4);

	for (const undo::HistoryRow& row : rows)
	{
		CAPTURE(row.m_Step);
		CHECK(row.m_IsCurrent == (row.m_Step == 3));
		CHECK(row.m_IsSaved == (row.m_Step == 2));
	}
}

// The panel and a domain's own apply read what a change names: the operation and the target, also after a restart.
TEST_CASE("AChangeKeepsItsOperationAndItsTargetInTheHistoryAndInItsFile")
{
	const char* const operationNames[] = { "add", "remove", "rename" };
	const undo::ChangeDomain domain =
	{
		.m_Name = "named operations",
		.m_OpNames = operationNames,
		.m_OpCount = 3,
	};

	undo::UndoHistory history = undo::CreateHistory();
	undo::ChangeDesc desc;
	desc.m_Domain = &domain;
	desc.m_Op = 2;
	desc.m_TargetIndex = 7;
	desc.m_TargetGeneration = 9;
	desc.m_Offset = 4;
	desc.m_Path = "row 7";
	const u8 payload[2] = { 1, 2 };
	undo::RecordChange(history, desc, { payload, 1 }, { payload + 1, 1 });

	const undo::ChangeDomain* const domains[] = { &domain };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 5 };
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	undo::UndoHistory loaded;
	REQUIRE(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);

	for (const undo::UndoHistory* side : { &history, &loaded })
	{
		REQUIRE(side->m_Changes.size() == 1);
		const undo::UndoChange& change = side->m_Changes[0];
		CHECK((change.m_Op == 2 && change.m_TargetIndex == 7 && change.m_TargetGeneration == 9 && change.m_Offset == 4));
		CHECK(std::strcmp(undo::OpName(change), "rename") == 0);
	}

	// one past the last operation: no name, and a file with it is refused
	history.m_Changes[0].m_Op = 3;
	CHECK(std::strcmp(undo::OpName(history.m_Changes[0]), "") == 0);
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::MALFORMED);
}

// Every index of the file is refused when it is one past the end, where a check that is off by one would let it through.
TEST_CASE("SavedHistoryRefusesIndicesOnePastTheEnd")
{
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 8 };
	undo::UndoHistory good = undo::CreateHistory();
	Counter counter;
	SetValue(good, counter, 1, "One");
	SetValue(good, counter, 2, "Two");
	const u32 stepCount = undo::StepCount(good);
	const u32 byteCount = static_cast<u32>(good.m_Bytes.size());

	const auto readBack = [&](const undo::UndoHistory& history)
	{
		std::vector<u8> bytes;
		REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
		undo::UndoHistory loaded;

		return undo::ReadHistory(bytes, context, loaded);
	};

	CHECK(readBack(good) == undo::UndoFileStatus::OK);

	undo::UndoHistory bad = good;
	bad.m_Current = stepCount;
	CHECK(readBack(bad) == undo::UndoFileStatus::MALFORMED);
	bad = good;
	bad.m_Saved = stepCount;
	CHECK(readBack(bad) == undo::UndoFileStatus::MALFORMED);
	bad = good;
	bad.m_Steps[2].m_Parent = 2;
	CHECK(readBack(bad) == undo::UndoFileStatus::MALFORMED);
	bad = good;
	bad.m_Steps[2].m_FirstChild = stepCount;
	CHECK(readBack(bad) == undo::UndoFileStatus::MALFORMED);
	bad = good;
	bad.m_NextStepId = bad.m_Steps[2].m_Id;
	CHECK(readBack(bad) == undo::UndoFileStatus::MALFORMED);
	bad = good;
	bad.m_Changes[1].m_NewBegin = byteCount - bad.m_Changes[1].m_NewSize + 1;
	CHECK(readBack(bad) == undo::UndoFileStatus::MALFORMED);

	// a history whose saved state is gone is a good one
	undo::UndoHistory unsaved = good;
	unsaved.m_Saved = undo::NO_STEP;
	CHECK(readBack(unsaved) == undo::UndoFileStatus::OK);
}

TEST_CASE("AReflectedVectorIsRecordedWhenOnlyItsSizeChanges")
{
	const std::vector<u32> states[] =
	{
		{},
		{ 1 },
		{ 1, 2 },
		{ 1, 3 },
		{ 1 },
		{},
	};

	const auto recordEdit = [](const std::vector<u32>& from, const std::vector<u32>& to)
	{
		undo::UndoHistory history = undo::CreateHistory();
		undo_test::Material material;
		material.m_Layers = from;
		const undo_test::Material before = material;
		material.m_Layers = to;
		const undo::ChangeTarget target = { .m_Index = 6, .m_Generation = 4 };
		undo::BeginStep(history, "Edit layers");
		const undo::RecordedDiff diff =
			undo::RecordReflectedDiff(history, &undo::OBJECT_FIELDS, target, MaterialType(), &before, &material);

		undo::EndStep(history);

		if (from == to)
		{
			CHECK(diff.m_ChangeCount == 0);
			CHECK(!undo::CanUndo(history));

			return;
		}

		REQUIRE(diff.m_ChangeCount == 1);
		CHECK((history.m_Changes[0].m_TargetIndex == 6 && history.m_Changes[0].m_TargetGeneration == 4));
		const undo::DomainBinding bindings[] =
		{
			undo::BindObject(&undo::OBJECT_FIELDS, material, &MaterialType()),
		};

		REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
		CHECK(material.m_Layers == from);
		REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
		CHECK(material.m_Layers == to);
	};

	for (const std::vector<u32>& from : states)
	{
		for (const std::vector<u32>& to : states)
		{
			CAPTURE(from.size());
			CAPTURE(to.size());
			recordEdit(from, to);
		}
	}
}

TEST_CASE("ClearingAHistoryKeepsItsLimitsAndItsClock")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	SetValue(history, counter, 1, "One");
	undo::SetStepLimit(history, 11);
	undo::SetByteLimit(history, 12345);
	history.m_StartTicks -= 60000; // as if the history had been made a minute ago
	const u64 startTicks = history.m_StartTicks;
	undo::ClearHistory(history, bindings);
	CHECK((history.m_StepLimit == 11 && history.m_ByteLimit == 12345 && history.m_StartTicks == startTicks));
	CHECK((
		history.m_Steps[undo::ROOT_STEP].m_TimeMs >= 60000 &&
		history.m_Steps[undo::ROOT_STEP].m_TimeMs <= undo::NowMs(history)
	));
}

TEST_CASE("AChangeIsAppliedOnlyOnTheWayFromTheCurrentStepToTheRoot")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	// Steps 1 and 2 lead to the two branches 3 and 4; the change of step n has the index n - 1. Step 4 is current.
	BuildBranchedHistory(history, counter, bindings);
	REQUIRE(history.m_Changes.size() == 4);
	CHECK(undo::IsChangeApplied(history, history.m_Changes[0]));
	CHECK(undo::IsChangeApplied(history, history.m_Changes[1]));
	CHECK_FALSE(undo::IsChangeApplied(history, history.m_Changes[2]));
	CHECK(undo::IsChangeApplied(history, history.m_Changes[3]));

	REQUIRE(undo::JumpToStep(history, bindings, 1) == undo::UndoError::NONE);
	CHECK(undo::IsChangeApplied(history, history.m_Changes[0]));
	CHECK_FALSE(undo::IsChangeApplied(history, history.m_Changes[1]));
	CHECK_FALSE(undo::IsChangeApplied(history, history.m_Changes[2]));
	CHECK_FALSE(undo::IsChangeApplied(history, history.m_Changes[3]));

	REQUIRE(undo::JumpToStep(history, bindings, undo::ROOT_STEP) == undo::UndoError::NONE);

	for (const undo::UndoChange& change : history.m_Changes)
	{
		CHECK_FALSE(undo::IsChangeApplied(history, change));
	}
}

TEST_CASE("AStepOnePastTheLastIsRefused")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	SetValue(history, counter, 1, "One");
	const u32 stepCount = undo::StepCount(history);
	CHECK(undo::JumpToStep(history, bindings, stepCount) == undo::UndoError::NO_SUCH_STEP);
	CHECK(undo::SelectRedoChild(history, stepCount, 1) == undo::UndoError::NO_SUCH_STEP);
	CHECK(undo::SelectRedoChild(history, undo::ROOT_STEP, stepCount) == undo::UndoError::NO_SUCH_STEP);
	CHECK((history.m_Current == 1 && counter.m_Value == 1));
}

TEST_CASE("ALabelLongerThanItsPlaceIsCut")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const std::string longest(undo::LABEL_CAPACITY - 1, 'a');

	// one below the limit, at it, one above it and far above it
	const std::size_t lengths[] =
	{
		undo::LABEL_CAPACITY - 1,
		undo::LABEL_CAPACITY,
		undo::LABEL_CAPACITY + 1,
		4 * undo::LABEL_CAPACITY,
	};

	for (const std::size_t length : lengths)
	{
		CAPTURE(length);
		const std::string label(length, 'a');
		SetValue(history, counter, counter.m_Value + 1, label.c_str());
		CHECK(undo::UndoLabel(history) == longest);
	}
}

TEST_CASE("StepsMadeAfterLoadingAHistoryAreNewerThanTheSavedOnes")
{
	constexpr u64 AGE_MS = 60000;
	constexpr u64 TOLERANCE_MS = 30000; // far more than this test runs
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	history.m_StartTicks -= AGE_MS; // as if the history had been made a minute ago
	SetValue(history, counter, 1, "Saved");
	const u64 savedTimeMs = history.m_Steps[1].m_TimeMs;
	CHECK((savedTimeMs >= AGE_MS && savedTimeMs < AGE_MS + TOLERANCE_MS));

	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 42 };
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	undo::UndoHistory loaded;
	REQUIRE(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
	// a file holds wall clock times, so a loaded history counts from another origin than the one it was written from
	const u64 loadedTimeMs = loaded.m_Steps[1].m_TimeMs;
	SetValue(loaded, counter, 2, "New");
	const u64 newTimeMs = loaded.m_Steps[2].m_TimeMs;
	CHECK((newTimeMs >= loadedTimeMs && newTimeMs < loadedTimeMs + TOLERANCE_MS));
}

// Cancelling a reopened drag reverts only the edits made since it was reopened. When there were any, a save made after them no
// longer matches the data.
TEST_CASE("CancellingAReopenedDragForgetsASaveOnlyWhenItWroteSomething")
{
	constexpr u64 DRAG_KEY = 4;

	for (const bool hasWritten : { false, true })
	{
		CAPTURE(hasWritten);
		undo::UndoHistory history = undo::CreateHistory();
		Counter counter;
		const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
		SetValue(history, counter, 1, "Drag", DRAG_KEY);
		undo::BeginStep(history, "Drag", DRAG_KEY);
		REQUIRE(undo::StepCount(history) == 2); // the same step, open again

		if (hasWritten)
		{
			SetValue(history, counter, 2, "Drag", DRAG_KEY);
		}

		undo::MarkSaved(history);
		REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
		CHECK(counter.m_Value == 1);
		CHECK(undo::IsModified(history) == hasWritten);
	}
}

// Like the test of two overlapping patches, with another row's patch between them: every later patch is looked at.
TEST_CASE("CancellingKeepsAPatchThatALaterOneOverlapsAfterAnotherRowsPatch")
{
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<DragRow> rows(2);
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &DRAG_ROWS, .m_Context = &rows },
	};

	const auto fill = [&](u32 row, u32 first, u32 end, u8 value)
	{
		const std::vector<DragRow> before = rows;
		std::memset(rows[row].m_Bytes + first, value, end - first);
		undo::RecordRowsDiff(history, &DRAG_ROWS, 0, "rows", std::span<const DragRow>(before), std::span<const DragRow>(rows));
	};

	undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
	fill(0, 0, 8, 1);
	fill(1, 0, 8, 5);
	fill(0, 4, 12, 2);
	undo::EndStep(history);
	const std::vector<DragRow> kept = rows;
	undo::BeginStep(history, "Drag", ROW_DRAG_KEY);
	fill(0, 0, 4, 3);
	REQUIRE(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
	CHECK((SameRow(rows[0], kept[0]) && SameRow(rows[1], kept[1])));
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK((SameRow(rows[0], DragRow{}) && SameRow(rows[1], DragRow{})));
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK((SameRow(rows[0], kept[0]) && SameRow(rows[1], kept[1])));
}

// The kept rows are built again after everything that changes one, and at no other time.
TEST_CASE("HistoryRowsAreBuiltAgainOnlyAfterAChange")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	undo::HistoryLayout layout;
	CHECK(undo::RefreshHistoryRows(history, layout));
	CHECK(!undo::RefreshHistoryRows(history, layout));

	BuildBranchedHistory(history, counter, bindings);
	CHECK(undo::RefreshHistoryRows(history, layout));
	CHECK((layout.m_Rows.size() == 5 && layout.m_ColumnCount == 2 && layout.m_Rows[0].m_IsCurrent));
	CHECK(!undo::RefreshHistoryRows(history, layout));

	undo::Undo(history, bindings);
	CHECK(undo::RefreshHistoryRows(history, layout));
	CHECK((layout.m_Rows[2].m_IsCurrent && !layout.m_Rows[0].m_IsOnCurrentPath));
	undo::Redo(history, bindings);
	CHECK(undo::RefreshHistoryRows(history, layout));
	undo::JumpToStep(history, bindings, 3);
	CHECK(undo::RefreshHistoryRows(history, layout));
	CHECK(layout.m_Rows[1].m_IsCurrent);

	undo::MarkSaved(history);
	CHECK(undo::RefreshHistoryRows(history, layout));
	CHECK(layout.m_Rows[1].m_IsSaved);
	CHECK(!undo::RefreshHistoryRows(history, layout));

	// Another tree with as many steps and the same current and saved state: only the parents differ.
	undo::UndoHistory other = history;
	other.m_Steps[4].m_Parent = 3;
	CHECK(undo::RefreshHistoryRows(other, layout));

	const undo::HistoryRow* storage = layout.m_Rows.data();
	undo::ClearHistory(history, bindings);
	CHECK(undo::RefreshHistoryRows(history, layout));
	CHECK(layout.m_Rows.size() == 1);
	CHECK(layout.m_Rows.data() == storage); // the storage is kept
}

TEST_CASE("HistoryRowsKnowWhetherOnlyNewStepsAreMissing")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	BuildBranchedHistory(history, counter, bindings);
	undo::HistoryLayout layout;
	undo::RefreshHistoryRows(history, layout);
	CHECK(!undo::HasOnlyNewSteps(history, layout));

	SetValue(history, counter, 20, "One more");
	CHECK(undo::HasOnlyNewSteps(history, layout));

	// a longer history with another tree: the rows name other steps
	history.m_Steps[4].m_Parent = 3;
	CHECK(!undo::HasOnlyNewSteps(history, layout));

	undo::ClearHistory(history, bindings);
	CHECK(!undo::HasOnlyNewSteps(history, layout));
}

TEST_CASE("HistoryMemoryGrowsWithTheEditNotTheData")
{
	constexpr u32 ROW_COUNT = 256; // a table far larger than one edit of it
	constexpr u32 EDIT_COUNT = 1000;
	constexpr u32 EDITED_BYTES = 4;
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<DragRow> rows(ROW_COUNT);

	for (u32 edit = 0; edit < EDIT_COUNT; ++edit)
	{
		const std::vector<DragRow> before = rows;
		// A value the row does not hold yet, so all the edited bytes differ.
		std::memset(rows[edit % ROW_COUNT].m_Bytes, static_cast<int>(edit % 250 + 1), EDITED_BYTES);
		undo::RecordRowsDiff(history, &DRAG_ROWS, 0, "rows", std::span<const DragRow>(before), std::span<const DragRow>(rows));
	}

	const u64 perStep = sizeof(undo::UndoStep) + sizeof(undo::UndoChange) + 2 * EDITED_BYTES;
	CHECK(undo::StepCount(history) == EDIT_COUNT + 1);
	CHECK(undo::HistoryBytes(history) <= (EDIT_COUNT + 1) * perStep);
	CHECK(history.m_Bytes.size() == EDIT_COUNT * 2 * EDITED_BYTES);
}

TEST_CASE("SavedHistoryKeepsReflectedTypesAndFields")
{
	undo::UndoHistory history = undo::CreateHistory();
	undo_test::Material material;
	material.m_Layers = { 1, 2 };
	const undo_test::Material before = material;
	material.m_Roughness = 0.25f;
	material.m_Name = "brushed copper";
	material.m_Layers = { 4, 5, 6 }; // a vector change: needs its FieldInfo again after loading
	const undo_test::Material after = material;
	undo::BeginStep(history, "Edit material");
	undo::RecordReflectedDiff(history, &undo::OBJECT_FIELDS, {}, MaterialType(), &before, &after);
	undo::EndStep(history);

	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	undo::UndoFileContext context =
	{
		.m_Domains = domains,
		.m_Registry = &TestRegistry(),
		.m_DocumentHash = 5,
	};

	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	undo::UndoHistory loaded;
	REQUIRE(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);

	for (std::size_t i = 0; i < history.m_Changes.size(); ++i)
	{
		CHECK(loaded.m_Changes[i].m_ValueType == history.m_Changes[i].m_ValueType);
		CHECK(loaded.m_Changes[i].m_Field == history.m_Changes[i].m_Field);
	}

	undo_test::Material restarted = after;
	const undo::DomainBinding bindings[] =
	{
		undo::BindObject(&undo::OBJECT_FIELDS, restarted, &MaterialType()),
	};

	REQUIRE(undo::Undo(loaded, bindings) == undo::UndoError::NONE);
	CHECK(SameMaterial(restarted, before));
	REQUIRE(undo::Redo(loaded, bindings) == undo::UndoError::NONE);
	CHECK(SameMaterial(restarted, after));
	// A vector payload that is not whole elements is refused by the reader and by the apply: writing it would run past
	// the end of the resized vector.
	undo::UndoHistory damaged = history;
	const undo::PatchTarget target =
	{
		.m_Object = &restarted,
		.m_Size = sizeof(restarted),
		.m_Type = &MaterialType(),
	};

	for (undo::UndoChange& change : damaged.m_Changes)
	{
		if (change.m_Encoding == undo::PayloadEncoding::VECTOR)
		{
			change.m_NewSize -= 1;
			CHECK
			(
				undo::ApplyFieldChange(target, damaged, change, undo::ApplyDirection::APPLY) == undo::UndoError::APPLY_FAILED
			);
		}
	}

	CHECK(SameMaterial(restarted, after));
	std::vector<u8> damagedBytes;
	REQUIRE(undo::WriteHistory(damaged, context, damagedBytes) == undo::UndoFileStatus::OK);
	CHECK(undo::ReadHistory(damagedBytes, context, loaded) == undo::UndoFileStatus::MALFORMED);
	// Without the registry the types cannot be named: the write refuses instead of saving pointers.
	context.m_Registry = nullptr;
	CHECK(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::UNKNOWN_TYPE);
}

// A loaded change is written back from its field's description, so the reader refuses a payload the field cannot take.
TEST_CASE("SavedHistoryRefusesAPayloadThatDoesNotSuitItsField")
{
	const reflect::FieldInfo* const roughness = reflect::FindField(MaterialType(), "m_Roughness");
	const reflect::FieldInfo* const tags = reflect::FindField(MaterialType(), "m_Tags");
	REQUIRE((roughness != nullptr && tags != nullptr));
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context =
	{
		.m_Domains = domains,
		.m_Registry = &TestRegistry(),
		.m_DocumentHash = 7,
	};

	// Writes a history of one change with `size` payload bytes on each side and reads it back.
	const auto load = [&context](const reflect::FieldInfo* field, undo::PayloadEncoding encoding, std::size_t size)
	{
		undo::UndoHistory history = undo::CreateHistory();
		undo::ChangeDesc desc;
		desc.m_Domain = &undo::OBJECT_FIELDS;
		desc.m_Encoding = encoding;
		desc.m_Field = field;
		const std::vector<u8> payload(size, u8{ 1 });
		undo::RecordChange(history, desc, payload, payload);
		std::vector<u8> bytes;
		REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
		undo::UndoHistory loaded;

		return undo::ReadHistory(bytes, context, loaded);
	};

	CHECK(load(roughness, undo::PayloadEncoding::BYTES, sizeof(f32)) == undo::UndoFileStatus::OK);
	// More bytes than the field holds.
	CHECK(load(roughness, undo::PayloadEncoding::BYTES, 2 * sizeof(f32)) == undo::UndoFileStatus::MALFORMED);

	// Text or elements for a field that is no string and no vector, or for no field at all.
	CHECK(load(roughness, undo::PayloadEncoding::STRING, sizeof(f32)) == undo::UndoFileStatus::MALFORMED);

	CHECK(load(roughness, undo::PayloadEncoding::VECTOR, sizeof(f32)) == undo::UndoFileStatus::MALFORMED);

	CHECK(load(nullptr, undo::PayloadEncoding::STRING, sizeof(f32)) == undo::UndoFileStatus::MALFORMED);

	CHECK(load(nullptr, undo::PayloadEncoding::VECTOR, sizeof(f32)) == undo::UndoFileStatus::MALFORMED);

	// Whole elements, but of a type whose bytes cannot be copied.
	CHECK(load(tags, undo::PayloadEncoding::VECTOR, sizeof(std::string)) == undo::UndoFileStatus::MALFORMED);
}

// A field that kept its place and name but changed its type must not take the old bytes.
TEST_CASE("SavedHistoryRefusesAFieldOfAnotherType")
{
	const reflect::FieldInfo* const roughness = reflect::FindField(MaterialType(), "m_Roughness");
	const reflect::FieldInfo* const layers = reflect::FindField(MaterialType(), "m_Layers");
	REQUIRE(roughness != nullptr);
	REQUIRE(layers != nullptr);
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context =
	{
		.m_Domains = domains,
		.m_Registry = &TestRegistry(),
		.m_DocumentHash = 9,
	};

	undo::UndoHistory history = undo::CreateHistory();
	undo::ChangeDesc desc;
	desc.m_Domain = &undo::OBJECT_FIELDS;
	desc.m_Field = roughness;
	desc.m_ValueType = roughness->m_Type;
	const std::vector<u8> payload(sizeof(f32), u8{ 1 });
	undo::RecordChange(history, desc, payload, payload);
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	undo::UndoHistory loaded;
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
	// As a file written while the field had the other type names it.
	history.m_Changes[0].m_ValueType = layers->m_Type;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::UNKNOWN_FIELD);
}

TEST_CASE("ALoadedStepIsNotReopenedAndItsBytePatchesHaveEqualSides")
{
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 3 };
	constexpr u64 DRAG_KEY = 6;
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	SetValue(history, counter, 1, "Drag", DRAG_KEY);
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);
	undo::UndoHistory loaded;
	REQUIRE(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
	SetValue(loaded, counter, 2, "Drag", DRAG_KEY);
	CHECK(undo::StepCount(loaded) == 3);

	// Four old bytes and eight new ones: undo could not put back what redo writes.
	undo::UndoHistory uneven = undo::CreateHistory();
	undo::ChangeDesc desc;
	desc.m_Domain = &undo::OBJECT_FIELDS;
	const u8 payload[8] = {};
	undo::RecordChange(uneven, desc, { payload, 4 }, { payload, 8 });
	REQUIRE(undo::WriteHistory(uneven, context, bytes) == undo::UndoFileStatus::OK);
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::MALFORMED);
}

// A loaded change carries any offset and field, so the apply checks both against the object before it writes.
TEST_CASE("AGenericPatchNeverLeavesItsObject")
{
	struct Guarded
	{
		Counter m_Target;
		u32 m_Guard = 0;
	};

	undo::UndoHistory history = undo::CreateHistory();
	const i32 value = 7;
	const std::span<const u8> valueBytes(reinterpret_cast<const u8*>(&value), sizeof(value));
	// Records a change of the OBJECT_FIELDS domain that writes `value` and applies it to `target`.
	const auto apply = [&history, valueBytes](const undo::PatchTarget& target, undo::ChangeDesc desc)
	{
		desc.m_Domain = &undo::OBJECT_FIELDS;
		undo::RecordChange(history, desc, valueBytes, valueBytes);

		return undo::ApplyFieldChange(target, history, history.m_Changes.back(), undo::ApplyDirection::APPLY);
	};

	Guarded guarded;
	const undo::PatchTarget counter =
	{
		.m_Object = &guarded.m_Target,
		.m_Size = sizeof(guarded.m_Target),
	};

	// Just past the object, and across its end.
	CHECK(apply(counter, { .m_Offset = sizeof(Counter) }) == undo::UndoError::APPLY_FAILED);
	CHECK(apply(counter, { .m_Offset = sizeof(Counter) - 1 }) == undo::UndoError::APPLY_FAILED);
	CHECK((guarded.m_Target.m_Value == 0 && guarded.m_Guard == 0));
	CHECK(apply(counter, {}) == undo::UndoError::NONE);
	CHECK(guarded.m_Target.m_Value == value);

	const reflect::FieldInfo* const roughness = reflect::FindField(MaterialType(), "m_Roughness");
	const reflect::FieldInfo* const weights = reflect::FindField(MaterialType(), "m_Weights");
	const reflect::FieldInfo* const name = reflect::FindField(MaterialType(), "m_Name");
	REQUIRE((roughness != nullptr && weights != nullptr && name != nullptr));
	undo_test::Material material;
	const undo_test::Material unchanged = material;
	const undo::PatchTarget typed =
	{
		.m_Object = &material,
		.m_Size = sizeof(material),
		.m_Type = &MaterialType(),
	};

	const undo::PatchTarget untyped =
	{
		.m_Object = &material,
		.m_Size = sizeof(material),
	};

	// A field that is not at the offset.
	CHECK(apply(typed, { .m_Field = roughness, .m_Offset = weights->m_Offset }) == undo::UndoError::APPLY_FAILED);

	// Bytes without a field into a type that holds strings.
	CHECK(apply(typed, { .m_Offset = roughness->m_Offset }) == undo::UndoError::APPLY_FAILED);
	// Text without a field, and text into a target whose type cannot vouch for a string.
	const undo::ChangeDesc text =
	{
		.m_Encoding = undo::PayloadEncoding::STRING,
		.m_Offset = name->m_Offset,
	};

	CHECK(apply(typed, text) == undo::UndoError::APPLY_FAILED);
	undo::ChangeDesc namedText = text;
	namedText.m_Field = name;
	CHECK(apply(untyped, namedText) == undo::UndoError::APPLY_FAILED);
	CHECK(SameMaterial(material, unchanged));
	CHECK(apply(typed, namedText) == undo::UndoError::NONE);
	CHECK(material.m_Name.size() == sizeof(value));
}

// One patch of a step that does not suit its object refuses the whole step, in both directions.
TEST_CASE("AStepWithABadPatchWritesNothing")
{
	struct Triple
	{
		i32 m_Values[3] = {};
	};

	undo::UndoHistory history = undo::CreateHistory();
	const i32 before = 0;
	const i32 after = 7;
	const std::span<const u8> beforeBytes(reinterpret_cast<const u8*>(&before), sizeof(before));
	const std::span<const u8> afterBytes(reinterpret_cast<const u8*>(&after), sizeof(after));
	undo::BeginStep(history, "Edit three values");

	// The last value is recorded second, so each direction meets a good patch before the bad one.
	for (const u32 index : { 0u, 2u, 1u })
	{
		undo::ChangeDesc desc;
		desc.m_Domain = &undo::OBJECT_FIELDS;
		desc.m_Offset = index * static_cast<u32>(sizeof(i32));
		undo::RecordChange(history, desc, beforeBytes, afterBytes);
	}

	undo::EndStep(history);

	Triple triple =
	{
		.m_Values = { after, after, after },
	};

	const undo::DomainBinding whole[] = { undo::BindObject(&undo::OBJECT_FIELDS, triple) };
	undo::DomainBinding part = whole[0];
	part.m_ObjectSize = static_cast<u32>(2 * sizeof(i32)); // the last value lies outside
	const undo::DomainBinding shortened[] = { part };

	CHECK(undo::Undo(history, shortened) == undo::UndoError::APPLY_FAILED);
	CHECK((triple.m_Values[0] == after && triple.m_Values[1] == after && triple.m_Values[2] == after));

	REQUIRE(undo::Undo(history, whole) == undo::UndoError::NONE);
	CHECK(undo::Redo(history, shortened) == undo::UndoError::APPLY_FAILED);
	CHECK((triple.m_Values[0] == before && triple.m_Values[1] == before && triple.m_Values[2] == before));

	REQUIRE(undo::Redo(history, whole) == undo::UndoError::NONE);
	CHECK((triple.m_Values[0] == after && triple.m_Values[1] == after && triple.m_Values[2] == after));
}

// A whole-table payload that is not whole rows is refused: copying it would write past the table.
TEST_CASE("AWholeTableOfPartRowsIsRefused")
{
	static const undo::ChangeDomain ROWS = { .m_Name = "part rows" };
	undo::UndoHistory history = undo::CreateHistory();
	std::vector<u32> rows(4);
	const u8 payload[sizeof(u32) + 1] = {};
	undo::ChangeDesc desc;
	desc.m_Domain = &ROWS;
	desc.m_TargetIndex = undo::WHOLE_TABLE;
	undo::RecordChange(history, desc, payload, payload);
	CHECK
	(
		undo::ApplyRowsChange(rows, history, history.m_Changes[0], undo::ApplyDirection::APPLY) == undo::UndoError::APPLY_FAILED
	);

	CHECK(rows.size() == 4);
}

// A checksum-valid file whose parent/child links disagree (an orphaned non-root step not listed in its parent's
// m_FirstChild / m_NextSibling chain, or a m_RedoChild outside that chain) must be rejected without touching `target`.
TEST_CASE("SavedHistoryRefusesOrphanedChildAndDisconnectedRedoChild")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	SetValue(history, counter, 10, "only");
	const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 42 };
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history, context, bytes) == undo::UndoFileStatus::OK);

	// Layout of step 0 in UndoFile: header (FILE_HEADER_BYTES) + domain table (4 + len(name)) + step 0 label
	// (LABEL_CAPACITY B) followed by u32 m_Parent, m_FirstChild, m_NextSibling, m_RedoChild.
	const std::size_t headerBytes = FILE_HEADER_BYTES;
	const std::size_t domainTableBytes = sizeof(u32) + std::strlen(undo::OBJECT_FIELDS.m_Name);
	const std::size_t rootFirstChildOffset = headerBytes + domainTableBytes + undo::LABEL_CAPACITY + sizeof(u32);

	const std::size_t rootRedoChildOffset = rootFirstChildOffset + 2 * sizeof(u32);

	undo::UndoHistory target = undo::CreateHistory();
	SetValue(target, counter, 99, "kept");

	// Exact 2-step orphan-child case: root has m_FirstChild = NO_STEP and m_RedoChild = NO_STEP,
	// while step 1 still has m_Parent = 0 and m_Depth = 1.
	std::vector<u8> orphan = bytes;
	const u32 noStep = undo::NO_STEP;
	std::memcpy(orphan.data() + rootFirstChildOffset, &noStep, sizeof(noStep));
	std::memcpy(orphan.data() + rootRedoChildOffset, &noStep, sizeof(noStep));
	SealUndoFile(orphan);
	CHECK(undo::ReadHistory(orphan, context, target) == undo::UndoFileStatus::MALFORMED);
	CHECK(undo::StepCount(target) == 2); // untouched on failure

	// Disconnected m_RedoChild: root has m_FirstChild = NO_STEP but m_RedoChild = 1.
	std::vector<u8> badRedo = bytes;
	std::memcpy(badRedo.data() + rootFirstChildOffset, &noStep, sizeof(noStep));
	SealUndoFile(badRedo);
	CHECK(undo::ReadHistory(badRedo, context, target) == undo::UndoFileStatus::MALFORMED);
	CHECK(undo::StepCount(target) == 2);
}

// A change whose payload would take the arena past 4 GB (offsets are u32) is refused without a crash: the edit stays in the
// document, it is not recorded, so it cannot be undone, the document no longer counts as saved, and the history counts the
// refusal so the panel can say so. The sizes are only spans over reserved address space: the guard answers before any byte is
// read.
TEST_CASE("AChangePastTheFourGigabyteLimitIsKeptButNotUndoable")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	SetValue(history, counter, 10, "Fits");
	history.m_Saved = history.m_Current;
	REQUIRE(!undo::IsModified(history));
	const u32 stepsBefore = undo::StepCount(history);
	const u64 bytesBefore = undo::HistoryBytes(history);

	const HugeMemory hugeMemory;

	// Without the memory the limit is not tested, so the test fails.
	REQUIRE_MESSAGE(hugeMemory.m_Bytes != nullptr, "1 GiB of address space is not available to this test");
	const std::span<const u8> huge(static_cast<const u8*>(hugeMemory.m_Bytes), HALF_OF_THE_LIMIT);
	undo::BeginStep(history, "Too large");
	undo::ChangeDesc desc;
	desc.m_Domain = &undo::OBJECT_FIELDS;
	desc.m_Offset = offsetof(Counter, m_Value);
	undo::RecordChange(history, desc, huge, huge);
	counter.m_Value = 99; // the caller changed the document before it recorded
	CHECK(undo::EndStep(history) == undo::UndoError::NONE);

	CHECK(counter.m_Value == 99); // the edit stays
	CHECK(history.m_RefusedChangeCount == 1);
	CHECK(undo::IsModified(history));
	CHECK(undo::HistoryBytes(history) == bytesBefore); // nothing was written to the arena
	CHECK(undo::StepCount(history) == stepsBefore); // the empty step is dropped, not left as a step that undoes nothing

	// The history still works for what it did record.
	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 0);
	REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
	CHECK(counter.m_Value == 10);

	// Starting over: the new root is the document as it is, so there is nothing refused any more.
	undo::ClearHistory(history, bindings);
	CHECK(history.m_RefusedChangeCount == 0);
}

// Dropping old steps does not make a refused edit undoable: the count the history panel warns with survives PruneHistory.
TEST_CASE("PruningKeepsTheCountOfRefusedChanges")
{
	undo::UndoHistory history = undo::CreateHistory();
	Counter counter;
	const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, counter) };
	const HugeMemory hugeMemory;
	REQUIRE_MESSAGE(hugeMemory.m_Bytes != nullptr, "1 GiB of address space is not available to this test");
	const std::span<const u8> huge(static_cast<const u8*>(hugeMemory.m_Bytes), HALF_OF_THE_LIMIT);
	undo::BeginStep(history, "Too large");
	undo::ChangeDesc desc;
	desc.m_Domain = &undo::OBJECT_FIELDS;
	desc.m_Offset = offsetof(Counter, m_Value);
	undo::RecordChange(history, desc, huge, huge);
	REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	REQUIRE(history.m_RefusedChangeCount == 1);

	SetValue(history, counter, 10, "First");
	SetValue(history, counter, 20, "Second");
	SetValue(history, counter, 30, "Third");
	undo::SetStepLimit(history, 2);
	REQUIRE(undo::PruneHistory(history, bindings) == 1);
	CHECK(history.m_RefusedChangeCount == 1);
}

namespace
{
	// Three values written by one step, and a script of the writes the domain refuses.
	struct ScriptedValues
	{
		i32 m_Values[3] = {};
		// Index of the value whose first write is refused (the failure that starts the rollback), or -1.
		i32 m_RefusedFirst = -1;
		// Index of the value whose write is refused once the first refusal happened (the rollback's own failure), or -1.
		i32 m_RefusedAfter = -1;
		bool m_HasRefusedFirst = false;
	};

	undo::UndoError ApplyScriptedChange
	(
		void* context,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		MARK_UNUSED(history);
		ScriptedValues& values = *static_cast<ScriptedValues*>(context);
		const i32 index = static_cast<i32>(change.m_Offset);

		if (!values.m_HasRefusedFirst && index == values.m_RefusedFirst)
		{
			values.m_HasRefusedFirst = true;

			return undo::UndoError::APPLY_FAILED;
		}

		if (values.m_HasRefusedFirst && index == values.m_RefusedAfter)
		{
			return undo::UndoError::APPLY_FAILED;
		}

		values.m_Values[index] = direction == undo::ApplyDirection::APPLY ? 1 : 0;

		return undo::UndoError::NONE;
	}

	const undo::ChangeDomain SCRIPTED_VALUES =
	{
		.m_Name = "scripted values",
		.m_Apply = &ApplyScriptedChange,
	};

	// A step that sets the three values from 0 to 1, oldest change first.
	void RecordThreeValues(undo::UndoHistory& history)
	{
		const u8 before = 0;
		const u8 after = 1;
		undo::BeginStep(history, "Set three values");

		for (u32 index = 0; index < 3; ++index)
		{
			undo::ChangeDesc desc;
			desc.m_Domain = &SCRIPTED_VALUES;
			desc.m_Offset = index;
			undo::RecordChange(history, desc, { &before, 1 }, { &after, 1 });
		}

		REQUIRE(undo::EndStep(history) == undo::UndoError::NONE);
	}
} // namespace

// Undo reverts the changes newest first. Here the domain refuses the middle one, and the rollback (applying the newest
// one again) is refused too. The state then holds neither side of the step, and the caller must be told so: handing back
// the first refusal alone says "the state was kept", which is false.
TEST_CASE("ASecondRefusalDuringTheRollbackIsReported")
{
	undo::UndoHistory history = undo::CreateHistory();
	ScriptedValues values;
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &SCRIPTED_VALUES, .m_Context = &values },
	};

	RecordThreeValues(history);
	values =
	{
		.m_Values = { 1, 1, 1 },
	};

	values.m_RefusedFirst = 1;
	values.m_RefusedAfter = 2;

	CHECK(undo::Undo(history, bindings) == undo::UndoError::ROLLBACK_FAILED);
	CHECK(history.m_Current == 1); // the step stays current: the history did not move
	CHECK((values.m_Values[0] == 1 && values.m_Values[1] == 1 && values.m_Values[2] == 0)); // the half written state
}

// The same walk when the rollback succeeds: the state is as it was and the error is the plain refusal.
TEST_CASE("ARefusalWithAGoodRollbackKeepsTheState")
{
	undo::UndoHistory history = undo::CreateHistory();
	ScriptedValues values;
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &SCRIPTED_VALUES, .m_Context = &values },
	};

	RecordThreeValues(history);
	values =
	{
		.m_Values = { 1, 1, 1 },
	};

	values.m_RefusedFirst = 1;

	CHECK(undo::Undo(history, bindings) == undo::UndoError::APPLY_FAILED);
	CHECK((values.m_Values[0] == 1 && values.m_Values[1] == 1 && values.m_Values[2] == 1));
	CHECK(history.m_Current == 1);
}

// Redo applies oldest first: the refusal of the middle change, then of the first one in the rollback.
TEST_CASE("ASecondRefusalDuringARedoRollbackIsReported")
{
	undo::UndoHistory history = undo::CreateHistory();
	ScriptedValues values;
	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &SCRIPTED_VALUES, .m_Context = &values },
	};

	RecordThreeValues(history);
	values =
	{
		.m_Values = { 1, 1, 1 },
	};

	REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
	values.m_RefusedFirst = 1;
	values.m_RefusedAfter = 0;

	CHECK(undo::Redo(history, bindings) == undo::UndoError::ROLLBACK_FAILED);
	CHECK(history.m_Current == undo::ROOT_STEP);
}

// Every frame of the drag reaches one byte past the patch before it, so each is recorded as one patch over all it touches:
// one change per frame, and undo and redo still restore the bytes exactly.
TEST_CASE("OverlappingPatchesOfOneDragUndoAndRedoExactly")
{
	for (const u32 count : { 1u, 10u, 100u })
	{
		undo::UndoHistory history = undo::CreateHistory();
		OverlapBuffer buffer;
		const OverlapBuffer untouched = buffer;
		const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, buffer) };
		WriteOverlapPatches(history, buffer, count);
		const OverlapBuffer written = buffer;
		CHECK(undo::StepCount(history) == 2);
		CHECK(history.m_Changes.size() == count);
		REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
		CHECK(std::memcmp(&buffer, &untouched, sizeof(buffer)) == 0);
		REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
		CHECK(std::memcmp(&buffer, &written, sizeof(buffer)) == 0);
	}
}

// What one frame of a long drag costs when its patches overlap (the scan over the step's changes), and what the check that
// drops a drag ending on its start costs (a scan of the step's changes for every byte). The numbers are printed; with
// PRISMLAB_TIMING_CHECKS=1 in an optimised build the largest case also runs (1000 frames) and a generous limit applies.
TEST_CASE("OverlappingPatchesOfOneDragCostPerRecordAndPerDropCheck")
{
#ifdef NDEBUG
	const char* const timingChecks = std::getenv("PRISMLAB_TIMING_CHECKS");
	const bool isTimingCompared = timingChecks != nullptr && std::strcmp(timingChecks, "1") == 0;
#else
	const bool isTimingCompared = false;
#endif
	// Generous: a machine under load must not flip the result; the printed numbers are the measurement.
	constexpr f64 LIMIT_MICROSECONDS_PER_RECORD = 1000.0;
	constexpr f64 LIMIT_DROP_CHECK_MILLISECONDS = 10000.0;
	constexpr f64 MICROSECONDS_PER_MILLISECOND = 1000.0;
	std::vector<u32> counts = { 1, 10, 100 };

	if (isTimingCompared)
	{
		counts.push_back(LARGEST_OVERLAP_PATCH_COUNT);
	}

	for (const u32 count : counts)
	{
		undo::UndoHistory history = undo::CreateHistory();
		OverlapBuffer buffer;
		const OverlapBuffer untouched = buffer;
		const undo::DomainBinding bindings[] = { undo::BindObject(&undo::OBJECT_FIELDS, buffer) };
		std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		WriteOverlapPatches(history, buffer, count);
		const f64 recordMs = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();

		// Writing zeros back fits inside the last patch, so it merges in place and leaves the drag ending on its start.
		for (u32 k = 0; k < count; ++k)
		{
			WriteOverlapPatch(history, buffer, k, 0);
		}

		start = std::chrono::steady_clock::now();
		const bool isDropped = undo::DropUnchangedStep(history, bindings);
		const f64 dropMs = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
		CHECK(isDropped);
		CHECK(undo::StepCount(history) == 1);
		CHECK(std::memcmp(&buffer, &untouched, sizeof(buffer)) == 0);
		std::printf
		(
			"undo overlapping patches: %5u frames | record %10.4f ms = %9.3f us each | drop check %10.4f ms\n",
			count,
			recordMs,
			recordMs * MICROSECONDS_PER_MILLISECOND / count,
			dropMs
		);

		if (isTimingCompared)
		{
			CHECK(recordMs * MICROSECONDS_PER_MILLISECOND / count < LIMIT_MICROSECONDS_PER_RECORD);
			CHECK(dropMs < LIMIT_DROP_CHECK_MILLISECONDS);
		}
	}
}
