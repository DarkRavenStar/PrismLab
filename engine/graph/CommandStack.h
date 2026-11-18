// engine/graph/CommandStack.h
// Undo history: command records holding before/after row deltas, grouped, redo-clearing.
// Paradigm: DOD. The history is a set of plain arrays (commands + record rows); there is no command object with
// virtual apply/undo. Graph.cpp interprets the records in its RevertCommand / ApplyCommand. CommandStackUndo / RedoCommandStep are
// Template machinery (they take that function as a parameter).
// Who calls it: Graph.cpp (every edit pushes a command; Undo / Redo walk the stack).
#pragma once

#include <span>
#include <vector>

#include <graph/GraphTypes.h>

namespace graph
{
// Why deltas and not snapshots: a command stores only the rows it touched (a removed node keeps its node row, its
// sockets and the links it took with it), so history memory grows with the size of the edits, not of the graph.
// The records are plain data with handles, so the stack itself
// only stores them; the graph supplies "apply" and "revert" for the six command types.
enum class CommandKind : u8
{
    ADD_NODE,  // nodes[0] = the node, sockets = its sockets in list order
    REMOVE_NODE,  // nodes[0], sockets, links = every link that was attached to the node's sockets
    ADD_SOCKET,  // sockets[0]
    ADD_LINK,  // links[0]
    REMOVE_LINK,  // links[0]
    SET_NODE_DATA,  // nodes[0] = before, nodes[1] = after
};

// A slice [first, first + count) of one of the CommandStack record arrays (indices, not pointers, so growing the
// vectors never invalidates a command).
struct RecordRange
{
    u32 m_First = 0;
    u32 m_Count = 0;
};

// One undoable step: its type, its group id and where its records live.
struct Command
{
    CommandKind m_Kind = CommandKind::ADD_NODE;
    u32 m_GroupId = 0;  // 0 = undone alone; commands with the same nonzero group are undone together
    RecordRange m_NodeRecordRange = {};
    RecordRange m_SocketRecordRange = {};
    RecordRange m_LinkRecordRange = {};
};

// The whole history. Plain data: copying or clearing it is a vector operation. groupDepth / openGroup / nextGroup
// implement BeginCommandGroup / EndCommandGroup (nesting is counted; only the outermost pair makes one group id).
// commands[0, undoCount) can be undone (newest last); commands[undoCount, size) can be redone (next redo first).
// Record arrays are appended in command order, so dropping the redo tail truncates them too.
struct CommandStack
{
    std::vector<Command> m_Commands;
    std::vector<NodeRecord> m_NodeRecords;
    std::vector<SocketRecord> m_SocketRecords;
    std::vector<LinkRecord> m_LinkRecords;
    u32 m_UndoCount = 0;
    u32 m_GroupDepth = 0;
    u32 m_OpenGroupId = 0;
    u32 m_NextGroupId = 1;
};

// Starts a command record after the redo tail was dropped. Append its records with the Push* functions below.
Command& PushCommand(CommandStack& stack, CommandKind type);
void AddNodeRecord(CommandStack& stack, const NodeRecord& record);
void AddSocketRecord(CommandStack& stack, const SocketRecord& record);
void AddLinkRecord(CommandStack& stack, const LinkRecord& record);

// Truncates the redo tail. Call after the graph has released the rows those commands kept retired.
void ClearRedoCommands(CommandStack& stack);

// Forgets everything. Call after the graph has released the rows the commands kept retired.
void ClearCommandStack(CommandStack& stack);

// BeginCommandGroup/EndCommandGroup nest; everything pushed between the outermost pair is undone as one step.
void BeginCommandGroup(CommandStack& stack);
Error EndCommandGroup(CommandStack& stack);

// The commands of the open group (the newest commands that carry the open group id). Empty when no group is open.
// Used by CancelCommandGroup, which needs them before they are dropped.
inline std::span<const Command> OpenGroupCommands(const CommandStack& stack)
{
    if (stack.m_GroupDepth == 0)
    {
        return {};
    }
    u32 first = static_cast<u32>(stack.m_Commands.size());
    while (first > 0 && stack.m_Commands[first - 1].m_GroupId == stack.m_OpenGroupId)
    {
        --first;
    }
    return { stack.m_Commands.data() + first, stack.m_Commands.size() - first };
}

// Drops the newest `count` commands and their records (they must be the last ones: the redo tail is empty because every edit
// drops it first). Call after the graph reverted them and released the rows they kept retired.
void DropNewestCommands(CommandStack& stack, u32 count);

// CancelEdit: abandons the open group. Reverts its commands newest first through `revert`, then drops them so the history
// looks as if the group never started, and closes the group (all nesting levels). Returns INVALID_ARGUMENT when no group is
// open. `release` frees the rows a reverted command kept retired (the graph's FreeUndoneCommandRows).
// Why: a failed multi-step edit (remove the old link, add the new one, the add fails) must leave no step to undo or redo.
template <typename RevertFunction, typename ReleaseFunction>
Error CancelCommandGroup(CommandStack& stack, RevertFunction revert, ReleaseFunction release)
{
    if (stack.m_GroupDepth == 0)
    {
        return Error::INVALID_ARGUMENT;
    }
    const std::span<const Command> open = OpenGroupCommands(stack);
    const u32 count = static_cast<u32>(open.size());
    for (size_t i = open.size(); i > 0; --i)
    {
        revert(open[i - 1]);
    }
    for (const Command& command : open)
    {
        release(command);
    }
    DropNewestCommands(stack, count);
    stack.m_GroupDepth = 0;
    stack.m_OpenGroupId = 0;
    return Error::NONE;
}

inline std::span<const NodeRecord> CommandNodeRecords(const CommandStack& stack, const Command& command)
{
    return { stack.m_NodeRecords.data() + command.m_NodeRecordRange.m_First, command.m_NodeRecordRange.m_Count };
}
inline std::span<const SocketRecord> CommandSocketRecords(const CommandStack& stack, const Command& command)
{
    return { stack.m_SocketRecords.data() + command.m_SocketRecordRange.m_First, command.m_SocketRecordRange.m_Count };
}
inline std::span<const LinkRecord> CommandLinkRecords(const CommandStack& stack, const Command& command)
{
    return { stack.m_LinkRecords.data() + command.m_LinkRecordRange.m_First, command.m_LinkRecordRange.m_Count };
}

// Undo/redo one step (one command or one whole group) through the graph's revert/apply function.
template <typename RevertFunction>
Error UndoCommandStep(CommandStack& stack, RevertFunction revert)
{
    if (stack.m_UndoCount == 0)
    {
        return Error::NOTHING_TO_UNDO;
    }
    const u32 group = stack.m_Commands[stack.m_UndoCount - 1].m_GroupId;
    do
    {
        --stack.m_UndoCount;
        revert(stack.m_Commands[stack.m_UndoCount]);
    } while (group != 0 && stack.m_UndoCount > 0 && stack.m_Commands[stack.m_UndoCount - 1].m_GroupId == group);
    return Error::NONE;
}

template <typename ApplyFunction>
Error RedoCommandStep(CommandStack& stack, ApplyFunction apply)
{
    const u32 commandCount = static_cast<u32>(stack.m_Commands.size());
    if (stack.m_UndoCount == commandCount)
    {
        return Error::NOTHING_TO_REDO;
    }
    const u32 group = stack.m_Commands[stack.m_UndoCount].m_GroupId;
    do
    {
        apply(stack.m_Commands[stack.m_UndoCount]);
        ++stack.m_UndoCount;
    } while (group != 0 && stack.m_UndoCount < commandCount && stack.m_Commands[stack.m_UndoCount].m_GroupId == group);
    return Error::NONE;
}
}  // namespace graph
