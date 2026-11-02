// engine/graph/tests/api_tests.inl
// Graph API tests shared by both flavours: included once per flavour with `namespace G` and GRAPH_API_PREFIX set.
// Paradigm: Template machinery (macros, not C++ templates): the file is textually included twice, once with G = graph
// (DOD tables) and once with G = graph::entity_variant (entity store variant), so every test below runs against both implementations.
// The tests themselves are DOD style: plain functions over snapshots (vectors of records), no classes.
// What they pin, which both flavours must satisfy: handle validity and stale detection, type and one-link rules,
// cycle rejection, node removal taking its links, a topo order that is valid / cached / deterministic, undo and redo
// restoring the exact state (same handles, same values), groups, redo clearing, Validate for each error kind, slot
// reuse without history, and table growth.
//
// Usage (see dod_api_tests.cpp and entity_variant_api_tests.cpp):
//     namespace G = graph;          // or graph::entity_variant
//     #define GRAPH_API_PREFIX Dod  // test names become DodStaleHandles, EntityVariantStaleHandles, ...
//     #include "api_tests.inl"
#include <algorithm>
#include <vector>

#include <doctest/doctest.h>

#define GRAPH_API_PASTE_INNER(a, b) a##b
#define GRAPH_API_PASTE(a, b) GRAPH_API_PASTE_INNER(a, b)
#define GRAPH_API_STRINGIZE_INNER(text) #text
#define GRAPH_API_STRINGIZE(text) GRAPH_API_STRINGIZE_INNER(text)
#define GRAPH_API_TEST_NAMED(name) TEST_CASE(GRAPH_API_STRINGIZE(name))
// One more expansion level so GRAPH_API_PREFIX is replaced before TEST_CASE pastes the name.
#define GRAPH_API_TEST(name) GRAPH_API_TEST_NAMED(GRAPH_API_PASTE(GRAPH_API_PREFIX, name))

namespace
{
using graph::Direction;
using graph::Error;
using graph::LinkHandle;
using graph::NodeHandle;
using graph::SocketHandle;
using graph::TypeId;

constexpr TypeId FLOAT = 0;
constexpr TypeId VEC3 = 1;
constexpr TypeId COLOR = 2;
constexpr u32 TYPE_COUNT = 3;

constexpr TypeId ONE_FLOAT[] = { FLOAT };
constexpr TypeId TWO_FLOATS[] = { FLOAT, FLOAT };

graph::TypeRules MakeRules(bool oneLinkPerInput = true)
{
    graph::TypeRules rules = G::TypeRulesCreate(TYPE_COUNT, oneLinkPerInput);
    G::TypeRulesAllowConversion(rules, FLOAT, VEC3);  // broadcast a scalar
    G::TypeRulesAllowConversion(rules, COLOR, VEC3);
    return rules;
}

G::Graph MakeGraph(bool oneLinkPerInput = true, bool recordHistory = true, u32 capacity = 8)
{
    graph::GraphDesc desc;
    desc.nodeCapacity = capacity;
    desc.socketCapacity = capacity;
    desc.linkCapacity = capacity;
    desc.rules = MakeRules(oneLinkPerInput);
    desc.recordHistory = recordHistory;
    return G::GraphCreate(desc);
}

// A "math" node: two float inputs, one float output.
NodeHandle AddMath(G::Graph& g, u32 kind = 1, f32 param = 0.0f)
{
    NodeHandle node;
    const graph::NodeDesc desc = { .kind = kind, .param = param, .inputs = TWO_FLOATS, .outputs = ONE_FLOAT };
    return G::AddNode(g, desc, &node) == Error::NONE ? node : NodeHandle{};
}

SocketHandle Out(const G::Graph& g, NodeHandle node, u32 slot = 0)
{
    return G::FindSocket(g, node, Direction::OUTPUT, slot);
}

SocketHandle In(const G::Graph& g, NodeHandle node, u32 slot = 0)
{
    return G::FindSocket(g, node, Direction::INPUT, slot);
}

Error Link(G::Graph& g, NodeHandle from, NodeHandle to, u32 inputSlot = 0, LinkHandle* out = nullptr)
{
    return G::AddLink(g, Out(g, from), In(g, to, inputSlot), out);
}

// Snapshot / Take / Same compare two graph states through the public API only, so one code serves both flavours.
// Full observable state: every live row with its handle and column values, in ascending index order.
struct Snapshot
{
    std::vector<graph::NodeRecord> nodes;
    std::vector<graph::SocketRecord> sockets;
    std::vector<graph::LinkRecord> links;
};

Snapshot Take(const G::Graph& g)
{
    Snapshot snapshot;
    std::vector<NodeHandle> nodes;
    std::vector<SocketHandle> sockets;
    std::vector<LinkHandle> links;
    G::ListNodes(g, nodes);
    G::ListSockets(g, sockets);
    G::ListLinks(g, links);
    for (NodeHandle node : nodes)
    {
        G::GetNode(g, node, &snapshot.nodes.emplace_back());
    }
    for (SocketHandle socket : sockets)
    {
        G::GetSocket(g, socket, &snapshot.sockets.emplace_back());
    }
    for (LinkHandle link : links)
    {
        G::GetLink(g, link, &snapshot.links.emplace_back());
    }
    return snapshot;
}

bool Same(const Snapshot& a, const Snapshot& b)
{
    if (a.nodes.size() != b.nodes.size() || a.sockets.size() != b.sockets.size() || a.links.size() != b.links.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.nodes.size(); ++i)
    {
        const graph::NodeRecord& x = a.nodes[i];
        const graph::NodeRecord& y = b.nodes[i];
        if (x.node != y.node || x.kind != y.kind || x.param != y.param)
        {
            return false;
        }
    }
    for (size_t i = 0; i < a.sockets.size(); ++i)
    {
        const graph::SocketRecord& x = a.sockets[i];
        const graph::SocketRecord& y = b.sockets[i];
        if (x.socket != y.socket || x.node != y.node || x.type != y.type || x.direction != y.direction ||
            x.slot != y.slot)
        {
            return false;
        }
    }
    for (size_t i = 0; i < a.links.size(); ++i)
    {
        const graph::LinkRecord& x = a.links[i];
        const graph::LinkRecord& y = b.links[i];
        if (x.link != y.link || x.from != y.from || x.to != y.to)
        {
            return false;
        }
    }
    return true;
}

// Every link goes from an earlier to a later node in `order`, and every live node appears exactly once.
bool OrderIsTopological(const G::Graph& g, std::span<const NodeHandle> order)
{
    if (order.size() != G::NodeCount(g))
    {
        return false;
    }
    std::vector<NodeHandle> nodes(order.begin(), order.end());
    std::vector<LinkHandle> links;
    G::ListLinks(g, links);
    for (LinkHandle link : links)
    {
        graph::LinkRecord record;
        graph::SocketRecord from;
        graph::SocketRecord to;
        G::GetLink(g, link, &record);
        if (G::GetSocket(g, record.from, &from) != Error::NONE || G::GetSocket(g, record.to, &to) != Error::NONE)
        {
            return false;
        }
        const auto fromAt = std::find(nodes.begin(), nodes.end(), from.node);
        const auto toAt = std::find(nodes.begin(), nodes.end(), to.node);
        if (fromAt == nodes.end() || toAt == nodes.end() || fromAt >= toAt)
        {
            return false;
        }
    }
    return true;
}

// Seeded xorshift so random graphs are the same on every run and compiler.
struct Rng
{
    u32 state = 0x9e3779b9u;
};

u32 Next(Rng& rng)
{
    rng.state ^= rng.state << 13;
    rng.state ^= rng.state >> 17;
    rng.state ^= rng.state << 5;
    return rng.state;
}

// Random DAG: node i may take inputs only from nodes before it, so it is acyclic by construction.
std::vector<NodeHandle> BuildRandomDag(G::Graph& g, u32 count, u32 seed)
{
    Rng rng = { seed };
    std::vector<NodeHandle> nodes;
    for (u32 i = 0; i < count; ++i)
    {
        nodes.push_back(AddMath(g, i));
        for (u32 slot = 0; slot < 2 && i > 0; ++slot)
        {
            if (Next(rng) % 3 != 0)
            {
                Link(g, nodes[Next(rng) % i], nodes[i], slot);
            }
        }
    }
    return nodes;
}
}  // namespace

GRAPH_API_TEST(AddNodeAndQuery)
{
    G::Graph g = MakeGraph();
    const TypeId inputs[] = { FLOAT, VEC3 };
    const TypeId outputs[] = { COLOR };
    NodeHandle node;
    REQUIRE(
        G::AddNode(g, { .kind = 7, .param = 0.5f, .inputs = inputs, .outputs = outputs }, &node) == Error::NONE
    );
    CHECK(G::IsValid(g, node));
    CHECK((G::NodeCount(g) == 1 && G::SocketCount(g) == 3 && G::LinkCount(g) == 0));
    graph::NodeRecord record;
    REQUIRE(G::GetNode(g, node, &record) == Error::NONE);
    CHECK((record.kind == 7 && record.param == 0.5f));
    graph::SocketRecord socket;
    REQUIRE(G::GetSocket(g, In(g, node, 1), &socket) == Error::NONE);
    CHECK((socket.node == node && socket.type == VEC3 && socket.direction == Direction::INPUT && socket.slot == 1));
    REQUIRE(G::GetSocket(g, Out(g, node), &socket) == Error::NONE);
    CHECK((socket.type == COLOR && socket.direction == Direction::OUTPUT && socket.slot == 0));
    CHECK(core::HandleIsNull(In(g, node, 2)));
    // An unknown socket type is rejected up front.
    const TypeId bad[] = { 9 };
    CHECK(G::AddNode(g, { .inputs = bad }, nullptr) == Error::INVALID_ARGUMENT);
    // AddSocket appends with the next slot index of its direction.
    SocketHandle extra;
    REQUIRE(G::AddSocket(g, node, Direction::INPUT, COLOR, &extra) == Error::NONE);
    CHECK((In(g, node, 2) == extra && G::SocketCount(g) == 4));
    G::GraphDestroy(g);
}

GRAPH_API_TEST(StaleHandlesAreDetected)
{
    G::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    const SocketHandle aOut = Out(g, a);
    LinkHandle link;
    REQUIRE(Link(g, a, b, 0, &link) == Error::NONE);
    REQUIRE(G::RemoveNode(g, a) == Error::NONE);
    CHECK((!G::IsValid(g, a) && !G::IsValid(g, aOut) && !G::IsValid(g, link)));
    graph::NodeRecord record;
    CHECK(G::GetNode(g, a, &record) == Error::STALE_HANDLE);
    CHECK(G::RemoveNode(g, a) == Error::STALE_HANDLE);
    CHECK(G::RemoveLink(g, link) == Error::STALE_HANDLE);
    CHECK(G::SetNodeParam(g, a, 1.0f) == Error::STALE_HANDLE);
    CHECK(G::AddLink(g, aOut, In(g, b), nullptr) == Error::STALE_HANDLE);
    CHECK(G::AddSocket(g, a, Direction::INPUT, FLOAT, nullptr) == Error::STALE_HANDLE);
    CHECK((!G::IsValid(g, NodeHandle{}) && !G::IsValid(g, SocketHandle{})));
    // Once the history is gone the slot is reused: the new node must not answer to the old handle.
    G::ClearHistory(g);
    std::vector<NodeHandle> added;
    for (u32 i = 0; i < 8; ++i)
    {
        added.push_back(AddMath(g));
    }
    CHECK(!G::IsValid(g, a));
    for (NodeHandle node : added)
    {
        CHECK((node != a && G::IsValid(g, node)));
    }
    G::GraphDestroy(g);
}

GRAPH_API_TEST(TypeRulesAndInputRule)
{
    G::Graph g = MakeGraph();
    const TypeId floatOut[] = { FLOAT };
    const TypeId vec3Out[] = { VEC3 };
    const TypeId vec3In[] = { VEC3 };
    const TypeId floatIn[] = { FLOAT };
    NodeHandle f, v, sinkVec, sinkFloat;
    G::AddNode(g, { .outputs = floatOut }, &f);
    G::AddNode(g, { .outputs = vec3Out }, &v);
    G::AddNode(g, { .inputs = vec3In }, &sinkVec);
    G::AddNode(g, { .inputs = floatIn }, &sinkFloat);
    CHECK((G::TypeRulesCanConnect(g.rules, FLOAT, VEC3) && !G::TypeRulesCanConnect(g.rules, VEC3, FLOAT)));
    CHECK(G::AddLink(g, Out(g, v), In(g, sinkFloat), nullptr) == Error::TYPE_MISMATCH);  // no narrowing
    CHECK(G::AddLink(g, In(g, sinkFloat), Out(g, f), nullptr) == Error::DIRECTION_MISMATCH);
    CHECK(G::AddLink(g, Out(g, f), In(g, sinkVec), nullptr) == Error::NONE);  // allowed conversion
    CHECK(G::AddLink(g, Out(g, v), In(g, sinkVec), nullptr) == Error::INPUT_OCCUPIED);
    CHECK(G::LinkCount(g) == 1);
    G::GraphDestroy(g);

    // Multi-input rule: a second link is fine, the same pair twice is not.
    G::Graph multi = MakeGraph(false);
    G::AddNode(multi, { .outputs = floatOut }, &f);
    G::AddNode(multi, { .outputs = vec3Out }, &v);
    G::AddNode(multi, { .inputs = vec3In }, &sinkVec);
    CHECK(G::AddLink(multi, Out(multi, f), In(multi, sinkVec), nullptr) == Error::NONE);
    CHECK(G::AddLink(multi, Out(multi, v), In(multi, sinkVec), nullptr) == Error::NONE);
    CHECK(G::AddLink(multi, Out(multi, f), In(multi, sinkVec), nullptr) == Error::LINK_EXISTS);
    CHECK(G::LinkCount(multi) == 2);
    G::GraphDestroy(multi);
}

GRAPH_API_TEST(CyclesAreRejected)
{
    G::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    const NodeHandle c = AddMath(g);
    REQUIRE(Link(g, a, b) == Error::NONE);
    REQUIRE(Link(g, b, c) == Error::NONE);
    const u64 version = G::StructureVersion(g);
    CHECK(Link(g, c, a) == Error::CYCLE);     // closes a -> b -> c -> a
    CHECK(Link(g, b, b, 1) == Error::CYCLE);  // self loop
    CHECK(Link(g, a, c, 1) == Error::NONE);   // a shortcut is still acyclic
    CHECK(G::CanLink(g, Out(g, c), In(g, a, 1)) == Error::CYCLE);
    CHECK((G::LinkCount(g) == 3 && G::StructureVersion(g) == version + 1));  // rejected links changed nothing
    G::GraphDestroy(g);
}

GRAPH_API_TEST(RemoveNodeRemovesItsLinks)
{
    G::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    const NodeHandle c = AddMath(g);
    LinkHandle ab, bc, ac;
    Link(g, a, b, 0, &ab);
    Link(g, b, c, 0, &bc);
    Link(g, a, c, 1, &ac);
    REQUIRE(G::RemoveNode(g, b) == Error::NONE);
    CHECK((!G::IsValid(g, ab) && !G::IsValid(g, bc) && G::IsValid(g, ac)));
    CHECK((G::NodeCount(g) == 2 && G::SocketCount(g) == 6 && G::LinkCount(g) == 1));
    // The freed input of c accepts a new link (its list no longer holds the removed one).
    CHECK(Link(g, a, c, 0) == Error::NONE);
    CHECK(G::Validate(g, nullptr, 0) == 0);
    G::GraphDestroy(g);
}

// Version-counter test: no structural change means no rebuild (TopoRebuildCount stays), a data edit bumps only
// DataVersion, a structural edit rebuilds exactly once.
GRAPH_API_TEST(TopoOrderIsValidCachedAndDeterministic)
{
    G::Graph g = MakeGraph(true, true, 4);
    BuildRandomDag(g, 300, 12345);
    std::span<const NodeHandle> order;
    REQUIRE(G::TopoOrder(g, &order) == Error::NONE);
    CHECK(OrderIsTopological(g, order));
    CHECK(G::TopoRebuildCount(g) == 1);
    const std::vector<NodeHandle> first(order.begin(), order.end());

    // Cached: no structural change, no rebuild. A parameter edit bumps only the data version.
    REQUIRE(G::TopoOrder(g, &order) == Error::NONE);
    const u64 structure = G::StructureVersion(g);
    const u64 data = G::DataVersion(g);
    REQUIRE(G::SetNodeParam(g, first[10], 3.0f) == Error::NONE);
    CHECK((G::StructureVersion(g) == structure && G::DataVersion(g) == data + 1));
    REQUIRE(G::TopoOrder(g, &order) == Error::NONE);
    CHECK(G::TopoRebuildCount(g) == 1);

    // A structural edit invalidates the cache; the next query rebuilds once.
    const NodeHandle extra = AddMath(g);
    CHECK(G::StructureVersion(g) == structure + 1);
    REQUIRE(G::TopoOrder(g, &order) == Error::NONE);
    CHECK((G::TopoRebuildCount(g) == 2 && order.size() == first.size() + 1));
    CHECK(OrderIsTopological(g, order));
    REQUIRE(G::TopoOrder(g, &order) == Error::NONE);
    CHECK(G::TopoRebuildCount(g) == 2);

    // Undoing that edit gives back exactly the first order (order depends on content, not history).
    REQUIRE(G::Undo(g) == Error::NONE);
    CHECK(!G::IsValid(g, extra));
    REQUIRE(G::TopoOrder(g, &order) == Error::NONE);
    CHECK(std::equal(order.begin(), order.end(), first.begin(), first.end()));

    // The same construction in a second graph yields the same order.
    G::Graph twin = MakeGraph(true, true, 4);
    BuildRandomDag(twin, 300, 12345);
    std::span<const NodeHandle> twinOrder;
    REQUIRE(G::TopoOrder(twin, &twinOrder) == Error::NONE);
    CHECK(std::equal(twinOrder.begin(), twinOrder.end(), first.begin(), first.end()));
    G::GraphDestroy(twin);
    G::GraphDestroy(g);
}

// The key undo test: after every command type, undo restores the previous state exactly and redo the next one; the
// retired-row machinery (DOD) or the Retired tag (entity store) is what keeps the handles identical.
GRAPH_API_TEST(UndoRedoRestoresExactState)
{
    G::Graph g = MakeGraph(true, true, 2);
    std::vector<NodeHandle> nodes = BuildRandomDag(g, 40, 777);
    std::vector<Snapshot> states = { Take(g) };
    const size_t base = states.size();
    const u32 baseCommands = static_cast<u32>(g.history.commands.size());

    // A mix of every command type, snapshot after each.
    REQUIRE(G::RemoveNode(g, nodes[5]) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(G::SetNodeKind(g, nodes[6], 99) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(G::SetNodeParam(g, nodes[6], -2.5f) == Error::NONE);
    states.push_back(Take(g));
    const NodeHandle added = AddMath(g, 42);
    states.push_back(Take(g));
    REQUIRE(Link(g, nodes[39], added, 1) == Error::NONE);
    states.push_back(Take(g));
    std::vector<LinkHandle> links;
    G::ListLinks(g, links);
    REQUIRE(G::RemoveLink(g, links[links.size() / 2]) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(G::AddSocket(g, added, Direction::OUTPUT, VEC3, nullptr) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(G::RemoveNode(g, nodes[0]) == Error::NONE);
    states.push_back(Take(g));
    REQUIRE(G::RemoveNode(g, added) == Error::NONE);
    states.push_back(Take(g));

    for (size_t i = states.size() - 1; i >= base; --i)
    {
        REQUIRE(G::Undo(g) == Error::NONE);
        CHECK_MESSAGE(Same(Take(g), states[i - 1]), "undo must restore the previous state exactly");
    }
    CHECK(g.history.undoCount == baseCommands);
    for (size_t i = base; i < states.size(); ++i)
    {
        REQUIRE(G::Redo(g) == Error::NONE);
        CHECK_MESSAGE(Same(Take(g), states[i]), "redo must restore the next state exactly");
    }
    CHECK(G::Redo(g) == Error::NOTHING_TO_REDO);
    CHECK(G::Validate(g, nullptr, 0) == 0);

    // Undo everything, including the construction: the graph is empty, and redo brings back the same handles.
    while (G::CanUndo(g))
    {
        G::Undo(g);
    }
    CHECK((G::NodeCount(g) == 0 && G::SocketCount(g) == 0 && G::LinkCount(g) == 0));
    CHECK(G::Undo(g) == Error::NOTHING_TO_UNDO);
    while (G::CanRedo(g))
    {
        G::Redo(g);
    }
    CHECK(Same(Take(g), states.back()));
    G::GraphDestroy(g);
}

GRAPH_API_TEST(NewCommandClearsRedo)
{
    G::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    REQUIRE(G::Undo(g) == Error::NONE);
    CHECK((!G::IsValid(g, b) && G::CanRedo(g)));
    const NodeHandle c = AddMath(g);
    CHECK((!G::CanRedo(g) && G::Redo(g) == Error::NOTHING_TO_REDO));
    CHECK((G::IsValid(g, a) && G::IsValid(g, c) && !G::IsValid(g, b) && c != b));
    CHECK(G::NodeCount(g) == 2);
    G::GraphDestroy(g);
}

GRAPH_API_TEST(CommandGroupUndoesAsOneStep)
{
    G::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    LinkHandle old;
    REQUIRE(Link(g, a, b, 0, &old) == Error::NONE);
    const Snapshot before = Take(g);
    // "Replace the link into b": remove + add, one undo step.
    const NodeHandle c = AddMath(g);
    G::BeginCommandGroup(g);
    REQUIRE(G::RemoveLink(g, old) == Error::NONE);
    REQUIRE(Link(g, c, b) == Error::NONE);
    CHECK(G::EndCommandGroup(g) == Error::NONE);
    CHECK(G::EndCommandGroup(g) == Error::INVALID_ARGUMENT);
    REQUIRE(G::Undo(g) == Error::NONE);  // the group
    CHECK((G::IsValid(g, old) && G::IsValid(g, c) && G::LinkCount(g) == 1));
    REQUIRE(G::Undo(g) == Error::NONE);  // AddMath(c)
    CHECK(Same(Take(g), before));
    G::GraphDestroy(g);
}

GRAPH_API_TEST(ValidateReportsEachError)
{
    G::Graph g = MakeGraph();
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    REQUIRE(Link(g, a, b) == Error::NONE);
    CHECK(G::Validate(g, nullptr, 0) == 0);

    // The loader path skips the checks; Validate finds what it let through.
    graph::ValidationIssue issues[8];
    LinkHandle back;
    REQUIRE(G::AddLinkUnchecked(g, Out(g, b), In(g, a), &back) == Error::NONE);  // b -> a closes a cycle
    std::span<const NodeHandle> order;
    CHECK((G::TopoOrder(g, &order) == Error::CYCLE && order.empty()));
    u32 count = G::Validate(g, issues, 8);
    REQUIRE(count == 1);
    CHECK((issues[0].error == Error::CYCLE && (issues[0].node == a || issues[0].node == b)));
    REQUIRE(G::RemoveLink(g, back) == Error::NONE);
    CHECK(G::Validate(g, nullptr, 0) == 0);

    // Dangling: the far end is a socket of a removed node.
    const NodeHandle gone = AddMath(g);
    const SocketHandle goneIn = In(g, gone);
    G::RemoveNode(g, gone);
    LinkHandle dangling;
    G::AddLinkUnchecked(g, Out(g, b), goneIn, &dangling);
    // Reversed direction, and a second link into an occupied input.
    LinkHandle reversed, second;
    const NodeHandle c = AddMath(g);
    G::AddLinkUnchecked(g, In(g, c, 1), Out(g, a), &reversed);
    G::AddLinkUnchecked(g, Out(g, a), In(g, b), &second);
    count = G::Validate(g, issues, 8);
    REQUIRE(count == 3);
    bool sawDangling = false, sawReversed = false, sawOccupied = false;
    for (u32 i = 0; i < count; ++i)
    {
        sawDangling |= issues[i].error == Error::DANGLING_LINK && issues[i].link == dangling;
        sawReversed |= issues[i].error == Error::DIRECTION_MISMATCH && issues[i].link == reversed;
        sawOccupied |= issues[i].error == Error::INPUT_OCCUPIED && issues[i].node == b;
    }
    CHECK((sawDangling && sawReversed && sawOccupied));
    // Capacity smaller than the issue count: the count is still the total.
    CHECK(G::Validate(g, issues, 1) == 3);
    G::RemoveLink(g, dangling);
    G::RemoveLink(g, reversed);
    G::RemoveLink(g, second);
    CHECK(G::Validate(g, nullptr, 0) == 0);

    // Tightened type rules turn an existing link into a type mismatch.
    const TypeId colorOut[] = { COLOR };
    const TypeId vec3In[] = { VEC3 };
    NodeHandle colorNode, vecNode;
    G::AddNode(g, { .outputs = colorOut }, &colorNode);
    G::AddNode(g, { .inputs = vec3In }, &vecNode);
    REQUIRE(G::AddLink(g, Out(g, colorNode), In(g, vecNode), nullptr) == Error::NONE);
    G::SetTypeRules(g, G::TypeRulesCreate(TYPE_COUNT));
    count = G::Validate(g, issues, 8);
    CHECK((count == 1 && issues[0].error == Error::TYPE_MISMATCH));
    G::GraphDestroy(g);
}

GRAPH_API_TEST(WithoutHistorySlotsAreReusedAtOnce)
{
    G::Graph g = MakeGraph(true, false);
    const NodeHandle a = AddMath(g);
    const NodeHandle b = AddMath(g);
    REQUIRE(Link(g, a, b) == Error::NONE);
    CHECK((!G::CanUndo(g) && G::Undo(g) == Error::NOTHING_TO_UNDO));
    REQUIRE(G::RemoveNode(g, a) == Error::NONE);
    CHECK((G::LinkCount(g) == 0 && G::NodeCount(g) == 1));
    const NodeHandle again = AddMath(g);
    CHECK((G::IsValid(g, again) && !G::IsValid(g, a) && again != a));
    G::GraphDestroy(g);
}

GRAPH_API_TEST(TablesGrowAndKeepHandles)
{
    G::Graph g = MakeGraph(true, true, 1);
    std::vector<NodeHandle> nodes = BuildRandomDag(g, 2000, 99);
    CHECK((G::NodeCount(g) == 2000 && G::SocketCount(g) == 6000));
    for (u32 i = 0; i < nodes.size(); i += 97)
    {
        graph::NodeRecord record;
        CHECK((G::GetNode(g, nodes[i], &record) == Error::NONE && record.kind == i));
    }
    std::span<const NodeHandle> order;
    REQUIRE(G::TopoOrder(g, &order) == Error::NONE);
    CHECK(OrderIsTopological(g, order));
    CHECK(G::Validate(g, nullptr, 0) == 0);
    G::GraphDestroy(g);
}
