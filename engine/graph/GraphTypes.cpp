// engine/graph/GraphTypes.cpp
// Error names, type rules and the shared command stack.
// Paradigm: DOD. Free functions over the plain records of types.h and CommandStack.h; no state of their own.
#include <graph/CommandStack.h>
#include <graph/GraphTypes.h>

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
TypeRules MakeTypeRules(u32 typeCount, bool oneLinkPerInput)
{
    TypeRules rules;
    rules.m_TypeCount = typeCount < MAX_SOCKET_TYPES ? typeCount : MAX_SOCKET_TYPES;
    rules.m_UsesOneLinkPerInput = oneLinkPerInput;
    for (u32 type = 0; type < rules.m_TypeCount; ++type)
    {
        rules.m_AcceptedTypeMasks[type] = u64{ 1 } << type;
    }
    return rules;
}

Error AllowTypeConversion(TypeRules& rules, SocketTypeId from, SocketTypeId to)
{
    if (from >= rules.m_TypeCount || to >= rules.m_TypeCount)
    {
        return Error::INVALID_ARGUMENT;
    }
    rules.m_AcceptedTypeMasks[to] |= u64{ 1 } << from;
    return Error::NONE;
}

// One shift and one AND per query; unknown types never connect.
bool CanConnectTypes(const TypeRules& rules, SocketTypeId from, SocketTypeId to)
{
    return from < rules.m_TypeCount && to < rules.m_TypeCount && (rules.m_AcceptedTypeMasks[to] >> from & 1u) != 0;
}

// Opens a command: it records where its rows start in each record array; the Push* functions below then append rows
// and grow the counts of the LAST command. undoCount moves to the end, so a push always makes the new command the
// next one to undo (the caller dropped the redo tail first, see BeginEdit in Graph.cpp).
Command& PushCommand(CommandStack& stack, CommandType type)
{
    Command command;
    command.m_Type = type;
    command.m_GroupId = stack.m_GroupDepth > 0 ? stack.m_OpenGroupId : 0;
    command.m_NodeRecordRange.m_First = static_cast<u32>(stack.m_NodeRecords.size());
    command.m_SocketRecordRange.m_First = static_cast<u32>(stack.m_SocketRecords.size());
    command.m_LinkRecordRange.m_First = static_cast<u32>(stack.m_LinkRecords.size());
    stack.m_Commands.push_back(command);
    stack.m_UndoCount = static_cast<u32>(stack.m_Commands.size());
    return stack.m_Commands.back();
}

void AddNodeRecord(CommandStack& stack, const NodeRecord& record)
{
    stack.m_NodeRecords.push_back(record);
    ++stack.m_Commands.back().m_NodeRecordRange.m_Count;
}

void AddSocketRecord(CommandStack& stack, const SocketRecord& record)
{
    stack.m_SocketRecords.push_back(record);
    ++stack.m_Commands.back().m_SocketRecordRange.m_Count;
}

void AddLinkRecord(CommandStack& stack, const LinkRecord& record)
{
    stack.m_LinkRecords.push_back(record);
    ++stack.m_Commands.back().m_LinkRecordRange.m_Count;
}

// Record arrays are appended in command order, so everything from the first redo command's start index on belongs to
// the redo tail and one resize per array drops it.
void ClearRedoCommands(CommandStack& stack)
{
    if (stack.m_UndoCount == stack.m_Commands.size())
    {
        return;
    }
    const Command& firstRedoCommand = stack.m_Commands[stack.m_UndoCount];
    stack.m_NodeRecords.resize(firstRedoCommand.m_NodeRecordRange.m_First);
    stack.m_SocketRecords.resize(firstRedoCommand.m_SocketRecordRange.m_First);
    stack.m_LinkRecords.resize(firstRedoCommand.m_LinkRecordRange.m_First);
    stack.m_Commands.resize(stack.m_UndoCount);
}

void DropNewestCommands(CommandStack& stack, u32 count)
{
    if (count == 0 || count > stack.m_Commands.size())
    {
        return;
    }
    const Command& firstDropped = stack.m_Commands[stack.m_Commands.size() - count];
    stack.m_NodeRecords.resize(firstDropped.m_NodeRecordRange.m_First);
    stack.m_SocketRecords.resize(firstDropped.m_SocketRecordRange.m_First);
    stack.m_LinkRecords.resize(firstDropped.m_LinkRecordRange.m_First);
    stack.m_Commands.resize(stack.m_Commands.size() - count);
    stack.m_UndoCount = static_cast<u32>(stack.m_Commands.size());
}

void ClearCommandStack(CommandStack& stack)
{
    stack.m_Commands.clear();
    stack.m_NodeRecords.clear();
    stack.m_SocketRecords.clear();
    stack.m_LinkRecords.clear();
    stack.m_UndoCount = 0;
}

// Only the outermost Begin takes a new group id (0 is reserved for "not grouped", hence the wrap skips it).
void BeginCommandGroup(CommandStack& stack)
{
    if (stack.m_GroupDepth++ == 0)
    {
        stack.m_OpenGroupId = stack.m_NextGroupId++;
        if (stack.m_NextGroupId == 0)
        {
            stack.m_NextGroupId = 1;
        }
    }
}

Error EndCommandGroup(CommandStack& stack)
{
    if (stack.m_GroupDepth == 0)
    {
        return Error::INVALID_ARGUMENT;
    }
    if (--stack.m_GroupDepth == 0)
    {
        stack.m_OpenGroupId = 0;
    }
    return Error::NONE;
}
}  // namespace graph
