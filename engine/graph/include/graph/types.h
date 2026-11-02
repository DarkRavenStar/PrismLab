// engine/graph/include/graph/types.h
// Types shared by both graph flavours (DOD tables and the entity store variant): handles, errors, type rules, descriptors.
// Paradigm: DOD. Plain records, enums and one bit-mask table (TypeRules); no classes, no behaviour in the types.
// Why shared: both flavours (graph.h = DOD tables, entity_variant/ = the same API on engine/entities) take and return exactly
// these types, so one test source (tests/api_tests.inl) and one benchmark (bench/graph_bench.cpp) drive both.
// Who uses it: graph.h, command.h, graph.cpp, types.cpp, entity_variant/, the tests and the benchmark.
#pragma once

#include <span>

#include <core/handle_pool.h>
#include <core/types.h>

namespace graph
{
// Empty tag types make NodeHandle, SocketHandle and LinkHandle distinct at compile time, so a socket handle cannot be
// passed where a node is expected. Both flavours use these same handle types; only the storage behind them differs.
struct NodeTag
{
};
struct SocketTag
{
};
struct LinkTag
{
};

using NodeHandle = core::Handle<NodeTag>;
using SocketHandle = core::Handle<SocketTag>;
using LinkHandle = core::Handle<LinkTag>;

// Plain u8 on purpose (a DOD column element): a socket's type costs one byte per row.
// Socket type id: an index into the TypeRules table (float, vec3, colour, closure ... are defined by the user).
using TypeId = u8;
constexpr u32 MAX_SOCKET_TYPES = 64;  // one u64 bit mask per target type; raise by widening TypeRules::accepts

enum class Direction : u8
{
    INPUT,
    OUTPUT,
};

// Every fallible function returns one of these; nothing throws. NONE means success.
enum class Error : u8
{
    NONE,
    STALE_HANDLE,        // null handle, removed object, or a handle of a slot that was reused
    INVALID_ARGUMENT,    // type id out of range, unbalanced command group, ...
    DIRECTION_MISMATCH,  // a link must go from an OUTPUT socket to an INPUT socket
    TYPE_MISMATCH,       // TypeRules does not allow the from-type to feed the to-type
    INPUT_OCCUPIED,      // the input already has a link and TypeRules::oneLinkPerInput is set
    LINK_EXISTS,         // the same from/to pair is already linked
    CYCLE,               // the link would close a cycle (or the graph has one: TopoOrder, Validate)
    DANGLING_LINK,       // Validate: a link refers to a socket that no longer exists
    OUT_OF_MEMORY,
    NOTHING_TO_UNDO,
    NOTHING_TO_REDO,
};

// Name of an error as text for logs and test messages (implemented in types.cpp).
const char* ErrorName(Error error);

// Which socket types may be linked. accepts[to] has bit `from` set when an output of type `from` may feed an input of
// type `to`. A type always accepts itself; conversions (float -> vec3 broadcast, colour -> vec3, ...) are extra bits.
// One mask per type keeps the check to a shift and an AND, and the whole table in 512 bytes.
struct TypeRules
{
    u64 accepts[MAX_SOCKET_TYPES] = {};
    u32 typeCount = 0;
    bool oneLinkPerInput = true;  // the usual node-editor rule; turn off for "multi-input" sockets
};

// Value type: a Graph keeps its own copy (GraphDesc::rules, SetTypeRules), so rules can be built outside the graph.
// `typeCount` types, each accepting only itself.
TypeRules TypeRulesCreate(u32 typeCount, bool oneLinkPerInput = true);

// Allows an output of type `from` to feed an input of type `to`. Returns INVALID_ARGUMENT for an unknown type.
Error TypeRulesAllowConversion(TypeRules& rules, TypeId from, TypeId to);

// Called by CanLink (before a link is added) and by Validate (to re-check existing links after the rules changed).
bool TypeRulesCanConnect(const TypeRules& rules, TypeId from, TypeId to);

// Node creation: `kind` indexes the user's node catalogue, `param` is one example parameter column, the spans list
// the socket types in slot order.
struct NodeDesc
{
    u32 kind = 0;
    f32 param = 0.0f;
    std::span<const TypeId> inputs = {};
    std::span<const TypeId> outputs = {};
};

// Creation parameters shared by both flavours. The capacities only pre-size the tables (they grow by doubling).
struct GraphDesc
{
    u32 nodeCapacity = 64;  // initial sizes; the tables grow by doubling
    u32 socketCapacity = 256;
    u32 linkCapacity = 256;
    TypeRules rules = TypeRulesCreate(1);
    bool recordHistory = true;  // false: no undo, removed rows are freed at once
};

// Row views returned by the Get* queries and stored in the undo records (the same plain structs serve both).
struct NodeRecord
{
    NodeHandle node = {};
    u32 kind = 0;
    f32 param = 0.0f;
};

struct SocketRecord
{
    SocketHandle socket = {};
    NodeHandle node = {};
    TypeId type = 0;
    Direction direction = Direction::INPUT;
    u16 slot = 0;  // position among the node's sockets of the same direction
};

struct LinkRecord
{
    LinkHandle link = {};
    SocketHandle from = {};
    SocketHandle to = {};
};

// One problem found by Validate. `link` or `node` names where (the other is null).
struct ValidationIssue
{
    Error error = Error::NONE;
    LinkHandle link = {};
    NodeHandle node = {};
};
}  // namespace graph
