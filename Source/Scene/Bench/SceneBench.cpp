// Source/Scene/Bench/SceneBench.cpp
// prismlab_scene_propagation_bench: transform propagation of the scene tables at 10k / 100k / 1M nodes.
//
// Usage: prismlab_scene_propagation_bench [--repeat N] [--sizes 10000,100000,1000000] [--workers 0,4,8]
//                                         [--backend dod|entities|entities-native|both]
// Best of N runs (default 7). Not a CTest test; build in Release and run with nothing else running.
// Paradigm: DOD. Free functions over the public tables of Scene.h; the only class used is jobs::JobSystem.
//
// Part 1 measures the shipped UpdateTransforms on four hierarchy shapes: all rows dirty ("full"), 1 percent of the rows edited
// ("sparse") and nothing edited ("idle"), serial and with 0 / 4 / 8 workers.
// Part 2 measures the cost of finding the parent's world matrix: the same level-by-level kernel with the parent
// found four ways: (A) parent row index, the shipped layout; (B) parent slot of a handle, one extra indirection through the slot
// table; (C) parent handle (slot + generation), checked against the slot's generation; (D) no level order, each node walks to its
// root (the cost of not keeping rows sorted). All four produce the same matrices (checked by checksum).
// --backend runs part 1 on SceneBackend::DOD, ::ENTITIES (the Engine/Entities mirror, Scene/Entity/EntityMirror.h) or both (default dod); a
// row that ran the DOD kernel on the entity store backend (a build without Engine/Entities) prints "dod-fallback". Part 3 (with entities or both) measures a structural edit: one
// node created and destroyed, each followed by UpdateTransforms (the DOD flush re-sorts rows, the entity store mirror is rebuilt).
// --backend entities-native (builds with Engine/Entities) runs part 1 on an EntityScene driven directly, without the scene tables and the
// mirror between them: the same tree and columns, timing Update alone (the edits before it are not timed). "same" compares
// its world matrices with the DOD kernel's.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include "Jobs/JobSystem.h"
#include "Scene/Scene.h"
#if defined(SCENE_BENCH_HAS_ENTITIES)
	#include "Core/Hash.h"
	#include "Scene/Entity/EntityScene.h"
	#include "Scene/Entity/EntitySystems.h"
#endif

using namespace scene;

namespace
{
	constexpr u32 DEFAULT_REPEAT = 7;
	constexpr u32 SPARSE_PERCENT = 1;
	constexpr u32 CHAIN_COUNT = 1000; // the "chains" shape: this many roots, each a straight line
	constexpr u32 NAIVE_WALK_MAX_NODES = 1000000;
	constexpr u32 SEED = 20261107;

	enum class Shape : u8
	{
		FLAT, // every node a root: one level
		WIDE, // branching 16: 1M nodes in 6 levels
		NARROW, // branching 2: 1M nodes in 20 levels
		CHAINS, // 1000 straight lines: 1M nodes in 1000 levels of 1000 rows
	};

	const char* ShapeName(Shape shape)
	{
		switch (shape)
		{
		case Shape::FLAT:
			return "flat";
		case Shape::WIDE:
			return "wide (x16)";
		case Shape::NARROW:
			return "narrow (x2)";
		case Shape::CHAINS:
			return "1000 chains";
		}
		return "?";
	}

	f64 NowMs()
	{
		return std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	struct Rng
	{
		u32 m_State = SEED;

		u32 Next()
		{
			m_State ^= m_State << 13;
			m_State ^= m_State >> 17;
			m_State ^= m_State << 5;
			return m_State;
		}

		f32 Unit()
		{
			return static_cast<f32>(Next() & 0xffffu) / 65535.0f;
		}
	};

	LocalTransformComponent MakeLocal(Rng& rng)
	{
		LocalTransformComponent local;
		local.m_Position[0] = rng.Unit() - 0.5f;
		local.m_Position[1] = rng.Unit() - 0.5f;
		local.m_Position[2] = rng.Unit() - 0.5f;
		QuaternionFromAxisAngle({ 0.0f, 1.0f, 0.0f }, rng.Unit() * 0.5f, local.m_Rotation);
		return local;
	}

	// The creation index of node i's parent in `shape`, NO_ROW for a root. A parent is always created before its children.
	u32 ParentIndexOf(Shape shape, u32 i)
	{
		switch (shape)
		{
		case Shape::FLAT:
			break;
		case Shape::WIDE:
			return i == 0 ? NO_ROW : (i - 1) / 16;
		case Shape::NARROW:
			return i == 0 ? NO_ROW : (i - 1) / 2;
		case Shape::CHAINS:
			return i < CHAIN_COUNT ? NO_ROW : i - CHAIN_COUNT;
		}
		return NO_ROW;
	}

	// Builds a scene in level order (so the first flush moves nothing) and returns the handles in creation order.
	std::vector<NodeHandle> BuildScene(SceneTables& scene, Shape shape, u32 count)
	{
		Rng rng;
		ReserveNodes(scene, count);
		std::vector<NodeHandle> handles;
		handles.reserve(count);
		for (u32 i = 0; i < count; ++i)
		{
			NodeDesc desc;
			desc.m_Local = MakeLocal(rng);
			const u32 parent = ParentIndexOf(shape, i);
			desc.m_Parent = parent == NO_ROW ? NodeHandle{} : handles[parent];
			handles.push_back(CreateNode(scene, desc));
		}
		FlushStructure(scene);
		return handles;
	}

	template <typename Function>
	f64 BestOf(u32 repeat, Function function)
	{
		f64 best = 1e30;
		for (u32 i = 0; i < repeat; ++i)
		{
			const f64 start = NowMs();
			function();
			best = std::min(best, NowMs() - start);
		}
		return best;
	}

	// The nodes the "sparse" column edits: SPARSE_PERCENT of the scene (at least one), the same on every call.
	std::vector<u32> SparsePicks(u32 count)
	{
		Rng rng;
		std::vector<u32> picks(std::max(1u, count / 100 * SPARSE_PERCENT));
		for (u32& pick : picks)
		{
			pick = rng.Next() % count;
		}
		return picks;
	}

	// ------------------------------------------------------------------------------------------------ part 1
	void RunShipped(Shape shape, u32 count, u32 repeat, const std::vector<u32>& workerCounts, SceneBackend backend)
	{
		SceneTables scene;
		SetSceneBackend(scene, backend);
		const std::vector<NodeHandle> handles = BuildScene(scene, shape, count);
		jobs::JobSystem inlineJobs({ .m_WorkerThreadCount = 0 });
		UpdateTransforms(scene, inlineJobs); // first full pass
		const u64 checksum = SceneChecksum(scene);
		std::printf
		(
			"%s %-12s %8u nodes %4u levels | serial full %8.3f ms |",
			SceneBackendName(backend),
			ShapeName(shape),
			count,
			LevelCount(scene),
			BestOf
			(
				repeat,
				[&]()
				{
					MarkAllDirty(scene);
					UpdateTransformsSerial(scene);
				}
			)
		);
		for (u32 workers : workerCounts)
		{
			jobs::JobSystem jobs({ .m_WorkerThreadCount = workers });
			const f64 full = BestOf
			(
				repeat,
				[&]()
				{
					MarkAllDirty(scene);
					UpdateTransforms(scene, jobs);
				}
			);
			const std::vector<u32> picks = SparsePicks(count);
			const f64 sparse = BestOf
			(
				repeat,
				[&]()
				{
					for (u32 pick : picks)
					{
						SetLocal(scene, handles[pick], scene.m_Locals[RowOf(scene, handles[pick])]);
					}
					UpdateTransforms(scene, jobs);
				}
			);
			const f64 idle = BestOf
			(
				repeat,
				[&]()
				{
					UpdateTransforms(scene, jobs);
				}
			);
			std::printf(" %uw full %8.3f sparse %8.3f idle %6.4f |", workers, full, sparse, idle);
		}
		MarkAllDirty(scene);
		UpdateTransformsSerial(scene);
		std::printf
		(
			" %s%s\n",
			SceneChecksum(scene) == checksum ? "same" : "DIFFERENT",
			backend == SceneBackend::ENTITIES && scene.m_Runtime.m_EntityFallbackCount != 0 ? " dod-fallback" : ""
		);
	}

#if defined(SCENE_BENCH_HAS_ENTITIES)
	// ------------------------------------------------------------------------------------------------ part 1, EntityScene
	// Best of `repeat` runs of `function`; `prepare` runs before each one, outside the timed region.
	template <typename Prepare, typename Function>
	f64 BestOfPrepared(u32 repeat, Prepare prepare, Function function)
	{
		f64 best = 1e30;
		for (u32 i = 0; i < repeat; ++i)
		{
			prepare();
			const f64 start = NowMs();
			function();
			best = std::min(best, NowMs() - start);
		}
		return best;
	}

	// The tree BuildScene builds, as EntityScene objects: the same creation (level) order and local transforms, no meshes.
	std::vector<entities::EntityHandle> BuildEntityScene(EntityScene& scene, Shape shape, u32 count)
	{
		Rng rng;
		std::vector<entities::EntityHandle> handles;
		handles.reserve(count);
		for (u32 i = 0; i < count; ++i)
		{
			ObjectDesc desc;
			desc.m_Local = MakeLocal(rng);
			const u32 parent = ParentIndexOf(shape, i);
			desc.m_Parent = parent == NO_ROW ? entities::INVALID_ENTITY : handles[parent];
			handles.push_back(CreateObject(scene, desc));
		}
		return handles;
	}

	// Writes one object's local transform again, which marks it dirty without changing its value.
	void TouchLocal(EntityScene& scene, entities::EntityHandle object)
	{
		const LocalTransformComponent local = *GetLocalTransform(scene, object);
		SetLocalTransform(scene, object, local);
	}

	// What WorldChecksum returns when each object of `objects` holds the world matrix of the node in `nodes` with the same
	// creation index.
	u64 ExpectedWorldChecksum(
		SceneTables& reference,
		const std::vector<NodeHandle>& nodes,
		const std::vector<entities::EntityHandle>& objects
	)
	{
		std::vector<std::pair<u32, u32>> byEntity; // (entity index, creation index): WorldChecksum's order
		byEntity.reserve(objects.size());
		for (u32 i = 0; i < objects.size(); ++i)
		{
			byEntity.emplace_back(objects[i].m_Index, i);
		}
		std::sort(byEntity.begin(), byEntity.end());
		u64 hash = core::FNV1A_64_OFFSET_BASIS;
		for (const auto& [entityIndex, creationIndex] : byEntity)
		{
			const core::Affine& world = reference.m_Runtime.m_Worlds[RowOf(reference, nodes[creationIndex])];
			hash = core::Fnv1a64(&entityIndex, sizeof(entityIndex), hash);
			hash = core::Fnv1a64(world.m_Values, sizeof(world.m_Values), hash);
		}
		return hash;
	}

	// Part 1 on an EntityScene driven directly. An EntityScene is bound to one job system, so every worker count builds its own.
	void RunNativeEntity(Shape shape, u32 count, u32 repeat, const std::vector<u32>& workerCounts)
	{
		SceneTables reference;
		SetSceneBackend(reference, SceneBackend::DOD);
		const std::vector<NodeHandle> nodes = BuildScene(reference, shape, count);
		UpdateTransformsSerial(reference);
		bool isSame = true;
		{
			jobs::JobSystem inlineJobs({ .m_WorkerThreadCount = 0 });
			EntityScene scene(inlineJobs);
			const std::vector<entities::EntityHandle> objects = BuildEntityScene(scene, shape, count);
			HierarchyOrderSingleton& order = entities::GetSingleton<HierarchyOrderSingleton>(scene.m_World);
			order.m_Mode = HierarchyPassMode::SERIAL;
			Update(scene, 0.0f); // first full pass
			order.m_ChangedOnly = false;
			const f64 full = BestOfPrepared
			(
				repeat,
				[&]()
				{
					for (const entities::EntityHandle object : objects)
					{
						TouchLocal(scene, object);
					}
				},
				[&]()
				{
					Update(scene, 0.0f);
				}
			);
			std::printf
			(
				"entities-native %-12s %8u nodes %4u levels | serial full %8.3f ms |",
				ShapeName(shape),
				count,
				static_cast<u32>(order.m_BandStarts.size()) - 1,
				full
			);
			isSame = WorldChecksum(scene) == ExpectedWorldChecksum(reference, nodes, objects);
		}
		for (u32 workers : workerCounts)
		{
			jobs::JobSystem jobs({ .m_WorkerThreadCount = workers });
			EntityScene scene(jobs);
			const std::vector<entities::EntityHandle> objects = BuildEntityScene(scene, shape, count);
			HierarchyOrderSingleton& order = entities::GetSingleton<HierarchyOrderSingleton>(scene.m_World);
			Update(scene, 0.0f);
			order.m_ChangedOnly = false;
			const f64 full = BestOfPrepared
			(
				repeat,
				[&]()
				{
					for (const entities::EntityHandle object : objects)
					{
						TouchLocal(scene, object);
					}
				},
				[&]()
				{
					Update(scene, 0.0f);
				}
			);
			isSame = isSame && WorldChecksum(scene) == ExpectedWorldChecksum(reference, nodes, objects);
			order.m_ChangedOnly = true;
			const std::vector<u32> picks = SparsePicks(count);
			const f64 sparse = BestOfPrepared
			(
				repeat,
				[&]()
				{
					for (u32 pick : picks)
					{
						TouchLocal(scene, objects[pick]);
					}
				},
				[&]()
				{
					Update(scene, 0.0f);
				}
			);
			const f64 idle = BestOf
			(
				repeat,
				[&]()
				{
					Update(scene, 0.0f);
				}
			);
			std::printf(" %uw full %8.3f sparse %8.3f idle %6.4f |", workers, full, sparse, idle);
		}
		std::printf(" %s\n", isSame ? "same" : "DIFFERENT");
	}
#endif

	// ------------------------------------------------------------------------------------------------ part 3
	// One structural edit pair per sample: create a node under a root, propagate, destroy it, propagate.
	void RunStructural(Shape shape, u32 count, u32 repeat, u32 workers, SceneBackend backend)
	{
		SceneTables scene;
		SetSceneBackend(scene, backend);
		const std::vector<NodeHandle> handles = BuildScene(scene, shape, count);
		jobs::JobSystem jobs({ .m_WorkerThreadCount = workers });
		UpdateTransforms(scene, jobs);
		const f64 edit = BestOf
		(
			repeat,
			[&]()
			{
				const NodeHandle added = CreateNode(scene, { .m_Parent = handles[0], .m_Name = "added" });
				UpdateTransforms(scene, jobs);
				DestroyNode(scene, added);
				UpdateTransforms(scene, jobs);
			}
		);
		std::printf
		(
			"%s %-12s %8u nodes | %uw create+propagate+destroy+propagate %9.3f ms%s\n",
			SceneBackendName(backend),
			ShapeName(shape),
			count,
			workers,
			edit,
			backend == SceneBackend::ENTITIES && scene.m_Runtime.m_EntityFallbackCount != 0 ? " dod-fallback" : ""
		);
	}

	// ------------------------------------------------------------------------------------------------ part 2
	struct ParentHandle
	{
		u32 m_Slot = NO_ROW;
		u32 m_Generation = 0;
	};

	struct VariantColumns
	{
		const u32* m_ParentRows = nullptr; // A
		const u32* m_ParentSlots = nullptr; // B (slot of the parent, NO_ROW for a root)
		const ParentHandle* m_ParentHandles = nullptr; // C
		const u32* m_SlotRows = nullptr;
		const u32* m_SlotGenerations = nullptr;
		const LocalTransformComponent* m_Locals = nullptr;
		core::Affine* m_Worlds = nullptr;
	};

	enum class Lookup : u8
	{
		ROW,
		SLOT,
		HANDLE,
	};

	template <Lookup LOOKUP>
	void ComposeRows(const VariantColumns& c, u32 begin, u32 end)
	{
		for (u32 row = begin; row < end; ++row)
		{
			u32 parent = NO_ROW;
			if constexpr (LOOKUP == Lookup::ROW)
			{
				parent = c.m_ParentRows[row];
			}
			else if constexpr (LOOKUP == Lookup::SLOT)
			{
				const u32 slot = c.m_ParentSlots[row];
				parent = slot == NO_ROW ? NO_ROW : c.m_SlotRows[slot];
			}
			else
			{
				const ParentHandle handle = c.m_ParentHandles[row];
				parent = handle.m_Slot != NO_ROW && c.m_SlotGenerations[handle.m_Slot] == handle.m_Generation
					? c.m_SlotRows[handle.m_Slot]
					: NO_ROW;
			}
			const core::Affine local = LocalMatrix(c.m_Locals[row]);
			c.m_Worlds[row] = parent == NO_ROW ? local : MultiplyAffine(c.m_Worlds[parent], local);
		}
	}

	template <Lookup LOOKUP>
	void RunLevels(const VariantColumns& columns, const std::vector<u32>& starts, jobs::JobSystem* jobs)
	{
		for (size_t level = 0; level + 1 < starts.size(); ++level)
		{
			const u32 first = starts[level];
			const u32 count = starts[level + 1] - first;
			if (jobs == nullptr || count < PARALLEL_LEVEL_MIN_ROWS)
			{
				ComposeRows<LOOKUP>(columns, first, first + count);
			}
			else
			{
				jobs::ParallelFor
				(
					jobs,
					"bench.compose",
					count,
					PROPAGATE_ROWS_PER_JOB,
					[&columns, first](u32 begin, u32 end, u32)
					{
						ComposeRows<LOOKUP>(columns, first + begin, first + end);
					}
				);
			}
		}
	}

	// (D) no level order assumed: every node multiplies its whole chain from the root (parents found through the row column).
	void WalkToRoot(const VariantColumns& c, u32 count)
	{
		std::vector<u32> chain;
		for (u32 row = 0; row < count; ++row)
		{
			chain.clear();
			for (u32 up = row; up != NO_ROW; up = c.m_ParentRows[up])
			{
				chain.push_back(up);
			}
			core::Affine world = LocalMatrix(c.m_Locals[chain.back()]);
			for (size_t i = chain.size() - 1; i-- > 0;)
			{
				world = MultiplyAffine(world, LocalMatrix(c.m_Locals[chain[i]]));
			}
			c.m_Worlds[row] = world;
		}
	}

	u64 Checksum(const std::vector<core::Affine>& worlds)
	{
		u64 hash = 1469598103934665603ull;
		for (const core::Affine& world : worlds)
		{
			const u8* bytes = reinterpret_cast<const u8*>(world.m_Values);
			for (size_t i = 0; i < sizeof(core::Affine); ++i)
			{
				hash = (hash ^ bytes[i]) * 1099511628211ull;
			}
		}
		return hash;
	}

	void RunLookupVariants(Shape shape, u32 count, u32 repeat, u32 workerCount)
	{
		SceneTables scene;
		BuildScene(scene, shape, count);
		const SceneRuntime& runtime = scene.m_Runtime;
		std::vector<u32> parentSlots(count, NO_ROW);
		std::vector<ParentHandle> parentHandles(count);
		for (u32 row = 0; row < count; ++row)
		{
			if (scene.m_Parents[row] != NO_ROW)
			{
				const u32 slot = runtime.m_Slots[scene.m_Parents[row]];
				parentSlots[row] = slot;
				parentHandles[row] = { .m_Slot = slot, .m_Generation = runtime.m_SlotGenerations[slot] };
			}
		}
		std::vector<core::Affine> worlds(count);
		const VariantColumns columns =
		{ .m_ParentRows = scene.m_Parents.data(),
										 .m_ParentSlots = parentSlots.data(),
										 .m_ParentHandles = parentHandles.data(),
										 .m_SlotRows = runtime.m_SlotRows.data(),
										 .m_SlotGenerations = runtime.m_SlotGenerations.data(),
										 .m_Locals = scene.m_Locals.data(),
										 .m_Worlds = worlds.data() };
		jobs::JobSystem jobs({ .m_WorkerThreadCount = workerCount });
		const std::vector<u32>& starts = runtime.m_LevelStarts;
		const f64 rowSerial = BestOf
		(
			repeat,
			[&]()
			{
				RunLevels<Lookup::ROW>(columns, starts, nullptr);
			}
		);
		const u64 checksum = Checksum(worlds);
		const f64 slotSerial = BestOf
		(
			repeat,
			[&]()
			{
				RunLevels<Lookup::SLOT>(columns, starts, nullptr);
			}
		);
		const bool slotSame = Checksum(worlds) == checksum;
		const f64 handleSerial = BestOf
		(
			repeat,
			[&]()
			{
				RunLevels<Lookup::HANDLE>(columns, starts, nullptr);
			}
		);
		const bool handleSame = Checksum(worlds) == checksum;
		const f64 rowParallel = BestOf
		(
			repeat,
			[&]()
			{
				RunLevels<Lookup::ROW>(columns, starts, &jobs);
			}
		);
		const f64 slotParallel = BestOf
		(
			repeat,
			[&]()
			{
				RunLevels<Lookup::SLOT>(columns, starts, &jobs);
			}
		);
		const f64 handleParallel = BestOf
		(
			repeat,
			[&]()
			{
				RunLevels<Lookup::HANDLE>(columns, starts, &jobs);
			}
		);
		char walk[32] = "n/a";
		bool walkSame = true;
		if (count <= NAIVE_WALK_MAX_NODES && (shape != Shape::CHAINS || count <= 100000))
		{
			std::snprintf
			(
				walk,
				sizeof(walk),
				"%8.3f",
				BestOf
				(
					std::min(repeat, 3u),
					[&]()
					{
						WalkToRoot(columns, count);
					}
				)
			);
			walkSame = Checksum(worlds) == checksum;
		}
		std::printf
		(
			"%-12s %8u nodes | 1 thread: row %8.3f slot %8.3f handle %8.3f walk %8s | %uw: row %8.3f slot %8.3f handle %8.3f | %s\n",
			ShapeName(shape),
			count,
			rowSerial,
			slotSerial,
			handleSerial,
			walk,
			workerCount,
			rowParallel,
			slotParallel,
			handleParallel,
			slotSame && handleSame && walkSame ? "same" : "DIFFERENT"
		);
	}

	std::vector<u32> ParseList(const char* text)
	{
		std::vector<u32> values;
		for (const char* p = text; *p;)
		{
			char* end = nullptr;
			const unsigned long value = std::strtoul(p, &end, 10);
			if (end == p || value == 0 || value > UINT32_MAX || (*end != '\0' && *end != ','))
			{
				return {};
			}
			values.push_back(static_cast<u32>(value));
			p = end;
			if (*p == ',')
			{
				++p;
				if (*p == '\0')
				{
					return {};
				}
			}
		}
		return values;
	}
} // namespace

int main(int argc, char** argv)
{
	u32 repeat = DEFAULT_REPEAT;
	std::vector<u32> sizes = { 10000, 100000, 1000000 };
	std::vector<u32> workers = { 0, 4, 8 };
	std::vector<SceneBackend> backends = { SceneBackend::DOD };
#if defined(SCENE_BENCH_HAS_ENTITIES)
	bool runsNativeEntity = false;
#endif
	for (int i = 1; i + 1 < argc; i += 2)
	{
		if (std::strcmp(argv[i], "--repeat") == 0)
		{
			repeat = static_cast<u32>(std::atoi(argv[i + 1]));
		}
		else if (std::strcmp(argv[i], "--sizes") == 0)
		{
			sizes = ParseList(argv[i + 1]);
			if (sizes.empty()) { std::printf("invalid --sizes list\n"); return 1; }
		}
		else if (std::strcmp(argv[i], "--workers") == 0)
		{
			workers = ParseList(argv[i + 1]);
			if (workers.empty()) { std::printf("invalid --workers list\n"); return 1; }
		}
		else if (std::strcmp(argv[i], "--backend") == 0)
		{
			SceneBackend backend = SceneBackend::DOD;
			if (std::strcmp(argv[i + 1], "both") == 0)
			{
				backends = { SceneBackend::DOD, SceneBackend::ENTITIES };
			}
#if defined(SCENE_BENCH_HAS_ENTITIES)
			else if (std::strcmp(argv[i + 1], "entities-native") == 0)
			{
				backends.clear();
				runsNativeEntity = true;
			}
#endif
			else if (ParseSceneBackend(argv[i + 1], backend))
			{
				backends = { backend };
			}
		}
	}
	const Shape shapes[] = { Shape::FLAT, Shape::WIDE, Shape::NARROW, Shape::CHAINS };
	std::printf
	(
		"Part 1: UpdateTransforms (best of %u, ms). full = all rows dirty, sparse = %u%% edited, idle = nothing edited\n",
		repeat,
		SPARSE_PERCENT
	);
	for (u32 size : sizes)
	{
		for (Shape shape : shapes)
		{
			for (SceneBackend backend : backends)
			{
				RunShipped(shape, size, repeat, workers, backend);
			}
#if defined(SCENE_BENCH_HAS_ENTITIES)
			if (runsNativeEntity)
			{
				RunNativeEntity(shape, size, repeat, workers);
			}
#endif
		}
	}
	std::printf("\nPart 2: how the parent matrix is found, full recompute, ms\n");
	const u32 lookupWorkers = workers.empty() ? 0 : workers.back();
	for (u32 size : sizes)
	{
		for (Shape shape : shapes)
		{
			RunLookupVariants(shape, size, repeat, lookupWorkers);
		}
	}
	if (std::find(backends.begin(), backends.end(), SceneBackend::ENTITIES) == backends.end())
	{
		return 0;
	}
	std::printf("\nPart 3: structural edit (best of %u, ms)\n", repeat);
	for (u32 size : sizes)
	{
		for (Shape shape : shapes)
		{
			for (SceneBackend backend : backends)
			{
				RunStructural(shape, size, repeat, lookupWorkers, backend);
			}
		}
	}
	return 0;
}
