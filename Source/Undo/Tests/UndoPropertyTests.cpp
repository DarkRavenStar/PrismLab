// Source/Undo/Tests/UndoPropertyTests.cpp
// Property-based invariants of the undo tree.
//
// How it works:
//   - A seeded generator drives random Push, Undo, Redo, Earlier, Later, JumpToStep and a saved-form round trip.
//   - A branch from a middle state follows by pushing after a jump.
//   - Same seeds, same run: no std::random_device.
//
// Checked after every step:
//   - The model equals the state the active node should hold, a ground-truth snapshot kept per step.
//   - CanUndo / CanRedo equal what the tree shape says.
//   - A save then load keeps the whole tree.

#include <cstddef>
#include <cstring>
#include <span>
#include <vector>

#include "doctest/doctest.h"

#include "Undo/UndoFile.h"
#include "Undo/UndoHistory.h"

namespace
{
	constexpr u32 SEQUENCE_COUNT = 1200;
	constexpr u32 OPERATIONS_PER_SEQUENCE = 24;
	constexpr u64 SEED_BASE = 0x9e3779b97f4a7c15ull;
	constexpr u32 MODEL_FIELD_COUNT = 4;
	constexpr u32 VALUE_RANGE = 1000;
	constexpr u32 OPERATION_TYPE_COUNT = 8;
	constexpr u32 MAX_NAVIGATION_COUNT = 4;
	constexpr u64 DOCUMENT_HASH = 0x5eed;
	// every 5th sequence also saves and loads after each operation
	constexpr u32 ROUND_TRIP_EVERY = 5;

	// The data under undo: a few integers, patched as plain bytes.
	struct Model
	{
		i32 m_Fields[MODEL_FIELD_COUNT] = {};
	};

	// splitmix64: a full-period 64-bit sequence from one seed, the same on every platform.
	struct SplitMix
	{
		u64 m_State = 0;

		u64 Next()
		{
			m_State += SEED_BASE;
			u64 mixed = m_State;
			mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ull;
			mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebull;

			return mixed ^ (mixed >> 31);
		}

		u32 Below(u32 limit)
		{
			return static_cast<u32>(Next() % limit);
		}
	};

	// One sequence: the history, the live model, and the state every step must leave the model in.
	struct Fixture
	{
		undo::UndoHistory m_History = undo::CreateHistory();
		Model m_Model;
		std::vector<Model> m_StepStates; // by step row: the model after that step
		SplitMix m_Random;
	};

	bool SameModel(const Model& a, const Model& b)
	{
		return std::memcmp(&a, &b, sizeof(Model)) == 0;
	}

	undo::DomainBinding Bind(Fixture& fixture)
	{
		return undo::BindObject(&undo::OBJECT_FIELDS, fixture.m_Model);
	}

	// Edits one random field as one step and remembers the state it leaves.
	void Push(Fixture& fixture)
	{
		const u32 field = fixture.m_Random.Below(MODEL_FIELD_COUNT);
		const i32 oldValue = fixture.m_Model.m_Fields[field];
		const i32 newValue = static_cast<i32>(fixture.m_Random.Below(VALUE_RANGE)) + 1 + oldValue;
		undo::BeginStep(fixture.m_History, "Push");
		undo::ChangeDesc desc;
		desc.m_Domain = &undo::OBJECT_FIELDS;
		desc.m_Offset = static_cast<u32>(offsetof(Model, m_Fields) + field * sizeof(i32));
		desc.m_Path = "m_Fields";
		fixture.m_Model.m_Fields[field] = newValue;
		undo::RecordChange
		(
			fixture.m_History,
			desc,
			{ reinterpret_cast<const u8*>(&oldValue), sizeof(i32) },
			{ reinterpret_cast<const u8*>(&newValue), sizeof(i32) }
		);

		REQUIRE(undo::EndStep(fixture.m_History) == undo::UndoError::NONE);
		fixture.m_StepStates.push_back(fixture.m_Model);
		REQUIRE(fixture.m_StepStates.size() == undo::StepCount(fixture.m_History));
	}

	// What CanUndo / CanRedo must say, read from the step rows only.
	void CheckTopology(const Fixture& fixture)
	{
		const undo::UndoHistory& history = fixture.m_History;
		const undo::UndoStep& current = history.m_Steps[history.m_Current];
		REQUIRE(undo::CanUndo(history) == (current.m_Parent != undo::NO_STEP));
		REQUIRE(undo::CanRedo(history) == (current.m_FirstChild != undo::NO_STEP));

		if (current.m_FirstChild != undo::NO_STEP)
		{
			REQUIRE(history.m_Steps[current.m_RedoChild].m_Parent == history.m_Current);
		}
	}

	// Parent links must lead to the root with one more depth per edge, and children must list their parent.
	void CheckTreeShape(const undo::UndoHistory& history)
	{
		for (u32 step = 1; step < history.m_Steps.size(); ++step)
		{
			const undo::UndoStep& row = history.m_Steps[step];
			REQUIRE(row.m_Parent < step);
			REQUIRE(row.m_Depth == history.m_Steps[row.m_Parent].m_Depth + 1);
		}

		u32 childTotal = 0;

		for (u32 step = 0; step < history.m_Steps.size(); ++step)
		{
			childTotal += undo::ChildCount(history, step);
		}

		REQUIRE(childTotal + 1 == history.m_Steps.size());
	}

	// The model equals the active node's snapshot, and the topology answers match.
	void CheckInvariants(const Fixture& fixture)
	{
		const undo::UndoHistory& history = fixture.m_History;
		REQUIRE(history.m_Current < fixture.m_StepStates.size());
		// REQUIRE: a model that has left its snapshot stays wrong in every later step, so the first failure ends the
		// test and the log holds one failure with its sequence and operation (INFO) instead of thousands
		REQUIRE(SameModel(fixture.m_Model, fixture.m_StepStates[history.m_Current]));
		REQUIRE(fixture.m_StepStates.size() == undo::StepCount(history));
		CheckTopology(fixture);
		CheckTreeShape(history);
	}

	// Every loaded step row keeps the saved links, depth and label.
	void CheckLoadedMetadata(const undo::UndoHistory& saved, const undo::UndoHistory& loaded)
	{
		REQUIRE(loaded.m_Steps.size() == saved.m_Steps.size());

		for (u32 step = 0; step < saved.m_Steps.size(); ++step)
		{
			const undo::UndoStep& want = saved.m_Steps[step];
			const undo::UndoStep& have = loaded.m_Steps[step];
			CHECK(have.m_Parent == want.m_Parent);
			CHECK(have.m_FirstChild == want.m_FirstChild);
			CHECK(have.m_NextSibling == want.m_NextSibling);
			CHECK(have.m_Depth == want.m_Depth);
			CHECK(have.m_ChangeCount == want.m_ChangeCount);
			CHECK(std::strcmp(have.m_Label, want.m_Label) == 0);
		}
	}

	// The loaded tree, bound to a model at the saved state, jumps to every step and lands on that step's snapshot;
	// at the end it returns to the saved active step.
	void CheckLoadedSnapshots(const Fixture& fixture, undo::UndoHistory& loaded)
	{
		Model restarted = fixture.m_Model;
		const undo::DomainBinding binding = undo::BindObject(&undo::OBJECT_FIELDS, restarted);
		const u32 stepTotal = static_cast<u32>(fixture.m_StepStates.size());

		for (u32 step = 0; step < stepTotal; ++step)
		{
			REQUIRE(undo::JumpToStep(loaded, { &binding, 1 }, step) == undo::UndoError::NONE);
			CHECK(loaded.m_Current == step);
			CHECK(SameModel(restarted, fixture.m_StepStates[step]));
		}

		REQUIRE(undo::JumpToStep(loaded, { &binding, 1 }, fixture.m_History.m_Current) == undo::UndoError::NONE);

		CHECK(SameModel(restarted, fixture.m_Model));
	}

	// Saves the tree, loads it into a new history and compares the whole tree and the active state.
	void CheckRoundTrip(const Fixture& fixture)
	{
		const undo::ChangeDomain* const domains[] = { &undo::OBJECT_FIELDS };
		const undo::UndoFileContext context =
		{
			.m_Domains = domains,
			.m_Registry = nullptr,
			.m_DocumentHash = DOCUMENT_HASH,
		};

		std::vector<u8> bytes;
		REQUIRE(undo::WriteHistory(fixture.m_History, context, bytes) == undo::UndoFileStatus::OK);
		undo::UndoHistory loaded;
		REQUIRE(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
		CHECK(loaded.m_Steps.size() == fixture.m_History.m_Steps.size());
		CHECK(loaded.m_Changes.size() == fixture.m_History.m_Changes.size());
		CHECK(loaded.m_Current == fixture.m_History.m_Current);
		CHECK(loaded.m_Bytes == fixture.m_History.m_Bytes);
		CHECK(undo::CanUndo(loaded) == undo::CanUndo(fixture.m_History));
		CHECK(undo::CanRedo(loaded) == undo::CanRedo(fixture.m_History));
		CheckLoadedMetadata(fixture.m_History, loaded);
		CheckLoadedSnapshots(fixture, loaded);
	}

	// The error a navigation call may return for the state it was called in.
	void CheckNavigationError(const undo::UndoHistory& before, undo::UndoError error, bool isPossible)
	{
		if (isPossible)
		{
			CHECK(error == undo::UndoError::NONE);
		}
		else
		{
			CHECK(error != undo::UndoError::NONE);
			CHECK(before.m_OpenStep == undo::NO_STEP);
		}
	}

	// Earlier walks creation order down to the root; at the root it refuses and stays.
	void CheckEarlier(Fixture& fixture, std::span<const undo::DomainBinding> bindings, u32 count)
	{
		const u32 current = fixture.m_History.m_Current;
		const undo::UndoError error = undo::Earlier(fixture.m_History, bindings, count);
		CHECK(error == (current == undo::ROOT_STEP ? undo::UndoError::NOTHING_TO_UNDO : undo::UndoError::NONE));

		CHECK(fixture.m_History.m_Current == (current > count ? current - count : undo::ROOT_STEP));
	}

	// Later walks creation order up to the newest step; there it refuses and stays.
	void CheckLater(Fixture& fixture, std::span<const undo::DomainBinding> bindings, u32 count)
	{
		const u32 current = fixture.m_History.m_Current;
		const u32 last = undo::StepCount(fixture.m_History) - 1;
		const undo::UndoError error = undo::Later(fixture.m_History, bindings, count);
		CHECK(error == (current == last ? undo::UndoError::NOTHING_TO_REDO : undo::UndoError::NONE));

		CHECK(fixture.m_History.m_Current == (current + count < last ? current + count : last));
	}

	// Undo lands on the parent, Redo on the redo child; both read before the call. An impossible call refuses and stays.
	void CheckUndoRedo(Fixture& fixture, std::span<const undo::DomainBinding> bindings, bool isRedo)
	{
		const undo::UndoHistory& history = fixture.m_History;
		const u32 before = history.m_Current;
		const undo::UndoStep& row = history.m_Steps[before];
		const bool isPossible = isRedo ? undo::CanRedo(history) : undo::CanUndo(history);
		const u32 expected = isPossible ? (isRedo ? row.m_RedoChild : row.m_Parent) : before;
		const undo::UndoError error =
			isRedo
				? undo::Redo(fixture.m_History, bindings)
				: undo::Undo(fixture.m_History, bindings);

		CheckNavigationError(history, error, isPossible);
		CHECK(history.m_Current == expected);
	}

	void Navigate(Fixture& fixture, u32 operation)
	{
		const undo::DomainBinding binding = Bind(fixture);
		const std::span<const undo::DomainBinding> bindings(&binding, 1);
		const undo::UndoHistory& history = fixture.m_History;
		const u32 count = 1 + fixture.m_Random.Below(MAX_NAVIGATION_COUNT);
		const u32 stepTotal = undo::StepCount(history);

		switch (operation)
		{
			case 1: CheckUndoRedo(fixture, bindings, false); break;
			case 2: CheckUndoRedo(fixture, bindings, true); break;
			case 3: CheckEarlier(fixture, bindings, count); break;
			case 4: CheckLater(fixture, bindings, count); break;
			default:
				const u32 target = fixture.m_Random.Below(stepTotal);
				CHECK(undo::JumpToStep(fixture.m_History, bindings, target) == undo::UndoError::NONE);
				CHECK(history.m_Current == target);
				break;
		}
	}

	void Step(Fixture& fixture, u32 sequence)
	{
		const u32 operation = fixture.m_Random.Below(OPERATION_TYPE_COUNT);

		if (operation == 0 || operation == OPERATION_TYPE_COUNT - 1)
		{
			// a push after a jump or an undo opens a new branch from that middle state
			Push(fixture);
		}
		else
		{
			Navigate(fixture, operation);
		}

		CheckInvariants(fixture);

		if (sequence % ROUND_TRIP_EVERY == 0)
		{
			CheckRoundTrip(fixture);
		}
	}

	void RunSequence(u32 sequence)
	{
		Fixture fixture;
		fixture.m_Random.m_State = SEED_BASE * (sequence + 1);
		fixture.m_StepStates.push_back(fixture.m_Model);
		CheckInvariants(fixture);

		for (u32 operation = 0; operation < OPERATIONS_PER_SEQUENCE; ++operation)
		{
			INFO("sequence " << sequence << " operation " << operation);
			Step(fixture, sequence);
		}

		CheckRoundTrip(fixture);
	}
} // namespace

TEST_CASE("RandomUndoSequencesKeepTheModelAndTheTreeConsistent")
{
	for (u32 sequence = 0; sequence < SEQUENCE_COUNT; ++sequence)
	{
		RunSequence(sequence);
	}
}

TEST_CASE("TheGeneratorGivesTheSameSequenceForTheSameSeed")
{
	SplitMix first;
	SplitMix second;
	first.m_State = second.m_State = 42;

	for (u32 i = 0; i < 16; ++i)
	{
		CHECK(first.Next() == second.Next());
	}
}

// Two equal generators agree even when both are wrong: the values of the splitmix64 reference for seed 42 pin the sequence.
TEST_CASE("TheGeneratorMatchesTheReferenceSequence")
{
	SplitMix generator;
	generator.m_State = 42;
	CHECK(generator.Next() == 0xbdd732262feb6e95ull);
	CHECK(generator.Next() == 0x28efe333b266f103ull);
	CHECK(generator.Next() == 0x47526757130f9f52ull);
}

// A jump whose apply fails part way (a binding that is too short for the last field refuses every change that writes it) stops
// on a whole step: the model equals that step's snapshot, nothing stays open, and a jump with the whole binding then reaches
// the target.
TEST_CASE("AJumpThatFailsPartWayLeavesTheModelOnAWholeStep")
{
	constexpr u32 FAILURE_SEQUENCE_COUNT = 200;
	constexpr u32 PUSHES_PER_SEQUENCE = 12;
	constexpr u32 JUMPS_PER_SEQUENCE = 8;
	constexpr u32 FAILURE_SEED_OFFSET = 100000; // keeps these sequences apart from the seeds of the main property test
	u32 failedJumpCount = 0;

	for (u32 sequence = 0; sequence < FAILURE_SEQUENCE_COUNT; ++sequence)
	{
		Fixture fixture;
		fixture.m_Random.m_State = SEED_BASE * (sequence + FAILURE_SEED_OFFSET + 1);
		fixture.m_StepStates.push_back(fixture.m_Model);

		for (u32 push = 0; push < PUSHES_PER_SEQUENCE; ++push)
		{
			Push(fixture);
		}

		const undo::DomainBinding whole = Bind(fixture);
		undo::DomainBinding shortened = whole;
		shortened.m_ObjectSize = static_cast<u32>((MODEL_FIELD_COUNT - 1) * sizeof(i32)); // the last field lies outside

		for (u32 jump = 0; jump < JUMPS_PER_SEQUENCE; ++jump)
		{
			INFO("sequence " << sequence << " jump " << jump);
			const u32 target = fixture.m_Random.Below(undo::StepCount(fixture.m_History));
			const undo::UndoError error = undo::JumpToStep(fixture.m_History, { &shortened, 1 }, target);
			CHECK((error == undo::UndoError::NONE || error == undo::UndoError::APPLY_FAILED));
			CHECK(fixture.m_History.m_OpenStep == undo::NO_STEP);
			REQUIRE(fixture.m_History.m_Current < fixture.m_StepStates.size());
			CHECK(SameModel(fixture.m_Model, fixture.m_StepStates[fixture.m_History.m_Current]));

			if (error == undo::UndoError::NONE)
			{
				CHECK(fixture.m_History.m_Current == target);
			}
			else
			{
				++failedJumpCount;
			}

			CheckTreeShape(fixture.m_History);
			REQUIRE(undo::JumpToStep(fixture.m_History, { &whole, 1 }, target) == undo::UndoError::NONE);
			CHECK(fixture.m_History.m_Current == target);
			CHECK(SameModel(fixture.m_Model, fixture.m_StepStates[target]));
		}
	}

	// Without a failed jump the test would only repeat the jumps of the whole binding.
	CHECK(failedJumpCount > 0);
}
