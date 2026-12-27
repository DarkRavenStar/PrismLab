// Source/Graph/GraphTypes.h
// Types of the graph: handles, errors, type rules, descriptors.
// Plain records, enums and one bit-mask table (TypeRules); no classes, no behaviour in the types.
// Who uses it: Graph.h, Graph.cpp, GraphTypes.cpp, the tests and the benchmark.

#pragma once

#include <span>

#include "Core/Allocator.h"
#include "Core/BasicTypes.h"
#include "Core/HandlePool.h"

namespace graph
{
	// Empty tag types make NodeHandle, SocketHandle and LinkHandle distinct at compile time, so a socket handle cannot be
	// passed where a node is expected.
	struct NodeTag
	{};

	struct SocketTag
	{};

	struct LinkTag
	{};

	using NodeHandle = core::Handle<NodeTag>;
	using SocketHandle = core::Handle<SocketTag>;
	using LinkHandle = core::Handle<LinkTag>;

	// Socket type id: an index into the TypeRules table (float, vec3, colour, closure ... are defined by the user).
	// A u8, so a socket's type costs one byte per row.
	using SocketTypeID = u8;
	// one u64 bit mask per target type; raise by widening TypeRules::m_AcceptedTypeMasks
	inline constexpr u32 MAX_SOCKET_TYPES = 64;

	enum class Direction : u8
	{
		INPUT,
		OUTPUT,
	};

	// Every fallible function returns one of these; nothing throws. NONE means success.
	enum class Error : u8
	{
		NONE,
		STALE_HANDLE, // null handle, removed object, or a handle of a slot that was reused
		INVALID_ARGUMENT, // type id out of range, unbalanced command group, ...
		DIRECTION_MISMATCH, // a link must go from an OUTPUT socket to an INPUT socket
		TYPE_MISMATCH, // TypeRules does not allow the from-type to feed the to-type
		INPUT_OCCUPIED, // the input already has a link and TypeRules::m_UsesOneLinkPerInput is set
		LINK_EXISTS, // the same from/to pair is already linked
		CYCLE, // the link would close a cycle (or the graph has one: TopologicalOrder, Validate)
		DANGLING_LINK, // Validate: a link refers to a socket that no longer exists
		OUT_OF_MEMORY,
		NOTHING_TO_UNDO,
		NOTHING_TO_REDO,
		NO_HISTORY, // CancelCommandGroup on a graph without history: nothing was recorded that could be reverted
	};

	// Name of an error as text for logs and test messages (implemented in GraphTypes.cpp).
	const char* ErrorName(Error error);

	// Which socket types may be linked. m_AcceptedTypeMasks[to] has bit `from` set when an output of type `from` may feed an
	// input of type `to`. A type always accepts itself; conversions (float -> vec3 broadcast, colour -> vec3, ...) are
	// extra bits.
	// One mask per type keeps the check to a shift and an AND, and the whole table in 512 bytes.
	struct TypeRules
	{
		u64 m_AcceptedTypeMasks[MAX_SOCKET_TYPES] = {};
		u32 m_TypeCount = 0;
		// the usual node-editor rule; turn off for "multi-input" sockets
		bool m_UsesOneLinkPerInput = true;
	};

	// Value type: a Graph keeps its own copy (GraphDesc::m_TypeRules, SetTypeRules), so rules can be built outside the graph.
	// `typeCount` types, each accepting only itself. More than MAX_SOCKET_TYPES asserts in a debug build and is clamped
	// in a release build (AddNode then rejects the extra type ids with INVALID_ARGUMENT).
	TypeRules MakeTypeRules(u32 typeCount, bool usesOneLinkPerInput = true);

	// Allows an output of type `from` to feed an input of type `to`. Returns INVALID_ARGUMENT for an unknown type.
	Error AllowTypeConversion(TypeRules& rules, SocketTypeID from, SocketTypeID to);

	// Called by CanLink (before a link is added) and by Validate (to re-check existing links after the rules changed).
	bool CanConnectTypes(const TypeRules& rules, SocketTypeID from, SocketTypeID to);

	// Node creation: `nodeType` indexes the user's node catalogue, `param` is one example parameter column, the spans list
	// the socket types in slot order.
	struct NodeDesc
	{
		u32 m_Type = 0;
		f32 m_Parameter = 0.0f;
		std::span<const SocketTypeID> m_InputTypes = {};
		std::span<const SocketTypeID> m_OutputTypes = {};
	};

	// Creation parameters. The capacities only pre-size the tables (they grow by doubling).
	struct GraphDesc
	{
		u32 m_NodeCapacity = 64; // initial sizes; the tables grow by doubling
		u32 m_SocketCapacity = 256;
		u32 m_LinkCapacity = 256;
		core::Allocator m_Allocator = core::HeapAllocator(); // the three pools only; the caches and scratch use the heap
		TypeRules m_TypeRules = MakeTypeRules(1);
		bool m_ShouldRecordHistory = true; // false: no undo, removed rows are freed at once
	};

	// Row views returned by the Find*Record queries and stored in the undo records (the same plain structs serve both).
	struct NodeRecord
	{
		NodeHandle m_Node = {};
		u32 m_Type = 0;
		f32 m_Parameter = 0.0f;
	};

	struct SocketRecord
	{
		SocketHandle m_Socket = {};
		NodeHandle m_Node = {};
		SocketTypeID m_Type = 0;
		Direction m_Direction = Direction::INPUT;
		u16 m_Position = 0; // position among the node's sockets of the same direction
	};

	struct LinkRecord
	{
		LinkHandle m_Link = {};
		SocketHandle m_FromSocket = {};
		SocketHandle m_ToSocket = {};
	};

	// One problem found by Validate. `link` or `node` names where (the other is null).
	struct ValidationIssue
	{
		Error m_Error = Error::NONE;
		LinkHandle m_Link = {};
		NodeHandle m_Node = {};
	};
} // namespace graph
