// engine/undo/HistoryRows.cpp
#include "undo/HistoryRows.h"

namespace undo
{
u32 BuildHistoryRows(const UndoHistory& history, std::vector<HistoryRow>& rows)
{
    const u32 stepCount = static_cast<u32>(history.m_Steps.size());
    std::vector<u32> columns(stepCount, 0);
    std::vector<u8> isOnPath(stepCount, 0);
    for (u32 step = history.m_Current; step != NO_STEP; step = history.m_Steps[step].m_Parent)
    {
        isOnPath[step] = 1;
    }
    u32 columnCount = 1;
    // Parents have smaller indices than their children, so one pass in creation order sees every parent first.
    for (u32 step = 1; step < stepCount; ++step)
    {
        const UndoStep& row = history.m_Steps[step];
        // The oldest child is the last one in the parent's newest-first sibling list.
        u32 oldest = history.m_Steps[row.m_Parent].m_FirstChild;
        while (history.m_Steps[oldest].m_NextSibling != NO_STEP)
        {
            oldest = history.m_Steps[oldest].m_NextSibling;
        }
        columns[step] = oldest == step ? columns[row.m_Parent] : columnCount++;
    }
    rows.clear();
    rows.reserve(stepCount);
    for (u32 step = stepCount; step > 0; --step)
    {
        const u32 index = step - 1;
        const u32 parent = history.m_Steps[index].m_Parent;
        HistoryRow row;
        row.m_Step = index;
        row.m_Column = columns[index];
        row.m_ParentColumn = parent == NO_STEP ? columns[index] : columns[parent];
        row.m_IsCurrent = index == history.m_Current;
        row.m_IsSaved = index == history.m_Saved;
        row.m_IsOnCurrentPath = isOnPath[index] != 0;
        rows.push_back(row);
    }
    return columnCount;
}
}  // namespace undo
