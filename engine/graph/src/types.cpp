// engine/graph/src/types.cpp
// Error names, type rules and the shared command stack.
// Paradigm: DOD. Free functions over the plain records of types.h and command.h; no state of their own.
// This file is shared by both flavours (it is part of engine::graph and graph_entity_variant links to it).
#include <graph/command.h>
#include <graph/types.h>

namespace graph
{
const char* ErrorName(Error error)
{
    switch (error)
    {
        case Error::NONE:
            return "NONE";
        case Error::STALE_HANDLE:
            return "STALE_HANDLE";
        case Error::INVALID_ARGUMENT:
            return "INVALID_ARGUMENT";
        case Error::DIRECTION_MISMATCH:
            return "DIRECTION_MISMATCH";
        case Error::TYPE_MISMATCH:
            return "TYPE_MISMATCH";
        case Error::INPUT_OCCUPIED:
            return "INPUT_OCCUPIED";
        case Error::LINK_EXISTS:
            return "LINK_EXISTS";
        case Error::CYCLE:
            return "CYCLE";
        case Error::DANGLING_LINK:
            return "DANGLING_LINK";
        case Error::OUT_OF_MEMORY:
            return "OUT_OF_MEMORY";
        case Error::NOTHING_TO_UNDO:
            return "NOTHING_TO_UNDO";
        case Error::NOTHING_TO_REDO:
            return "NOTHING_TO_REDO";
    }
    return "UNKNOWN";
}

// Each type accepts itself: bit `type` of accepts[type]. The table holds MAX_SOCKET_TYPES entries of one u64 each.
TypeRules TypeRulesCreate(u32 typeCount, bool oneLinkPerInput)
{
    TypeRules rules;
    rules.typeCount = typeCount < MAX_SOCKET_TYPES ? typeCount : MAX_SOCKET_TYPES;
    rules.oneLinkPerInput = oneLinkPerInput;
    for (u32 type = 0; type < rules.typeCount; ++type)
    {
        rules.accepts[type] = u64{ 1 } << type;
    }
    return rules;
}

Error TypeRulesAllowConversion(TypeRules& rules, TypeId from, TypeId to)
{
    if (from >= rules.typeCount || to >= rules.typeCount)
    {
        return Error::INVALID_ARGUMENT;
    }
    rules.accepts[to] |= u64{ 1 } << from;
    return Error::NONE;
}

// One shift and one AND per query; unknown types never connect.
bool TypeRulesCanConnect(const TypeRules& rules, TypeId from, TypeId to)
{
    return from < rules.typeCount && to < rules.typeCount && (rules.accepts[to] >> from & 1u) != 0;
}

// Opens a command: it records where its rows start in each record array; the Push* functions below then append rows
// and grow the counts of the LAST command. undoCount moves to the end, so a push always makes the new command the
// next one to undo (the caller dropped the redo tail first, see BeginEdit in graph.cpp).
Command& CommandStackPush(CommandStack& stack, CommandType type)
{
    Command command;
    command.type = type;
    command.group = stack.groupDepth > 0 ? stack.openGroup : 0;
    command.nodes.first = static_cast<u32>(stack.nodes.size());
    command.sockets.first = static_cast<u32>(stack.sockets.size());
    command.links.first = static_cast<u32>(stack.links.size());
    stack.commands.push_back(command);
    stack.undoCount = static_cast<u32>(stack.commands.size());
    return stack.commands.back();
}

void CommandPushNode(CommandStack& stack, const NodeRecord& record)
{
    stack.nodes.push_back(record);
    ++stack.commands.back().nodes.count;
}

void CommandPushSocket(CommandStack& stack, const SocketRecord& record)
{
    stack.sockets.push_back(record);
    ++stack.commands.back().sockets.count;
}

void CommandPushLink(CommandStack& stack, const LinkRecord& record)
{
    stack.links.push_back(record);
    ++stack.commands.back().links.count;
}

// Record arrays are appended in command order, so everything from the first redo command's start index on belongs to
// the redo tail and one resize per array drops it.
void CommandStackTruncateRedo(CommandStack& stack)
{
    if (stack.undoCount == stack.commands.size())
    {
        return;
    }
    const Command& first = stack.commands[stack.undoCount];
    stack.nodes.resize(first.nodes.first);
    stack.sockets.resize(first.sockets.first);
    stack.links.resize(first.links.first);
    stack.commands.resize(stack.undoCount);
}

void CommandStackClear(CommandStack& stack)
{
    stack.commands.clear();
    stack.nodes.clear();
    stack.sockets.clear();
    stack.links.clear();
    stack.undoCount = 0;
}

// Only the outermost Begin takes a new group id (0 is reserved for "not grouped", hence the wrap skips it).
void CommandStackBeginGroup(CommandStack& stack)
{
    if (stack.groupDepth++ == 0)
    {
        stack.openGroup = stack.nextGroup++;
        if (stack.nextGroup == 0)
        {
            stack.nextGroup = 1;
        }
    }
}

Error CommandStackEndGroup(CommandStack& stack)
{
    if (stack.groupDepth == 0)
    {
        return Error::INVALID_ARGUMENT;
    }
    if (--stack.groupDepth == 0)
    {
        stack.openGroup = 0;
    }
    return Error::NONE;
}
}  // namespace graph
