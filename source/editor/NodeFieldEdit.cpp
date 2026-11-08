// source/editor/NodeFieldEdit.cpp
#include <editor/NodeFieldEdit.h>

#include <cstring>

#include <editor/NodeSettings.h>
#include <editor/NodeSettingsInspector.h>

namespace editor
{
namespace
{
constexpr u64 FNV_OFFSET = 1469598103934665603ull;
constexpr u64 FNV_PRIME = 1099511628211ull;
constexpr u32 BOOL_FIELD_SIZE = 1;  // a one-byte field is a flag: it applies to the whole selection

u64 HashText(const std::string& text, u64 seed)
{
    u64 hash = seed;
    for (char character : text)
    {
        hash = (hash ^ static_cast<u8>(character)) * FNV_PRIME;
    }
    return hash;
}

std::string LabelOfPath(const std::string& fieldPath)
{
    const size_t dot = fieldPath.rfind('.');
    return "Edit " + ui::InspectorLabel(fieldPath.substr(dot == std::string::npos ? 0 : dot + 1).c_str());
}

// Appends the change of one field of one node when the bytes differ from what the row holds now.
void AddChange
(
    NodeFieldChanges& changes,
    const ui::NodeRow& row,
    u32 node,
    u32 offset,
    const std::vector<u8>& newBytes
)
{
    const NodeSettings current = ReadNodeSettings(row);
    const u32 size = static_cast<u32>(newBytes.size());
    if (offset + size > sizeof(NodeSettings) ||
        std::memcmp(reinterpret_cast<const u8*>(&current) + offset, newBytes.data(), size) == 0)
    {
        return;
    }
    NodeFieldChange change;
    change.m_Node = node;
    change.m_Offset = offset;
    change.m_Size = size;
    change.m_ByteBegin = static_cast<u32>(changes.m_Bytes.size());
    const u8* oldBytes = reinterpret_cast<const u8*>(&current) + offset;
    changes.m_Bytes.insert(changes.m_Bytes.end(), oldBytes, oldBytes + size);
    changes.m_Bytes.insert(changes.m_Bytes.end(), newBytes.begin(), newBytes.end());
    changes.m_Changes.push_back(change);
}
}  // namespace

NodeFieldChanges PlanNodeFieldChanges
(
    std::span<const ui::NodeRow> rows,
    std::span<const u32> liveNodes,
    u32 target,
    std::span<const u32> selectedNodes,
    std::span<const ui::FieldEdit> edits
)
{
    NodeFieldChanges changes;
    for (const ui::FieldEdit& edit : edits)
    {
        changes.m_Label = LabelOfPath(edit.m_FieldPath);
        changes.m_CoalesceKey = HashText(edit.m_FieldPath, FNV_OFFSET ^ target);
        const bool isActiveField = edit.m_FieldPath == ACTIVE_FIELD_PATH;
        AddChange(changes, rows[target], target, edit.m_Offset, edit.m_NewBytes);
        if (isActiveField)
        {
            const bool isNowActive = !edit.m_NewBytes.empty() && edit.m_NewBytes[0] != 0;
            if (isNowActive)
            {
                const std::vector<u8> cleared(edit.m_NewBytes.size(), 0);
                for (u32 other : liveNodes)
                {
                    if (other != target)
                    {
                        AddChange(changes, rows[other], other, edit.m_Offset, cleared);
                    }
                }
            }
        }
        else if (edit.m_NewBytes.size() == BOOL_FIELD_SIZE)
        {
            for (u32 other : selectedNodes)
            {
                if (other != target)
                {
                    AddChange(changes, rows[other], other, edit.m_Offset, edit.m_NewBytes);
                }
            }
        }
    }
    if (edits.size() != 1)
    {
        changes.m_CoalesceKey = 0;  // several fields at once: not one drag
    }
    return changes;
}

void ApplyNodeFieldChanges(std::span<ui::NodeRow> rows, const NodeFieldChanges& changes, bool isForward)
{
    // Backward replays in reverse so two changes of one field end on the oldest bytes.
    const size_t count = changes.m_Changes.size();
    for (size_t step = 0; step < count; ++step)
    {
        const NodeFieldChange& change = changes.m_Changes[isForward ? step : count - 1 - step];
        NodeSettings settings = ReadNodeSettings(rows[change.m_Node]);
        const u8* bytes = changes.m_Bytes.data() + change.m_ByteBegin + (isForward ? change.m_Size : 0);
        std::memcpy(reinterpret_cast<u8*>(&settings) + change.m_Offset, bytes, change.m_Size);
        WriteNodeSettings(rows[change.m_Node], settings);
    }
}

bool CanMergeNodeFieldChanges(const NodeFieldChanges& first, const NodeFieldChanges& second)
{
    if (first.m_CoalesceKey == 0 || first.m_CoalesceKey != second.m_CoalesceKey ||
        first.m_Changes.size() != second.m_Changes.size())
    {
        return false;
    }
    for (size_t i = 0; i < first.m_Changes.size(); ++i)
    {
        const NodeFieldChange& a = first.m_Changes[i];
        const NodeFieldChange& b = second.m_Changes[i];
        if (a.m_Node != b.m_Node || a.m_Offset != b.m_Offset || a.m_Size != b.m_Size)
        {
            return false;
        }
    }
    return true;
}

void MergeNodeFieldChanges(NodeFieldChanges& first, const NodeFieldChanges& second)
{
    for (size_t i = 0; i < first.m_Changes.size(); ++i)
    {
        const NodeFieldChange& a = first.m_Changes[i];
        const NodeFieldChange& b = second.m_Changes[i];
        std::memcpy(first.m_Bytes.data() + a.m_ByteBegin + a.m_Size, second.m_Bytes.data() + b.m_ByteBegin + b.m_Size, a.m_Size);
    }
}
}  // namespace editor
