// engine/graph/include/graph/command.h
// Undo history shared by both graph flavours: command records holding before/after row deltas, grouped, redo-clearing.
// Paradigm: DOD. The history is a set of plain arrays (commands + record rows); there is no command object with
// virtual apply/undo. Each flavour interprets the records in its own RevertCommand / ApplyCommand (graph.cpp and
// entity_variant/src/graph_entity_variant.cpp). CommandStackUndo / CommandStackRedo are Template machinery (they take that
// function as a parameter).
// Who calls it: graph.cpp and graph_entity_variant.cpp (every edit pushes a command; Undo / Redo walk the stack).
#pragma once

#include <vector>

#include <graph/types.h>

namespace graph
{
// Why deltas and not snapshots: a command stores only the rows it touched (a removed node keeps its node row, its
// sockets and the links it took with it), so history memory grows with the size of the edits, not of the graph.
// The records are plain data with handles, so the same CommandStack works for the DOD tables and the entity store variant;
// each flavour only supplies "apply" and "revert" for the six command types.
enum class CommandType : u8
{
    ADD_NODE,       // nodes[0] = the node, sockets = its sockets in list order
    REMOVE_NODE,    // nodes[0], sockets, links = every link that was attached to the node's sockets
    ADD_SOCKET,     // sockets[0]
    ADD_LINK,       // links[0]
    REMOVE_LINK,    // links[0]
    SET_NODE_DATA,  // nodes[0] = before, nodes[1] = after
};

// A slice [first, first + count) of one of the CommandStack record arrays (indices, not pointers, so growing the
// vectors never invalidates a command).
struct RecordRange
{
    u32 first = 0;
    u32 count = 0;
};

// One undoable step: its type, its group id and where its records live.
struct Command
{
    CommandType type = CommandType::ADD_NODE;
    u32 group = 0;  // 0 = undone alone; commands with the same nonzero group are undone together
    RecordRange nodes = {};
    RecordRange sockets = {};
    RecordRange links = {};
};

// The whole history. Plain data: copying or clearing it is a vector operation. groupDepth / openGroup / nextGroup
// implement BeginCommandGroup / EndCommandGroup (nesting is counted; only the outermost pair makes one group id).
// commands[0, undoCount) can be undone (newest last); commands[undoCount, size) can be redone (next redo first).
// Record arrays are appended in command order, so dropping the redo tail truncates them too.
struct CommandStack
{
    std::vector<Command> commands;
    std::vector<NodeRecord> nodes;
    std::vector<SocketRecord> sockets;
    std::vector<LinkRecord> links;
    u32 undoCount = 0;
    u32 groupDepth = 0;
    u32 openGroup = 0;
    u32 nextGroup = 1;
};

// Starts a command record after the redo tail was dropped. Append its records with the Push* functions below.
Command& CommandStackPush(CommandStack& stack, CommandType type);
void CommandPushNode(CommandStack& stack, const NodeRecord& record);
void CommandPushSocket(CommandStack& stack, const SocketRecord& record);
void CommandPushLink(CommandStack& stack, const LinkRecord& record);

// Truncates the redo tail. Call after the flavour has released the rows those commands kept retired.
void CommandStackTruncateRedo(CommandStack& stack);

// Forgets everything. Call after the flavour has released the rows the commands kept retired.
void CommandStackClear(CommandStack& stack);

// BeginCommandGroup/EndCommandGroup nest; everything pushed between the outermost pair is undone as one step.
void CommandStackBeginGroup(CommandStack& stack);
Error CommandStackEndGroup(CommandStack& stack);

inline std::span<const NodeRecord> CommandNodes(const CommandStack& stack, const Command& command)
{
    return { stack.nodes.data() + command.nodes.first, command.nodes.count };
}
inline std::span<const SocketRecord> CommandSockets(const CommandStack& stack, const Command& command)
{
    return { stack.sockets.data() + command.sockets.first, command.sockets.count };
}
inline std::span<const LinkRecord> CommandLinks(const CommandStack& stack, const Command& command)
{
    return { stack.links.data() + command.links.first, command.links.count };
}

// Undo/redo one step (one command or one whole group) through the flavour's revert/apply function.
template <typename RevertFn>
Error CommandStackUndo(CommandStack& stack, RevertFn revert)
{
    if (stack.undoCount == 0)
    {
        return Error::NOTHING_TO_UNDO;
    }
    const u32 group = stack.commands[stack.undoCount - 1].group;
    do
    {
        --stack.undoCount;
        revert(stack.commands[stack.undoCount]);
    } while (group != 0 && stack.undoCount > 0 && stack.commands[stack.undoCount - 1].group == group);
    return Error::NONE;
}

template <typename ApplyFn>
Error CommandStackRedo(CommandStack& stack, ApplyFn apply)
{
    const u32 size = static_cast<u32>(stack.commands.size());
    if (stack.undoCount == size)
    {
        return Error::NOTHING_TO_REDO;
    }
    const u32 group = stack.commands[stack.undoCount].group;
    do
    {
        apply(stack.commands[stack.undoCount]);
        ++stack.undoCount;
    } while (group != 0 && stack.undoCount < size && stack.commands[stack.undoCount].group == group);
    return Error::NONE;
}
}  // namespace graph
