// Source/Scene/Bench/SceneBench.cpp
// PrismLabScenePropagationBench: transform propagation of the scene tables at 10k / 100k / 1M nodes.
//
// Usage: PrismLabScenePropagationBench [--repeat N] [--sizes 10000,100000,1000000] [--workers 0,4,8]
//
// Running:
//   - A worker count of 0 runs the job system inline; left out, --workers is 0,4,8.
//   - Best of N runs (default 7).
//   - Not a CTest test; build in Release and run with nothing else running.
//
// Free functions over the public tables of Scene.h; the only class used is jobs::JobSystem.
//
// Part 1:
//   - Measures the shipped UpdateTransforms on four hierarchy shapes, serial and with 0 / 4 / 8 workers.
//   - All rows dirty ("full"), 1 percent of the rows edited ("sparse") and nothing edited ("idle").
//
// Part 2:
//   - Measures the cost of finding the parent's world matrix: the same level-by-level kernel with the parent found four ways.
//   - (A) parent row index, the layout UpdateTransforms uses.
//   - (B) parent slot of a handle, one extra indirection through the slot table.
//   - (C) parent handle (slot + generation), checked against the slot's generation.
//   - (D) no level order, each node walks to its root (the cost of not keeping rows sorted).
//   - All four produce the same matrices (checked by checksum).
//
// Part 3:
//   - Measures a structural edit: one node created and destroyed.
//   - Each is followed by UpdateTransforms (the flush re-sorts rows).

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "Core/Hash.h"
#include "Jobs/JobSystem.h"
#include "Scene/Scene.h"

namespace
{
	constexpr u32 DEFAULT_REPEAT = 7;
	constexpr unsigned long MAXIMUM_REPEAT = 1000000;
	constexpr u32 MINIMUM_SIZE = 1;
	constexpr u32 MINIMUM_WORKER_COUNT = 0; // 0 = inline mode
	constexpr const char* USAGE = "usage: PrismLabScenePropagationBench [--repeat N] [--sizes a,b] [--workers a,b]\n";

	// Set when a variant computes other world matrices than the shipped path: the run then exits with 1.
	bool g_HasWrongResult = false;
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
			case Shape::FLAT: return "flat";
			case Shape::WIDE: return "wide (x16)";
			case Shape::NARROW: return "narrow (x2)";
			case Shape::CHAINS: return "1000 chains";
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

	scene::LocalTransformComponent MakeLocal(Rng& rng)
	{
		scene::LocalTransformComponent local;
		local.m_Position[0] = rng.Unit() - 0.5f;
		local.m_Position[1] = rng.Unit() - 0.5f;
		local.m_Position[2] = rng.Unit() - 0.5f;
		scene::QuaternionFromAxisAngle
		(
			{
				.x = 0.0f,
				.y = 1.0f,
				.z = 0.0f,
			},
			rng.Unit() * 0.5f,
			local.m_Rotation
		);

		return local;
	}

	// The creation index of node i's parent in `shape`, NO_ROW for a root. A parent is always created before its children.
	u32 ParentIndexOf(Shape shape, u32 i)
	{
		switch (shape)
		{
			case Shape::FLAT: break;
			case Shape::WIDE: return i == 0 ? scene::NO_ROW : (i - 1) / 16;
			case Shape::NARROW: return i == 0 ? scene::NO_ROW : (i - 1) / 2;
			case Shape::CHAINS: return i < CHAIN_COUNT ? scene::NO_ROW : i - CHAIN_COUNT;
		}

		return scene::NO_ROW;
	}

	// Builds a scene in level order (so the first flush moves nothing) and returns the handles in creation order.
	std::vector<scene::NodeHandle> BuildScene(scene::SceneTables& scene, Shape shape, u32 count)
	{
		Rng rng;
		scene::ReserveNodes(scene, count);
		std::vector<scene::NodeHandle> handles;
		handles.reserve(count);

		for (u32 i = 0; i < count; ++i)
		{
			scene::NodeDesc desc;
			desc.m_Local = MakeLocal(rng);
			const u32 parent = ParentIndexOf(shape, i);
			desc.m_Parent = parent == scene::NO_ROW ? scene::NodeHandle{} : handles[parent];
			handles.push_back(scene::CreateNode(scene, desc));
		}

		scene::FlushStructure(scene);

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
	void RunShipped(Shape shape, u32 count, u32 repeat, const std::vector<u32>& workerCounts)
	{
		scene::SceneTables scene;
		const std::vector<scene::NodeHandle> handles = BuildScene(scene, shape, count);
		jobs::JobSystem inlineJobs({ .m_WorkerThreadCount = 0 });
		scene::UpdateTransforms(scene, inlineJobs); // first full pass
		const u64 checksum = scene::SceneChecksum(scene);
		std::printf
		(
			"%-12s %8u nodes %4u levels | serial full %8.3f ms |",
			ShapeName(shape),
			count,
			scene::LevelCount(scene),
			BestOf
			(
				repeat,
				[&]()
				{
					scene::MarkAllDirty(scene);
					scene::UpdateTransformsSerial(scene);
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
					scene::MarkAllDirty(scene);
					scene::UpdateTransforms(scene, jobs);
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
						scene::SetLocal(scene, handles[pick], scene.m_Locals[scene::RowOf(scene, handles[pick])]);
					}

					scene::UpdateTransforms(scene, jobs);
				}
			);

			const f64 idle = BestOf
			(
				repeat,
				[&]()
				{
					scene::UpdateTransforms(scene, jobs);
				}
			);

			std::printf(" %uw full %8.3f sparse %8.3f idle %6.4f |", workers, full, sparse, idle);
		}

		scene::MarkAllDirty(scene);
		scene::UpdateTransformsSerial(scene);
		const bool isSame = scene::SceneChecksum(scene) == checksum;
		g_HasWrongResult = g_HasWrongResult || !isSame;
		std::printf(" %s\n", isSame ? "same" : "DIFFERENT");
	}

	// ------------------------------------------------------------------------------------------------ part 3
	// One structural edit pair per sample: create a node under a root, propagate, destroy it, propagate.
	void RunStructural(Shape shape, u32 count, u32 repeat, u32 workers)
	{
		scene::SceneTables scene;
		const std::vector<scene::NodeHandle> handles = BuildScene(scene, shape, count);
		jobs::JobSystem jobs({ .m_WorkerThreadCount = workers });
		scene::UpdateTransforms(scene, jobs);
		const f64 edit = BestOf
		(
			repeat,
			[&]()
			{
				const scene::NodeHandle added = scene::CreateNode(scene, { .m_Parent = handles[0], .m_Name = "added" });

				scene::UpdateTransforms(scene, jobs);
				scene::DestroyNode(scene, added);
				scene::UpdateTransforms(scene, jobs);
			}
		);

		std::printf
		(
			"%-12s %8u nodes | %uw create+propagate+destroy+propagate %9.3f ms\n",
			ShapeName(shape),
			count,
			workers,
			edit
		);
	}

	// ------------------------------------------------------------------------------------------------ part 2
	struct ParentHandle
	{
		u32 m_Slot = scene::NO_ROW;
		u32 m_Generation = 0;
	};

	struct VariantColumns
	{
		const u32* m_ParentRows = nullptr; // A
		const u32* m_ParentSlots = nullptr; // B (slot of the parent, NO_ROW for a root)
		const ParentHandle* m_ParentHandles = nullptr; // C
		const u32* m_SlotRows = nullptr;
		const u32* m_SlotGenerations = nullptr;
		const scene::LocalTransformComponent* m_Locals = nullptr;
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
			u32 parent = scene::NO_ROW;

			if constexpr (LOOKUP == Lookup::ROW)
			{
				parent = c.m_ParentRows[row];
			}
			else if constexpr (LOOKUP == Lookup::SLOT)
			{
				const u32 slot = c.m_ParentSlots[row];
				parent = slot == scene::NO_ROW ? scene::NO_ROW : c.m_SlotRows[slot];
			}
			else
			{
				const ParentHandle handle = c.m_ParentHandles[row];
				parent = handle.m_Slot != scene::NO_ROW &&
					c.m_SlotGenerations[handle.m_Slot] == handle.m_Generation
					? c.m_SlotRows[handle.m_Slot]
					: scene::NO_ROW;
			}

			const core::Affine local = scene::LocalMatrix(c.m_Locals[row]);
			c.m_Worlds[row] = parent == scene::NO_ROW ? local : scene::MultiplyAffine(c.m_Worlds[parent], local);
		}
	}

	template <Lookup LOOKUP>
	void RunLevels(const VariantColumns& columns, const std::vector<u32>& starts, jobs::JobSystem* jobs)
	{
		for (size_t level = 0; level + 1 < starts.size(); ++level)
		{
			const u32 first = starts[level];
			const u32 count = starts[level + 1] - first;

			if (jobs == nullptr || count < scene::PARALLEL_LEVEL_MIN_ROWS)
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
					scene::PROPAGATE_ROWS_PER_JOB,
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

			for (u32 up = row; up != scene::NO_ROW; up = c.m_ParentRows[up])
			{
				chain.push_back(up);
			}

			core::Affine world = scene::LocalMatrix(c.m_Locals[chain.back()]);

			for (size_t i = chain.size() - 1; i-- > 0;)
			{
				world = scene::MultiplyAffine(world, scene::LocalMatrix(c.m_Locals[chain[i]]));
			}

			c.m_Worlds[row] = world;
		}
	}

	u64 Checksum(const std::vector<core::Affine>& worlds)
	{
		u64 hash = core::FNV1A_64_OFFSET_BASIS;

		for (const core::Affine& world : worlds)
		{
			hash = core::Fnv1a64Bytes(world.m_Values, sizeof(core::Affine), hash);
		}

		return hash;
	}

	void RunLookupVariants(Shape shape, u32 count, u32 repeat, u32 workerCount)
	{
		scene::SceneTables scene;
		BuildScene(scene, shape, count);
		const scene::SceneRuntime& runtime = scene.m_Runtime;
		std::vector<u32> parentSlots(count, scene::NO_ROW);
		std::vector<ParentHandle> parentHandles(count);

		for (u32 row = 0; row < count; ++row)
		{
			if (scene.m_Parents[row] != scene::NO_ROW)
			{
				const u32 slot = runtime.m_Slots[scene.m_Parents[row]];
				parentSlots[row] = slot;
				parentHandles[row] = { .m_Slot = slot, .m_Generation = runtime.m_SlotGenerations[slot] };
			}
		}

		std::vector<core::Affine> worlds(count);
		const VariantColumns columns =
		{
			.m_ParentRows = scene.m_Parents.data(),
			.m_ParentSlots = parentSlots.data(),
			.m_ParentHandles = parentHandles.data(),
			.m_SlotRows = runtime.m_SlotRows.data(),
			.m_SlotGenerations = runtime.m_SlotGenerations.data(),
			.m_Locals = scene.m_Locals.data(),
			.m_Worlds = worlds.data(),
		};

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

		const bool isSame = slotSame && handleSame && walkSame;
		g_HasWrongResult = g_HasWrongResult || !isSame;
		std::printf
		(
			"%-12s %8u nodes | 1 thread: row %8.3f slot %8.3f handle %8.3f walk %8s | "
			"%uw: row %8.3f slot %8.3f handle %8.3f | %s\n",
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
			isSame ? "same" : "DIFFERENT"
		);
	}

	// A list like "0,4,8" of at least `minimum` each: a size is at least 1, a worker count may be 0 (inline mode).
	std::vector<u32> ParseList(const char* text, u32 minimum)
	{
		std::vector<u32> values;

		for (const char* p = text; *p;)
		{
			char* end = nullptr;
			const unsigned long value = std::strtoul(p, &end, 10);

			if (end == p || value < minimum || value > UINT32_MAX || (*end != '\0' && *end != ','))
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

	for (int i = 1; i < argc; i += 2)
	{
		const bool wantsHelp = std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0;

		if (wantsHelp)
		{
			std::printf("%s", USAGE);

			return 0;
		}

		if (i + 1 >= argc)
		{
			std::printf("option %s needs a value\n%s", argv[i], USAGE);

			return 1;
		}

		if (std::strcmp(argv[i], "--repeat") == 0)
		{
			char* end = nullptr;
			const unsigned long value = std::strtoul(argv[i + 1], &end, 10);

			if (end == argv[i + 1] || *end != '\0' || value == 0 || value > MAXIMUM_REPEAT)
			{
				std::printf("invalid --repeat (1 to %lu)\n", MAXIMUM_REPEAT);

				return 1;
			}

			repeat = static_cast<u32>(value);
		}
		else if (std::strcmp(argv[i], "--sizes") == 0)
		{
			sizes = ParseList(argv[i + 1], MINIMUM_SIZE);

			if (sizes.empty())
			{
				std::printf("invalid --sizes list\n");

				return 1;
			}
		}
		else if (std::strcmp(argv[i], "--workers") == 0)
		{
			workers = ParseList(argv[i + 1], MINIMUM_WORKER_COUNT);

			if (workers.empty())
			{
				std::printf("invalid --workers list\n");

				return 1;
			}
		}
		else
		{
			std::printf("unknown option %s\n%s", argv[i], USAGE);

			return 1;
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
			RunShipped(shape, size, repeat, workers);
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

	std::printf("\nPart 3: structural edit (best of %u, ms)\n", repeat);

	for (u32 size : sizes)
	{
		for (Shape shape : shapes)
		{
			RunStructural(shape, size, repeat, lookupWorkers);
		}
	}

	return g_HasWrongResult ? 1 : 0;
}
