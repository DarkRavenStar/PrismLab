// engine/ui/src/FieldEditStack.cpp
#include <ui/FieldEditStack.h>

#include <cstring>

namespace ui
{
namespace
{
// Drops records [m_UndoCount, end) and their bytes (the arena is appended in record order).
void DropRedoTail(FieldEditStack& stack)
{
    if (stack.m_UndoCount >= stack.m_Records.size())
    {
        return;
    }
    stack.m_Bytes.resize(stack.m_Records[stack.m_UndoCount].m_ByteBegin);
    stack.m_Records.resize(stack.m_UndoCount);
}
}  // namespace

void PushFieldEdit(FieldEditStack& stack, const FieldEdit& edit, u64 coalesceKey)
{
    DropRedoTail(stack);
    const u32 size = static_cast<u32>(edit.m_NewBytes.size());
    if (coalesceKey != NO_COALESCE_KEY && !stack.m_Records.empty())
    {
        FieldEditRecord& last = stack.m_Records.back();
        if (last.m_CoalesceKey == coalesceKey && last.m_TypeId == edit.m_TypeId && last.m_Offset == edit.m_Offset && last.m_Size == size)
        {
            std::memcpy(stack.m_Bytes.data() + last.m_ByteBegin + size, edit.m_NewBytes.data(), size);
            return;
        }
    }
    FieldEditRecord record;
    record.m_TypeId = edit.m_TypeId;
    record.m_CoalesceKey = coalesceKey;
    record.m_Offset = edit.m_Offset;
    record.m_Size = size;
    record.m_ByteBegin = static_cast<u32>(stack.m_Bytes.size());
    stack.m_Bytes.insert(stack.m_Bytes.end(), edit.m_OldBytes.begin(), edit.m_OldBytes.end());
    stack.m_Bytes.insert(stack.m_Bytes.end(), edit.m_NewBytes.begin(), edit.m_NewBytes.end());
    stack.m_Records.push_back(record);
    stack.m_UndoCount = static_cast<u32>(stack.m_Records.size());
}

bool UndoFieldEdit(FieldEditStack& stack, void* object)
{
    if (stack.m_UndoCount == 0)
    {
        return false;
    }
    --stack.m_UndoCount;
    const FieldEditRecord& record = stack.m_Records[stack.m_UndoCount];
    std::memcpy(static_cast<unsigned char*>(object) + record.m_Offset, stack.m_Bytes.data() + record.m_ByteBegin, record.m_Size);
    return true;
}

bool RedoFieldEdit(FieldEditStack& stack, void* object)
{
    if (stack.m_UndoCount >= stack.m_Records.size())
    {
        return false;
    }
    const FieldEditRecord& record = stack.m_Records[stack.m_UndoCount];
    std::memcpy(
        static_cast<unsigned char*>(object) + record.m_Offset,
        stack.m_Bytes.data() + record.m_ByteBegin + record.m_Size,
        record.m_Size
    );
    ++stack.m_UndoCount;
    return true;
}

u64 FieldEditStackBytes(const FieldEditStack& stack)
{
    return stack.m_Records.size() * sizeof(FieldEditRecord) + stack.m_Bytes.size();
}

void ClearFieldEditStack(FieldEditStack& stack)
{
    stack.m_Records.clear();
    stack.m_Bytes.clear();
    stack.m_UndoCount = 0;
}
}  // namespace ui
