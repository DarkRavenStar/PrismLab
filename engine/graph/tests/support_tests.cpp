// engine/graph/tests/support_tests.cpp
// Building blocks: HandlePool growth and the retire/revive/release life cycle, TypeRules.
// Paradigm: DOD. Plain test cases over plain data (a HandlePool of a small struct, a TypeRules table); no classes.
// Covers what the shared API tests (api_tests.inl) cannot see directly: handle_pool_ext.h (DOD flavour only), the
// type-rule bit masks (types.cpp), and one entity store-only fact: a removed node's entity stays alive in the engine under the
// Retired tag until the history releases it (the entity store twin of the DOD retired slot).
#include <graph/entity_variant/graph_entity_variant.h>
#include <graph/handle_pool_ext.h>
#include <graph/types.h>
#include <doctest/doctest.h>

namespace
{
struct Item
{
    u32 value = 0;
};
}  // namespace

// Growth copies the arrays and relinks the free list; handles issued before must stay valid and holes must survive.
TEST_CASE("GraphPoolGrowKeepsHandles")
{
    core::HandlePool<Item> pool = core::HandlePoolCreate<Item>(2);
    const core::Handle<Item> a = graph::HandleAllocGrow(pool, Item{ 1 });
    const core::Handle<Item> b = graph::HandleAllocGrow(pool, Item{ 2 });
    core::HandleFree(pool, a);  // a hole on the old free list must survive the growth
    for (u32 i = 0; i < 40; ++i)
    {
        REQUIRE(!core::HandleIsNull(graph::HandleAllocGrow(pool, Item{ 100 + i })));
    }
    CHECK((pool.capacity >= 41 && pool.count == 41));
    CHECK((core::HandleGet(pool, b)->value == 2 && core::HandleGet(pool, a) == nullptr));
    core::HandlePoolDestroy(pool);
}

// The three-state life cycle: in use -> retired (stale handle, slot kept) -> revived (same handle) -> released
// (generation bumped, slot reusable, the old handle stale forever).
TEST_CASE("GraphPoolRetireReviveRelease")
{
    core::HandlePool<Item> pool = core::HandlePoolCreate<Item>(1);
    const core::Handle<Item> a = core::HandleAlloc(pool, Item{ 5 });
    CHECK(graph::HandleRetire(pool, a));
    CHECK((!core::HandleIsValid(pool, a) && pool.count == 0));
    CHECK(core::HandleIsNull(core::HandleAlloc(pool)));  // retired slot is not free
    CHECK((graph::HandleRevive(pool, a) && core::HandleGet(pool, a)->value == 5));
    CHECK((graph::HandleRetire(pool, a) && graph::HandleReleaseRetired(pool, a)));
    CHECK(!graph::HandleRevive(pool, a));  // generation moved on: the old handle is stale for good
    const core::Handle<Item> b = core::HandleAlloc(pool);
    CHECK((b.index == a.index && b.generation == a.generation + 1));
    core::HandlePoolDestroy(pool);
}

// accepts[to] bit `from`: a type accepts itself, conversions are one-directional extra bits, bad ids are rejected.
TEST_CASE("GraphTypeRules")
{
    graph::TypeRules rules = graph::TypeRulesCreate(3);
    CHECK((graph::TypeRulesCanConnect(rules, 1, 1) && !graph::TypeRulesCanConnect(rules, 0, 1)));
    CHECK(graph::TypeRulesAllowConversion(rules, 0, 1) == graph::Error::NONE);
    CHECK((graph::TypeRulesCanConnect(rules, 0, 1) && !graph::TypeRulesCanConnect(rules, 1, 0)));
    CHECK(graph::TypeRulesAllowConversion(rules, 0, 3) == graph::Error::INVALID_ARGUMENT);
    CHECK(!graph::TypeRulesCanConnect(rules, 0, 5));
    CHECK(graph::ErrorName(graph::Error::CYCLE)[0] == 'C');
}

// The entity store flavour keeps a removed node's entity alive in the engine (tag Retired) until the history releases it.
TEST_CASE("GraphEntityVariantRetiredEntityStaysAlive")
{
    namespace E = graph::entity_variant;
    graph::GraphDesc desc;
    desc.rules = graph::TypeRulesCreate(1);
    E::Graph g = E::GraphCreate(desc);
    const graph::TypeId output[] = { 0 };
    graph::NodeHandle node;
    REQUIRE(E::AddNode(g, { .kind = 3, .param = 1.5f, .outputs = output }, &node) == graph::Error::NONE);
    const entities::EntityHandle entity{ node.index, node.generation - 1 };  // graph handles start at generation 1
    CHECK((g.entities->IsAlive(entity) && (*g.entities)[entity.m_Index].m_Archetype == g.archetypes.node));
    REQUIRE(E::RemoveNode(g, node) == graph::Error::NONE);
    CHECK(!E::IsValid(g, node));
    CHECK((g.entities->IsAlive(entity) && (*g.entities)[entity.m_Index].m_Archetype == g.archetypes.nodeRetired));
    CHECK((E::NodeCount(g) == 0 && E::SocketCount(g) == 0));
    REQUIRE(E::Undo(g) == graph::Error::NONE);
    graph::NodeRecord record;
    REQUIRE(E::GetNode(g, node, &record) == graph::Error::NONE);
    CHECK((record.kind == 3 && record.param == 1.5f && E::SocketCount(g) == 1));
    REQUIRE(E::Redo(g) == graph::Error::NONE);
    E::ClearHistory(g);  // releases the retired rows: the engine entity is gone, the old handle stays stale
    CHECK((!g.entities->IsAlive(entity) && !E::IsValid(g, node)));
    E::GraphDestroy(g);
}
