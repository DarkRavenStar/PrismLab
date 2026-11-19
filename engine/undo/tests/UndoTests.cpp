// engine/undo/tests/UndoTests.cpp
// The undo tree without a window: branches are kept, Redo follows the branch you came from, jumps across branches,
// Earlier / Later by creation order, time jumps, coalescing, cancel, the saved state, reflected round trips (every field
// kind), rows diffs, the history panel rows, and the release hook.
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include <reflect/Registry.h>
#include <test/TestFramework.h>
#include <undo/HistoryRows.h>
#include <undo/UndoHistory.h>
#include <undo/UndoReflect.h>
#include <undo/UndoRows.h>

#include "UndoTestTypes.h"

REFLECT_DECLARE_MODULE(engine_undo_tests);

namespace
{
// The data the navigation tests edit: one integer, so the state after any jump is easy to check.
struct Counter
{
    i32 m_Value = 0;
};

// Sets the counter as one undo step, recording the old and new bytes as a byte patch of the OBJECT_FIELDS domain.
void SetValue(undo::UndoHistory& history, Counter& counter, i32 value, const char* label, u64 coalesceKey = undo::NO_COALESCE_KEY)
{
    undo::BeginStep(history, label, coalesceKey);
    undo::ChangeDesc desc;
    desc.m_Domain = &undo::OBJECT_FIELDS;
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
        REFLECT_MODULE_FUNCTION(engine_undo_tests)(newRegistry);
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
    return a.m_Roughness == b.m_Roughness && a.m_IsVisible == b.m_IsVisible && a.m_Blend == b.m_Blend &&
           a.m_Base.m_Red == b.m_Base.m_Red && a.m_Base.m_Green == b.m_Base.m_Green && a.m_Base.m_Blue == b.m_Base.m_Blue &&
           std::memcmp(a.m_Weights, b.m_Weights, sizeof(a.m_Weights)) == 0 && a.m_Name == b.m_Name && a.m_Layers == b.m_Layers;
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

u32 g_ReleasedCount = 0;

void CountRelease(void*, const undo::UndoHistory&, const undo::UndoChange&)
{
    ++g_ReleasedCount;
}

const undo::ChangeDomain COUNTED_FIELDS = { .m_Name = "counted fields", .m_Release = &CountRelease };
}  // namespace

TEST_CASE(UndoAfterEditKeepsTheOldBranch)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &counter } };
    BuildBranchedHistory(history, counter, bindings);
    TEST_CHECK(undo::StepCount(history) == 5);  // root + 4 steps: nothing was thrown away
    TEST_CHECK(history.m_Current == 4 && counter.m_Value == 40);
    TEST_CHECK(history.m_Steps[4].m_Parent == 2 && history.m_Steps[3].m_Parent == 2);
    TEST_CHECK(undo::ChildCount(history, 2) == 2);
    TEST_CHECK(history.m_Steps[2].m_FirstChild == 4 && history.m_Steps[4].m_NextSibling == 3);
    TEST_CHECK(!undo::CanRedo(history));
    TEST_CHECK(std::strcmp(undo::UndoLabel(history), "Connect") == 0);
}

TEST_CASE(RedoFollowsTheBranchYouCameFrom)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &counter } };
    BuildBranchedHistory(history, counter, bindings);
    TEST_REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(counter.m_Value == 20);
    TEST_REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(counter.m_Value == 40);  // the newer branch, the one just undone
    // Visit the old branch, come back up: Redo now goes down the old branch.
    TEST_REQUIRE(undo::JumpToStep(history, bindings, 3) == undo::UndoError::NONE);
    TEST_CHECK(counter.m_Value == 30);
    TEST_REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
    TEST_REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(counter.m_Value == 30 && history.m_Current == 3);
    // SelectRedoChild switches the branch without moving.
    TEST_REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(undo::SelectRedoChild(history, 2, 4) == undo::UndoError::NONE);
    TEST_CHECK(std::strcmp(undo::RedoLabel(history), "Connect") == 0);
    TEST_CHECK(undo::SelectRedoChild(history, 2, 1) == undo::UndoError::NO_SUCH_STEP);
}

TEST_CASE(JumpAcrossBranchesEqualsReplaying)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &counter } };
    BuildBranchedHistory(history, counter, bindings);
    const i32 expected[] = { 0, 10, 20, 30, 40 };
    const u32 order[] = { 3, 0, 4, 1, 3, 4, 2 };
    for (u32 step : order)
    {
        TEST_REQUIRE(undo::JumpToStep(history, bindings, step) == undo::UndoError::NONE);
        TEST_CHECK(history.m_Current == step && counter.m_Value == expected[step]);
    }
    TEST_CHECK(undo::JumpToStep(history, bindings, 9) == undo::UndoError::NO_SUCH_STEP);
    TEST_CHECK(undo::CommonAncestor(history, 3, 4) == 2);
}

TEST_CASE(EarlierAndLaterWalkCreationOrder)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &counter } };
    BuildBranchedHistory(history, counter, bindings);
    TEST_REQUIRE(undo::Earlier(history, bindings, 1) == undo::UndoError::NONE);  // g-: 4 -> 3, another branch
    TEST_CHECK(history.m_Current == 3 && counter.m_Value == 30);
    TEST_REQUIRE(undo::Earlier(history, bindings, 10) == undo::UndoError::NONE);
    TEST_CHECK(history.m_Current == 0 && counter.m_Value == 0);
    TEST_CHECK(undo::Earlier(history, bindings, 1) == undo::UndoError::NOTHING_TO_UNDO);
    TEST_REQUIRE(undo::Later(history, bindings, 2) == undo::UndoError::NONE);
    TEST_CHECK(history.m_Current == 2 && counter.m_Value == 20);
    TEST_REQUIRE(undo::Later(history, bindings, 10) == undo::UndoError::NONE);
    TEST_CHECK(history.m_Current == 4 && counter.m_Value == 40);
    TEST_CHECK(undo::Later(history, bindings, 1) == undo::UndoError::NOTHING_TO_REDO);
}

TEST_CASE(JumpToTimeFindsTheNewestStepAtThatTime)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &counter } };
    BuildBranchedHistory(history, counter, bindings);
    // The rows are plain data: give the steps known times (seconds apart) instead of waiting.
    const u64 times[] = { 0, 1000, 2000, 3000, 4000 };
    for (u32 i = 0; i < 5; ++i)
    {
        history.m_Steps[i].m_TimeMs = times[i];
    }
    TEST_REQUIRE(undo::JumpToTime(history, bindings, 2500) == undo::UndoError::NONE);
    TEST_CHECK(history.m_Current == 2);
    TEST_REQUIRE(undo::JumpToTime(history, bindings, 0) == undo::UndoError::NONE);
    TEST_CHECK(history.m_Current == 0 && counter.m_Value == 0);
    TEST_REQUIRE(undo::JumpToTime(history, bindings, 99999) == undo::UndoError::NONE);
    TEST_CHECK(history.m_Current == 4);
}

TEST_CASE(CoalescingMergesOneDragIntoOneStep)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &counter } };
    constexpr u64 DRAG_KEY = 7;
    for (i32 value = 1; value <= 50; ++value)
    {
        SetValue(history, counter, value, "Drag", DRAG_KEY);
    }
    TEST_CHECK(undo::StepCount(history) == 2 && history.m_Changes.size() == 1);
    TEST_REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(counter.m_Value == 0);
    TEST_REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(counter.m_Value == 50);
    // After a navigation the same key starts a new step; so it does after EndCoalescing (mouse release).
    SetValue(history, counter, 60, "Drag", DRAG_KEY);
    TEST_CHECK(undo::StepCount(history) == 3);
    SetValue(history, counter, 65, "Drag", DRAG_KEY);
    TEST_CHECK(undo::StepCount(history) == 3);
    undo::EndCoalescing(history);
    SetValue(history, counter, 70, "Drag", DRAG_KEY);
    TEST_CHECK(undo::StepCount(history) == 4);
    // The saved state is never reopened.
    undo::MarkSaved(history);
    SetValue(history, counter, 80, "Drag", DRAG_KEY);
    TEST_CHECK(undo::StepCount(history) == 5 && undo::IsModified(history));
}

TEST_CASE(CoalescingTakesNewBytesOfAnotherSize)
{
    undo::UndoHistory history = undo::CreateHistory();
    undo_test::Material material;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &material } };
    const reflect::FieldInfo* name = reflect::FindField(MaterialType(), "m_Name");
    TEST_REQUIRE(name != nullptr);
    constexpr u64 TYPING_KEY = 3;
    for (const char* text : { "c", "co", "cop", "copp" })
    {
        const std::string before = material.m_Name;
        material.m_Name = text;
        undo::BeginStep(history, "Rename", TYPING_KEY);
        undo::RecordFieldChange(history, &undo::OBJECT_FIELDS, {}, *name, name->m_Offset, &before, &material.m_Name);
        undo::EndStep(history);
    }
    TEST_CHECK(undo::StepCount(history) == 2 && history.m_Changes.size() == 1);
    TEST_REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(material.m_Name == "copper");
    TEST_REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(material.m_Name == "copp");
}

TEST_CASE(EmptyStepsAndCancelLeaveNoStep)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &COUNTED_FIELDS, &counter } };
    undo::BeginStep(history, "Nothing");
    TEST_CHECK(undo::EndStep(history) == undo::UndoError::NONE);
    TEST_CHECK(undo::StepCount(history) == 1 && !undo::CanUndo(history));
    TEST_CHECK(undo::EndStep(history) == undo::UndoError::NO_OPEN_STEP);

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
    TEST_CHECK(undo::Undo(history, bindings) == undo::UndoError::STEP_IS_OPEN);
    TEST_CHECK(undo::CancelStep(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(counter.m_Value == 0 && undo::StepCount(history) == 1 && history.m_Changes.empty() && history.m_Bytes.empty());
    TEST_CHECK(g_ReleasedCount == 1);
    TEST_CHECK(!undo::IsStepOpen(history) && undo::CancelStep(history, bindings) == undo::UndoError::NO_OPEN_STEP);
}

TEST_CASE(UnboundDomainChangesNothing)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    SetValue(history, counter, 5, "Set");
    TEST_CHECK(undo::Undo(history, {}) == undo::UndoError::UNBOUND_DOMAIN);
    TEST_CHECK(counter.m_Value == 5 && history.m_Current == 1);
}

TEST_CASE(SavedStateMakesModified)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &counter } };
    TEST_CHECK(!undo::IsModified(history));
    SetValue(history, counter, 1, "One");
    TEST_CHECK(undo::IsModified(history));
    undo::MarkSaved(history);
    TEST_CHECK(!undo::IsModified(history));
    undo::Undo(history, bindings);
    TEST_CHECK(undo::IsModified(history));
    undo::Redo(history, bindings);
    TEST_CHECK(!undo::IsModified(history));
}

TEST_CASE(ClearHistoryReleasesEveryChange)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &COUNTED_FIELDS, &counter } };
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
    TEST_CHECK(undo::StepCount(history) == 4);  // a change outside a step is its own step
    g_ReleasedCount = 0;
    undo::ClearHistory(history, bindings);
    TEST_CHECK(g_ReleasedCount == 3 && undo::StepCount(history) == 1 && !undo::CanUndo(history) && counter.m_Value == 3);
}

TEST_CASE(ReflectedDiffRoundTripsEveryFieldKind)
{
    undo::UndoHistory history = undo::CreateHistory();
    undo_test::Material material;
    material.m_Layers = { 1, 2 };
    material.m_Tags = { "metal" };
    const undo_test::Material before = material;
    material.m_Roughness = 0.25f;
    material.m_IsVisible = false;
    material.m_Blend = undo_test::Blend::MULTIPLY;
    material.m_Base.m_Green = 0.75f;
    material.m_Weights[2] = 0.5f;
    material.m_Name = "brushed copper";
    material.m_Layers = { 4, 5, 6 };
    material.m_Tags.push_back("rough");  // a vector of strings cannot be recorded as bytes: skipped, and said so
    const undo_test::Material after = material;
    undo::BeginStep(history, "Edit material");
    const undo::RecordedDiff diff = undo::RecordReflectedDiff(history, &undo::OBJECT_FIELDS, {}, MaterialType(), &before, &after);
    undo::EndStep(history);
    TEST_CHECK(diff.m_ChangeCount == 7);
    TEST_CHECK(diff.m_SkippedCount == 1);
    TEST_CHECK(std::strcmp(history.m_Changes[3].m_Path, "m_Base.m_Green") == 0);
    TEST_CHECK(history.m_Changes[0].m_ValueType != nullptr && std::strcmp(history.m_Changes[0].m_ValueType->m_Name, "f32") == 0);
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &material } };
    TEST_REQUIRE(undo::Undo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(SameMaterial(material, before));
    TEST_REQUIRE(undo::Redo(history, bindings) == undo::UndoError::NONE);
    TEST_CHECK(SameMaterial(material, after));
    TEST_CHECK(!undo::IsTriviallyCopyable(MaterialType()));
    TEST_CHECK(undo::IsTriviallyCopyable(*reflect::FindType(TestRegistry(), "undo_test::Color")));
}

TEST_CASE(RowsDiffRecordsChangedRangesAndWholeTables)
{
    struct Row
    {
        f32 m_X = 0.0f;
        f32 m_Y = 0.0f;
        u32 m_Flags = 0;
    };
    constexpr u16 ROW_TABLE = 0;
    static const undo::ChangeDomain ROWS = { .m_Name = "rows" };
    undo::UndoHistory history = undo::CreateHistory();
    std::vector<Row> rows(4);
    std::vector<Row> before = rows;
    rows[2].m_Y = 3.0f;
    undo::BeginStep(history, "Move");
    TEST_CHECK(undo::RecordRowsDiff(history, &ROWS, ROW_TABLE, "rows", std::span<const Row>(before), std::span<const Row>(rows)) == 1);
    undo::EndStep(history);
    // Only the bytes that differ are kept: inside m_Y (0.0f and 3.0f share their low bytes).
    const undo::UndoChange& moved = history.m_Changes[0];
    TEST_CHECK(moved.m_TargetIndex == 2 && moved.m_Offset >= offsetof(Row, m_Y) && moved.m_Offset + moved.m_NewSize <= offsetof(Row, m_Y) + sizeof(f32));
    before = rows;
    rows.push_back({ 9.0f, 9.0f, 1 });
    undo::BeginStep(history, "Add");
    undo::RecordRowsDiff(history, &ROWS, ROW_TABLE, "rows", std::span<const Row>(before), std::span<const Row>(rows));
    undo::EndStep(history);
    TEST_CHECK(history.m_Changes[1].m_TargetIndex == undo::WHOLE_TABLE);
    // Write back through ApplyRowsChange, newest step first.
    TEST_CHECK(undo::ApplyRowsChange(rows, history, history.m_Changes[1], undo::ApplyDirection::REVERT) == undo::UndoError::NONE);
    TEST_CHECK(rows.size() == 4);
    TEST_CHECK(undo::ApplyRowsChange(rows, history, history.m_Changes[0], undo::ApplyDirection::REVERT) == undo::UndoError::NONE);
    TEST_CHECK(rows[2].m_Y == 0.0f);
}

TEST_CASE(HistoryRowsGiveEachBranchAColumn)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    const undo::DomainBinding bindings[] = { { &undo::OBJECT_FIELDS, &counter } };
    BuildBranchedHistory(history, counter, bindings);
    undo::MarkSaved(history);
    std::vector<undo::HistoryRow> rows;
    const u32 columns = undo::BuildHistoryRows(history, rows);
    TEST_REQUIRE(rows.size() == 5);
    TEST_CHECK(columns == 2);
    TEST_CHECK(rows[0].m_Step == 4 && rows[0].m_Column == 1 && rows[0].m_ParentColumn == 0 && rows[0].m_IsCurrent && rows[0].m_IsSaved);
    TEST_CHECK(rows[1].m_Step == 3 && rows[1].m_Column == 0 && !rows[1].m_IsOnCurrentPath);
    TEST_CHECK(rows[2].m_Step == 2 && rows[2].m_IsOnCurrentPath && rows[4].m_Step == 0);
}

TEST_CASE(HistoryMemoryGrowsWithTheEditNotTheData)
{
    undo::UndoHistory history = undo::CreateHistory();
    Counter counter;
    for (i32 i = 0; i < 1000; ++i)
    {
        SetValue(history, counter, i, "Set");
    }
    const u64 perStep = sizeof(undo::UndoStep) + sizeof(undo::UndoChange) + 2 * sizeof(i32);
    TEST_CHECK(undo::HistoryBytes(history) <= 1001 * perStep);
    TEST_CHECK(history.m_Bytes.size() == 1000 * 2 * sizeof(i32));
}
