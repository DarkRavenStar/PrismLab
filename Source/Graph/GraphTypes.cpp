// Source/Graph/GraphTypes.cpp
// Error names, type rules and the shared command stack.
// Free functions over the plain records of GraphTypes.h; no state of their own.

#include "Graph/GraphTypes.h"

#include "Core/Assert.h"

namespace graph
{
	const char* ErrorName(Error error)
	{
		switch (error)
		{
			case Error::NONE: return "NONE";
			case Error::STALE_HANDLE: return "STALE_HANDLE";
			case Error::INVALID_ARGUMENT: return "INVALID_ARGUMENT";
			case Error::DIRECTION_MISMATCH: return "DIRECTION_MISMATCH";
			case Error::TYPE_MISMATCH: return "TYPE_MISMATCH";
			case Error::INPUT_OCCUPIED: return "INPUT_OCCUPIED";
			case Error::LINK_EXISTS: return "LINK_EXISTS";
			case Error::CYCLE: return "CYCLE";
			case Error::DANGLING_LINK: return "DANGLING_LINK";
			case Error::OUT_OF_MEMORY: return "OUT_OF_MEMORY";
			case Error::NOTHING_TO_UNDO: return "NOTHING_TO_UNDO";
			case Error::NOTHING_TO_REDO: return "NOTHING_TO_REDO";
			case Error::NO_HISTORY: return "NO_HISTORY";
		}

		return "UNKNOWN";
	}

	// Each type accepts itself: bit `type` of accepts[type]. The table holds MAX_SOCKET_TYPES entries of one u64 each.
	TypeRules MakeTypeRules(u32 typeCount, bool oneLinkPerInput)
	{
		// A catalogue with more types than the table holds would get INVALID_ARGUMENT from AddNode for the extra ids with no
		// hint why, so a debug build stops here; a release build clamps (this function has no error channel).
		CORE_ASSERT_MESSAGE(typeCount <= MAX_SOCKET_TYPES, "typeCount exceeds MAX_SOCKET_TYPES; extra types are dropped");

		TypeRules rules;
		rules.m_TypeCount = typeCount < MAX_SOCKET_TYPES ? typeCount : MAX_SOCKET_TYPES;
		rules.m_UsesOneLinkPerInput = oneLinkPerInput;

		for (u32 type = 0; type < rules.m_TypeCount; ++type)
		{
			rules.m_AcceptedTypeMasks[type] = u64{ 1 } << type;
		}

		return rules;
	}

	Error AllowTypeConversion(TypeRules& rules, SocketTypeID from, SocketTypeID to)
	{
		if (from >= rules.m_TypeCount || to >= rules.m_TypeCount)
		{
			return Error::INVALID_ARGUMENT;
		}

		rules.m_AcceptedTypeMasks[to] |= u64{ 1 } << from;

		return Error::NONE;
	}

	// One shift and one AND per query; unknown types never connect.
	bool CanConnectTypes(const TypeRules& rules, SocketTypeID from, SocketTypeID to)
	{
		return from < rules.m_TypeCount && to < rules.m_TypeCount && (rules.m_AcceptedTypeMasks[to] >> from & 1u) != 0;
	}

} // namespace graph
