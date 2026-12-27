// Source/Graph/Tests/SupportTests.cpp
// Building blocks: HandlePool growth and the retire/revive/release life cycle, TypeRules, the benchmarks' helpers.
// Covers what the API tests (APITests.cpp) cannot see directly: HandlePoolLifecycle.h, the type-rule bit masks
// (GraphTypes.cpp) and Bench/BenchSupport.h.

#include <vector>

#include "doctest/doctest.h"

#include "Core/Assert.h"
#include "Graph/Bench/BenchSupport.h"
#include "Graph/GraphTypes.h"
#include "Graph/HandlePoolLifecycle.h"

namespace
{
	struct PoolItem
	{
		u32 value = 0;
	};

	u32 g_TypeRulesAssertCount = 0;

	void CountTypeRulesAsserts(const char*, const char*, const char*, int)
	{
		++g_TypeRulesAssertCount;
	}
} // namespace

// More types than the table holds are reported in a debug build and clamped, never written past the table.
TEST_CASE("GraphTypeRulesTooManyTypesAssertAndClamp")
{
	g_TypeRulesAssertCount = 0;
	const core::AssertHandler previous = core::SetAssertHandler(CountTypeRulesAsserts);
	const graph::TypeRules rules = graph::MakeTypeRules(graph::MAX_SOCKET_TYPES + 1);
	const graph::TypeRules fullRules = graph::MakeTypeRules(graph::MAX_SOCKET_TYPES);
	core::SetAssertHandler(previous);
	CHECK(rules.m_TypeCount == graph::MAX_SOCKET_TYPES);
	CHECK(fullRules.m_TypeCount == graph::MAX_SOCKET_TYPES);
#if CORE_ASSERTS_ENABLED
	CHECK(g_TypeRulesAssertCount == 1);
#else
	CHECK(g_TypeRulesAssertCount == 0);
#endif
}

// Growth copies the arrays and relinks the free list; handles issued before must stay valid and holes must survive.
TEST_CASE("GraphPoolGrowKeepsHandles")
{
	core::HandlePool<PoolItem> pool = core::CreateHandlePool<PoolItem>(2, core::HeapAllocator());
	const core::Handle<PoolItem> a = graph::AllocateHandleWithGrowth(pool, PoolItem{ 1 });
	const core::Handle<PoolItem> b = graph::AllocateHandleWithGrowth(pool, PoolItem{ 2 });
	core::FreeHandle(pool, a); // a hole on the old free list must survive the growth

	for (u32 i = 0; i < 40; ++i)
	{
		REQUIRE(!core::IsNullHandle(graph::AllocateHandleWithGrowth(pool, PoolItem{ 100 + i })));
	}

	CHECK((pool.m_Slots.m_Capacity >= 41 && pool.m_Slots.m_Count == 41));
	CHECK((core::FindHandlePoolItem(pool, b)->value == 2 &&
		core::FindHandlePoolItem(pool, a) == nullptr));

	core::DestroyHandlePool(pool);
}

// The three-state life cycle: in use -> retired (stale handle, slot kept) -> revived (same handle) -> released
// (generation bumped, slot reusable, the old handle stale forever).
TEST_CASE("GraphPoolRetireReviveRelease")
{
	core::HandlePool<PoolItem> pool = core::CreateHandlePool<PoolItem>(1, core::HeapAllocator());
	const core::Handle<PoolItem> a = core::AllocateHandle(pool, PoolItem{ 5 });
	CHECK(graph::RetireHandle(pool, a));
	CHECK((!core::IsHandleValid(pool, a) && pool.m_Slots.m_Count == 0));
	CHECK(core::IsNullHandle(core::AllocateHandle(pool))); // retired slot is not free
	CHECK((graph::ReviveHandle(pool, a) && core::FindHandlePoolItem(pool, a)->value == 5));
	CHECK((graph::RetireHandle(pool, a) && graph::FreeRetiredHandle(pool, a)));
	CHECK(!graph::ReviveHandle(pool, a)); // generation moved on: the old handle is stale for good
	const core::Handle<PoolItem> b = core::AllocateHandle(pool);
	CHECK((b.m_Index == a.m_Index && b.m_Generation == a.m_Generation + 1));
	core::DestroyHandlePool(pool);
}

// m_AcceptedTypeMasks[to] bit `from`: a type accepts itself, conversions are one-directional extra bits, bad ids are rejected.
TEST_CASE("GraphTypeRulesAcceptSelfAndConversions")
{
	graph::TypeRules rules = graph::MakeTypeRules(3);
	CHECK((graph::CanConnectTypes(rules, 1, 1) && !graph::CanConnectTypes(rules, 0, 1)));
	CHECK(graph::AllowTypeConversion(rules, 0, 1) == graph::Error::NONE);
	CHECK((graph::CanConnectTypes(rules, 0, 1) && !graph::CanConnectTypes(rules, 1, 0)));
	CHECK(graph::AllowTypeConversion(rules, 0, 3) == graph::Error::INVALID_ARGUMENT);
	CHECK(!graph::CanConnectTypes(rules, 0, 5));
	CHECK(graph::ErrorName(graph::Error::CYCLE)[0] == 'C');
}

// The first type id past the table and the first slot past the pool are refused, not read.
TEST_CASE("GraphTypeRulesAndPoolRefuseTheFirstIndexPastTheEnd")
{
	graph::TypeRules rules = graph::MakeTypeRules(3);
	CHECK(graph::AllowTypeConversion(rules, 3, 0) == graph::Error::INVALID_ARGUMENT);
	CHECK(graph::AllowTypeConversion(rules, 0, 3) == graph::Error::INVALID_ARGUMENT);
	rules.m_AcceptedTypeMasks[0] = ~u64{ 0 };
	rules.m_AcceptedTypeMasks[3] = ~u64{ 0 };
	CHECK((!graph::CanConnectTypes(rules, 3, 0) && !graph::CanConnectTypes(rules, 0, 3)));

	core::HandlePool<PoolItem> pool = core::CreateHandlePool<PoolItem>(2, core::HeapAllocator());
	const core::Handle<PoolItem> item = core::AllocateHandle(pool, PoolItem{ 5 });
	core::Handle<PoolItem> pastTheEnd = item;
	pastTheEnd.m_Index = pool.m_Slots.m_Capacity;
	CHECK(!graph::IsHandleRetired(pool, item));
	CHECK(!graph::IsHandleRetired(pool, pastTheEnd));
	REQUIRE(graph::RetireHandle(pool, item));
	CHECK(graph::IsHandleRetired(pool, item));
	core::DestroyHandlePool(pool);
}

// The benchmarks refuse a list they cannot read in full: reading on would never reach the end of it, and a width of 0
// would be divided by.
TEST_CASE("GraphBenchCountListRefusesBadTextAndZero")
{
	std::vector<u32> counts;
	CHECK(graph::bench::ParseCountList("1000,10000", counts));
	CHECK((counts == std::vector<u32>{ 1000, 10000 }));
	CHECK(graph::bench::ParseCountList("7", counts));
	CHECK((counts == std::vector<u32>{ 7 }));
	const char* const refused[] =
	{
		"",
		"x",
		"1000,x",
		"1000;2000",
		"1000,",
		",1000",
		"1000,,2000",
		"0",
		"100,0",
		"-1",
		"4294967296",
		"12 ",
	};

	for (const char* text : refused)
	{
		INFO(text);
		CHECK(!graph::bench::ParseCountList(text, counts));
		CHECK(counts.empty());
	}
}

// What a benchmark does between two cold measurements: the order is built again, the graph does not grow.
TEST_CASE("GraphBenchColdOrderKeepsTheGraphTheSameSize")
{
	graph::Graph g = graph::CreateGraph({});
	REQUIRE(graph::AddNode(g, {}, nullptr) == graph::Error::NONE);
	std::span<const graph::NodeHandle> order;
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	graph::bench::InvalidateTopologicalOrder(g);
	REQUIRE(graph::TopologicalOrder(g, &order) == graph::Error::NONE);
	CHECK(graph::TopologicalOrderRebuildCount(g) == 2);
	CHECK((graph::NodeCount(g) == 1 && order.size() == 1));
	graph::DestroyGraph(g);
}
