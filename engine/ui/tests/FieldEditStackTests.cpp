// engine/ui/tests/FieldEditStackTests.cpp
// Field-level undo without a window: undo restores the bytes, redo re-applies, a new edit drops the redo tail, one drag
// coalesces into one step, and a thousand edits stay within the byte budget.
#include <cstddef>
#include <cstring>

#include <test/TestFramework.h>
#include <ui/FieldEditStack.h>

namespace
{
constexpr u64 TYPE_ID = 42;
constexpr u32 EDIT_COUNT = 1000;

struct Settings
{
    f32 m_Width = 240.0f;
    u32 m_Count = 3;
};

ui::FieldEdit MakeEdit(u32 offset, const void* oldValue, const void* newValue, u32 size)
{
    ui::FieldEdit edit;
    edit.m_TypeId = TYPE_ID;
    edit.m_Offset = offset;
    edit.m_OldBytes.assign(static_cast<const u8*>(oldValue), static_cast<const u8*>(oldValue) + size);
    edit.m_NewBytes.assign(static_cast<const u8*>(newValue), static_cast<const u8*>(newValue) + size);
    return edit;
}

ui::FieldEdit WidthEdit(f32 from, f32 to)
{
    return MakeEdit(offsetof(Settings, m_Width), &from, &to, sizeof(f32));
}
}  // namespace

TEST_CASE(FieldEditUndoRestoresAndRedoReapplies)
{
    Settings settings;
    ui::FieldEditStack stack;
    const ui::FieldEdit edit = WidthEdit(240.0f, 300.0f);
    ui::ApplyFieldEdit(&settings, edit, true);
    ui::PushFieldEdit(stack, edit);
    TEST_CHECK(settings.m_Width == 300.0f);
    TEST_CHECK(ui::UndoFieldEdit(stack, &settings));
    TEST_CHECK(settings.m_Width == 240.0f);
    TEST_CHECK(!ui::UndoFieldEdit(stack, &settings));
    TEST_CHECK(ui::RedoFieldEdit(stack, &settings));
    TEST_CHECK(settings.m_Width == 300.0f);
    TEST_CHECK(!ui::RedoFieldEdit(stack, &settings));
}

TEST_CASE(FieldEditNewEditDropsTheRedoTail)
{
    Settings settings;
    ui::FieldEditStack stack;
    ui::PushFieldEdit(stack, WidthEdit(240.0f, 250.0f));
    ui::PushFieldEdit(stack, WidthEdit(250.0f, 260.0f));
    settings.m_Width = 260.0f;
    TEST_CHECK(ui::UndoFieldEdit(stack, &settings));
    TEST_CHECK(settings.m_Width == 250.0f);
    TEST_CHECK(ui::CanRedoFieldEdit(stack));
    ui::PushFieldEdit(stack, WidthEdit(250.0f, 270.0f));
    TEST_CHECK(!ui::CanRedoFieldEdit(stack));
    TEST_CHECK(stack.m_Records.size() == 2);
    TEST_CHECK(stack.m_Bytes.size() == 2 * 2 * sizeof(f32));  // the dropped record's bytes are gone too
}

TEST_CASE(FieldEditCoalescesOneDragIntoOneStep)
{
    Settings settings;
    ui::FieldEditStack stack;
    constexpr u64 DRAG_KEY = 7;
    f32 value = 240.0f;
    for (u32 frame = 0; frame < 10; ++frame)
    {
        const f32 next = value + 1.0f;
        ui::ApplyFieldEdit(&settings, WidthEdit(value, next), true);
        ui::PushFieldEdit(stack, WidthEdit(value, next), DRAG_KEY);
        value = next;
    }
    TEST_CHECK(stack.m_Records.size() == 1);
    TEST_CHECK(settings.m_Width == 250.0f);
    TEST_CHECK(ui::UndoFieldEdit(stack, &settings));
    TEST_CHECK(settings.m_Width == 240.0f);  // back to the value before the whole drag
    // A different field does not merge into it.
    const u32 oldCount = 3;
    const u32 newCount = 4;
    ui::PushFieldEdit(stack, MakeEdit(offsetof(Settings, m_Count), &oldCount, &newCount, sizeof(u32)), DRAG_KEY);
    TEST_CHECK(stack.m_Records.size() == 1);  // the undone width record was the redo tail: dropped, then this one pushed
}

TEST_CASE(FieldEditHistoryMemoryIsBounded)
{
    ui::FieldEditStack stack;
    for (u32 i = 0; i < EDIT_COUNT; ++i)
    {
        ui::PushFieldEdit(stack, WidthEdit(static_cast<f32>(i), static_cast<f32>(i + 1)));
    }
    TEST_CHECK(stack.m_Records.size() == EDIT_COUNT);
    const u64 budget = static_cast<u64>(EDIT_COUNT) * (sizeof(ui::FieldEditRecord) + 2 * sizeof(f32));
    TEST_CHECK(ui::FieldEditStackBytes(stack) <= budget);
}
