// Source/Scene/Bench/SceneBench.cpp
// prismlab_scene_propagation_bench: transform propagation of the scene tables at 10k / 100k / 1M nodes.
//
// Usage: prismlab_scene_propagation_bench [--repeat N] [--sizes 10000,100000,1000000] [--workers 0,4,8]
// A worker count of 0 runs the job system inline; left out, --workers is 0,4,8.
// Best of N runs (default 7). Not a CTest test; build in Release and run with nothing else running.
// Free functions over the public tables of Scene.h and ModelScene.h; the only class used is jobs::JobSystem.
//
// Part 1 measures the shipped UpdateTransforms on four hierarchy shapes: all rows dirty ("full"), 1 percent of the rows edited
// ("sparse") and nothing edited ("idle"), serial and with 0 / 4 / 8 workers.
// Part 2 measures the cost of finding the parent's world matrix: the same level-by-level kernel with the parent
// found four ways: (A) parent row index, the shipped layout; (B) parent slot of a handle, one extra indirection through the
// slot
// table; (C) parent handle (slot + generation), checked against the slot's generation; (D) no level order, each node walks to
// its
// root (the cost of not keeping rows sorted). All four produce the same matrices (checked by checksum).
// Part 3 measures a structural edit: one node created and destroyed, each followed by UpdateTransforms (the flush
// re-sorts rows).
// Part 4 measures ExtractToInstances (the scene -> renderer instance rows) on a flat scene whose every node carries a
// model instance, in microseconds per call, for three cases: "idle" (nothing changed), "sparse" (SPARSE_PERCENT of the
// rows edited) and "full" (every row changed). Each line also shows how many instance rows were moved against how many
// rows were edited (a mismatch makes the run exit with 1) and the cost as a multiple of a plain loop over the scene
// rows. Sizes above EXTRACT_MAX_NODES are skipped for this part (--sizes is shared with Parts 1 to 3).

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

#include "Jobs/JobSystem.h"
#include "Render/Mesh.h"
#include "Render/ModelAsset.h"
#include "Render/RenderTables.h"
#include "Scene/ModelScene.h"
#include "Scene/Scene.h"

namespace
{
	constexpr u32 DEFAULT_REPEAT = 7;
	constexpr unsigned long MAXIMUM_REPEAT = 1000000;
	constexpr u32 MINIMUM_SIZE = 1;
	constexpr u32 MINIMUM_WORKER_COUNT = 0; // 0 = inline mode
	constexpr const char* USAGE = "usage: prismlab_scene_propagation_bench [--repeat N] [--sizes a,b] [--workers a,b]\n";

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

	// ------------------------------------------------------------------------------------------------ part 4
	// Part 4 skips scenes above this size: every scene row also gets a row in the render tables.
	constexpr u32 EXTRACT_MAX_NODES = 100000;
	constexpr f64 MICROSECONDS_PER_MILLISECOND = 1000.0;
	// Floor of the plain loop's time, so the ratio never divides by zero when the timer reads no difference.
	constexpr f64 MINIMUM_LOOP_MICROSECONDS = 0.001;

	// The plain loop's result goes here, so the compiler cannot drop the loop.
	volatile u64 g_PlainLoopSum = 0;

	// What the extraction at least has to do per row: read the columns it reads (changed flag, model link).
	u64 PlainRowLoop(const scene::SceneTables& scene)
	{
		u64 sum = 0;
		const u32 rowCount = static_cast<u32>(scene.m_Parents.size());

		for (u32 row = 0; row < rowCount; ++row)
		{
			sum += scene.m_Runtime.m_WorldChanged[row];
			sum += scene.m_ModelInstances[row] != scene::NO_LINK ? 1u : 0u;
		}

		return sum;
	}

	// Best time of `measured` in ms. `setup` runs before every sample and `check` after it; neither is timed.
	template <typename Setup, typename Measured, typename Check>
	f64 BestOfAfterSetup(u32 repeat, Setup setup, Measured measured, Check check)
	{
		f64 best = std::numeric_limits<f64>::max();

		for (u32 i = 0; i < repeat; ++i)
		{
			setup();
			const f64 start = NowMs();
			measured();
			best = std::min(best, NowMs() - start);
			check();
		}

		return best;
	}

	// A flat scene of `count` roots, each linked to its own instance of one cube, extracted into an InstanceTable.
	void RunExtraction(u32 count, u32 repeat)
	{
		render::ModelAsset model;
		model.m_Name = "extract_bench";
		model.m_Primitives.resize(1);
		model.m_Primitives[0].m_Mesh = render::MakeMesh(render::MeshShape::CUBE);
		model.m_Instances.resize(count); // every instance: primitive 0, default material
		render::MeshTable meshes = render::CreateMeshTable();
		const render::MeshHandle cubeMesh = render::AddMesh(meshes, model.m_Primitives[0].m_Mesh);
		const std::vector<render::MeshHandle> primitiveMeshes = { cubeMesh };
		const scene::ModelBinding binding =
		{
			.m_Model = &model,
			.m_PrimitiveMeshes = primitiveMeshes,
		};

		scene::SceneTables scene;
		scene::ReserveNodes(scene, count);
		std::vector<scene::NodeHandle> handles;
		handles.reserve(count);
		Rng rng;

		for (u32 i = 0; i < count; ++i)
		{
			scene::NodeDesc desc;
			desc.m_Local = MakeLocal(rng);
			desc.m_ModelInstance = i;
			handles.push_back(scene::CreateNode(scene, desc));
		}

		scene::FlushStructure(scene);
		jobs::JobSystem inlineJobs({ .m_WorkerThreadCount = 0 });
		scene::UpdateTransforms(scene, inlineJobs);
		render::InstanceTable instances;

		// The first extraction adds one instance row per node; the cases below start from there.
		const scene::ExtractStats first = scene::ExtractToInstances(scene, binding, instances, meshes);
		bool isCorrect = first.m_Added == count && first.m_Updated == 0 && first.m_Removed == 0 &&
			render::LiveInstanceCount(instances) == count;

		// The rows the "sparse" case edits (the picks can repeat a node): this many distinct rows must be moved.
		const std::vector<u32> picks = SparsePicks(count);
		std::vector<u32> distinctPicks = picks;
		std::sort(distinctPicks.begin(), distinctPicks.end());
		distinctPicks.erase(std::unique(distinctPicks.begin(), distinctPicks.end()), distinctPicks.end());

		auto timePlainLoop = [&]()
		{
			g_PlainLoopSum = PlainRowLoop(scene);
		};

		const f64 plainLoop = MICROSECONDS_PER_MILLISECOND * BestOf(repeat, timePlainLoop);

		// Runs one case: `setup` edits the scene and propagates (not timed), then ExtractToInstances is timed alone.
		auto measureCase = [&](const char* name, u32 expectedMoved, auto setup)
		{
			scene::ExtractStats stats;
			bool isCaseCorrect = true;
			const f64 microseconds = MICROSECONDS_PER_MILLISECOND *
				BestOfAfterSetup
				(
										 repeat,
										 setup,
										 [&]()
										 {
											 stats = scene::ExtractToInstances(scene, binding, instances, meshes);
										 },
										 [&]()
										 {
											 isCaseCorrect = isCaseCorrect && stats.m_Updated == expectedMoved &&
												 stats.m_Added == 0 &&
											 	stats.m_Removed == 0;
										 }
				);

			isCorrect = isCorrect && isCaseCorrect;
			std::printf
			(
				"%-12s %8u nodes | %-6s extract %10.2f us | moved %7u of %7u | "
				"%8.1fx plain row loop (%7.2f us) | %s\n",
				ShapeName(Shape::FLAT),
				count,
				name,
				microseconds,
				stats.m_Updated,
				expectedMoved,
				microseconds / std::max(plainLoop, MINIMUM_LOOP_MICROSECONDS),
				plainLoop,
				isCaseCorrect ? "same" : "WRONG"
			);
		};

		measureCase
		(
			"idle",
			0,
			[&]()
			{
				scene::UpdateTransforms(scene, inlineJobs);
			}
		);

		measureCase
		(
			"sparse",
			static_cast<u32>(distinctPicks.size()),
			[&]()
			{
				for (u32 pick : picks)
				{
					scene::SetLocal(scene, handles[pick], scene.m_Locals[scene::RowOf(scene, handles[pick])]);
				}

				scene::UpdateTransforms(scene, inlineJobs);
			}
		);

		measureCase
		(
			"full",
			count,
			[&]()
			{
				scene::MarkAllDirty(scene);
				scene::UpdateTransforms(scene, inlineJobs);
			}
		);

		g_HasWrongResult = g_HasWrongResult || !isCorrect;
		render::DestroyMeshTable(meshes);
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

	std::printf
	(
		"\nPart 4: ExtractToInstances, flat scene, every node carries a model instance "
		"(best of %u, us per call, sizes up to %u). "
		"idle = no row changed, sparse = %u%% edited, full = every row changed\n",
		repeat,
		EXTRACT_MAX_NODES,
		SPARSE_PERCENT
	);

	for (u32 size : sizes)
	{
		if (size <= EXTRACT_MAX_NODES)
		{
			RunExtraction(size, repeat);
		}
		else
		{
			std::printf("%-12s %8u nodes | skipped (above %u)\n", ShapeName(Shape::FLAT), size, EXTRACT_MAX_NODES);
		}
	}

	return g_HasWrongResult ? 1 : 0;
}
