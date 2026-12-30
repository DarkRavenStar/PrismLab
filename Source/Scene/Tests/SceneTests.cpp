// Source/Scene/Tests/SceneTests.cpp
// Host-free tests of the scene tables: hierarchy invariants under random edits, handles, propagation against a serial reference
// (inline, 4 workers, serial path), incremental updates, JSON round trip through reflection, undo / redo, glTF fill
// and the world matrices for the model viewer.

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "doctest/doctest.h"

#include "Core/Log.h"
#include "Jobs/JobSystem.h"
#include "Platform/Tests/TestFolders.h"
#include "Reflect/JSON.h"
#include "Reflect/Registry.h"
#include "Render/GLTFImport.h"
#include "Render/ModelAsset.h"
#include "Scene/ModelScene.h"
#include "Scene/Scene.h"
#include "Scene/SceneHistory.h"
#include "Scene/SceneJSON.h"
#include "Test/TestSkip.h"
#include "Undo/UndoFile.h"

namespace
{
	constexpr u32 RANDOM_SEED = 12345;
	constexpr f32 MATRIX_TOLERANCE = 1e-4f;
	constexpr u32 WORKER_THREADS = 4;

	// Small deterministic generator (xorshift32), so the tests do not depend on the standard library's distributions.
	struct Random
	{
		u32 m_State = RANDOM_SEED;

		u32 Next()
		{
			m_State ^= m_State << 13;
			m_State ^= m_State >> 17;
			m_State ^= m_State << 5;

			return m_State;
		}

		u32 Below(u32 limit)
		{
			return Next() % limit;
		}

		f32 Unit()
		{
			return static_cast<f32>(Next() & 0xffffu) / 65535.0f;
		}
	};

	scene::LocalTransformComponent RandomLocal(Random& random)
	{
		scene::LocalTransformComponent local;
		local.m_Position[0] = random.Unit() * 4.0f - 2.0f;
		local.m_Position[1] = random.Unit() * 4.0f - 2.0f;
		local.m_Position[2] = random.Unit() * 4.0f - 2.0f;
		const core::Vec3 axis = core::Normalize
		(
			{
				.x = random.Unit() + 0.1f,
				.y = random.Unit(),
				.z = random.Unit(),
			}
		);

		scene::QuaternionFromAxisAngle(axis, random.Unit() * 6.0f, local.m_Rotation);
		local.m_Scale[0] = 0.5f + random.Unit();
		local.m_Scale[1] = 0.5f + random.Unit();
		local.m_Scale[2] = 0.5f + random.Unit();

		return local;
	}

	// A random forest: each node picks a random earlier node as parent (or none), so creation order is not level order.
	std::vector<scene::NodeHandle> BuildRandomScene(scene::SceneTables& scene, Random& random, u32 count)
	{
		std::vector<scene::NodeHandle> nodes;

		for (u32 i = 0; i < count; ++i)
		{
			scene::NodeDesc desc;
			desc.m_Name = "node " + std::to_string(i);
			desc.m_Local = RandomLocal(random);

			if (!nodes.empty() && random.Below(10) != 0)
			{
				desc.m_Parent = nodes[random.Below(static_cast<u32>(nodes.size()))];
			}

			nodes.push_back(scene::CreateNode(scene, desc));
		}

		return nodes;
	}

	// The reference: walk each node up to its root, then multiply down. Shares no code with the propagation loop except the two
	// matrix functions (whose bits it must reproduce).
	core::Affine ReferenceWorld(scene::SceneTables& scene, u32 row)
	{
		std::vector<u32> chain;

		for (u32 up = row; up != scene::NO_ROW; up = scene.m_Parents[up])
		{
			chain.push_back(up);
		}

		core::Affine world = scene::LocalMatrix(scene.m_Locals[chain.back()]);

		for (size_t i = chain.size() - 1; i-- > 0;)
		{
			world = scene::MultiplyAffine(world, scene::LocalMatrix(scene.m_Locals[chain[i]]));
		}

		return world;
	}

	bool SameBits(const core::Affine& a, const core::Affine& b)
	{
		return std::memcmp(a.m_Values, b.m_Values, sizeof(core::Affine)) == 0;
	}

	bool AllWorldsMatchReference(scene::SceneTables& scene)
	{
		for (u32 row = 0; row < scene.m_Parents.size(); ++row)
		{
			if (!SameBits(scene.m_Runtime.m_Worlds[row], ReferenceWorld(scene, row)))
			{
				return false;
			}
		}

		return true;
	}

	bool NearlyEqual(const core::Affine& a, const core::Affine& b)
	{
		for (u32 i = 0; i < 12; ++i)
		{
			if (!std::isfinite(a.m_Values[i]) ||
				!std::isfinite(b.m_Values[i]) ||
				std::fabs(a.m_Values[i] - b.m_Values[i]) > MATRIX_TOLERANCE)
			{
				return false;
			}
		}

		return true;
	}

	// Two triangles' worth of glTF: node 0 at x = 2 with a mesh and a child at y = 3 (scale 2) with the same mesh;
	// node 2 carries a rotation quaternion and no mesh.
	const char* const HIERARCHY_GLTF = R"({
  "asset": { "version": "2.0" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0, 2 ] } ],
  "nodes": [
    { "name": "parent", "mesh": 0, "translation": [ 2, 0, 0 ], "children": [ 1 ] },
    { "name": "child", "mesh": 0, "translation": [ 0, 3, 0 ], "scale": [ 2, 2, 2 ] },
    { "name": "spinner", "rotation": [ 0, 0.7071068, 0, 0.7071068 ] }
  ],
  "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1 } ] } ],
  "buffers": [ { "byteLength": 44,
    "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAAIAAAA=" } ],
  "bufferViews": [
    { "buffer": 0, "byteOffset": 0, "byteLength": 36, "target": 34962 },
    { "buffer": 0, "byteOffset": 36, "byteLength": 6, "target": 34963 }
  ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
    { "bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR" }
  ]
})";

	bool ImportHierarchy(render::ModelAsset& model)
	{
		render::GLTFReport report;

		return render::ImportGLTFMemory
		(
			reinterpret_cast<const u8*>(HIERARCHY_GLTF),
			std::char_traits<char>::length(HIERARCHY_GLTF),
			"",
			model,
			report
		);
	}
} // namespace

// ------------------------------------------------------------------------------------------------ structure
TEST_CASE("RandomScenesKeepTheHierarchyInvariants")
{
	Random random;
	scene::SceneTables scene;
	std::vector<scene::NodeHandle> nodes = BuildRandomScene(scene, random, 500);
	scene::FlushStructure(scene);
	scene::SceneCheck check = scene::CheckInvariants(scene);
	CHECK_MESSAGE(check.m_IsValid, check.m_Message.c_str());
	CHECK(scene::NodeCount(scene) == 500);

	u32 okCount = 0;

	for (u32 step = 0; step < 300; ++step)
	{
		const scene::NodeHandle child = nodes[random.Below(static_cast<u32>(nodes.size()))];
		const scene::NodeHandle parent =
			random.Below(8) == 0 ? scene::NodeHandle{} : nodes[random.Below(static_cast<u32>(nodes.size()))];
		okCount += scene::SetParent(scene, child, parent) == scene::SceneResult::OK ? 1 : 0;

		if (step % 25 == 0)
		{
			scene::DestroyNode(scene, nodes[random.Below(static_cast<u32>(nodes.size()))]);
		}

		scene::FlushStructure(scene);
		check = scene::CheckInvariants(scene);
		REQUIRE(check.m_IsValid);
	}

	CHECK(okCount > 100);

	// Handles of surviving nodes still find their rows; dead ones are stale.
	u32 aliveCount = 0;

	for (scene::NodeHandle node : nodes)
	{
		if (scene::IsAlive(scene, node))
		{
			++aliveCount;
			CHECK(scene::HandleAt(scene, scene::RowOf(scene, node)) == node);
		}
		else
		{
			CHECK(scene::RowOf(scene, node) == scene::NO_ROW);
		}
	}

	CHECK(aliveCount == scene::NodeCount(scene));
}

TEST_CASE("SetParentRefusesSelfCycleStaleAndTooDeep")
{
	scene::SceneTables scene;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "b" });
	const scene::NodeHandle c = scene::CreateNode(scene, { .m_Parent = b, .m_Name = "c" });
	CHECK(scene::SetParent(scene, a, a) == scene::SceneResult::SELF_PARENT);
	CHECK(scene::SetParent(scene, a, c) == scene::SceneResult::CYCLE);
	CHECK(scene::SetParent(scene, a, b) == scene::SceneResult::CYCLE);
	CHECK(scene::SetParent(scene, c, a) == scene::SceneResult::OK);
	CHECK(scene::ParentOf(scene, c) == a);
	scene::DestroyNode(scene, b);
	CHECK(scene::SetParent(scene, b, a) == scene::SceneResult::STALE_HANDLE);
	CHECK(scene::SetParent(scene, c, b) == scene::SceneResult::STALE_HANDLE);
	CHECK(!scene::CreateNode(scene, { .m_Parent = b }).m_Generation); // stale parent -> null handle

	// A chain as deep as allowed; one more level is refused, by Create and by SetParent.
	scene::SceneTables chain;
	scene::NodeHandle tip = scene::CreateNode(chain, { .m_Name = "0" });

	for (u32 depth = 1; depth < scene::MAX_HIERARCHY_DEPTH; ++depth)
	{
		tip = scene::CreateNode(chain, { .m_Parent = tip });
		REQUIRE(tip.m_Generation != 0);
	}

	CHECK(scene::CreateNode(chain, { .m_Parent = tip }).m_Generation == 0);
	const scene::NodeHandle loose = scene::CreateNode(chain, { .m_Name = "loose" });
	CHECK(scene::SetParent(chain, loose, tip) == scene::SceneResult::TOO_DEEP);
}

TEST_CASE("HandlesGoStaleOnDestroyAndSlotsAreReused")
{
	scene::SceneTables scene;
	const scene::NodeHandle first = scene::CreateNode(scene, { .m_Name = "first" });
	const scene::NodeHandle child = scene::CreateNode(scene, { .m_Parent = first, .m_Name = "child" });
	scene::DestroyNode(scene, first);
	CHECK(!scene::IsAlive(scene, first));
	CHECK(!scene::IsAlive(scene, child)); // the subtree goes with it
	CHECK(scene::NodeCount(scene) == 0);
	const scene::NodeHandle again = scene::CreateNode(scene, { .m_Name = "again" });
	CHECK(scene::IsAlive(scene, again));
	CHECK(!scene::IsAlive(scene, first)); // the slot was reused with a newer generation
	CHECK((again.m_Index == first.m_Index || again.m_Index == child.m_Index));
	CHECK(again.m_Generation > 1);
}

TEST_CASE("DestroyNodesMatchesOneByOneAndFlushesOnce")
{
	Random random;
	scene::SceneTables batch;
	const std::vector<scene::NodeHandle> nodes = BuildRandomScene(batch, random, 300);
	scene::FlushStructure(batch);

	scene::SceneTables oneByOne = batch; // the same rows and handles

	// Unordered picks, so descendants come before ancestors too; then a repeated and a null handle.
	std::vector<scene::NodeHandle> doomed;

	for (u32 pick = 0; pick < 40; ++pick)
	{
		doomed.push_back(nodes[random.Below(static_cast<u32>(nodes.size()))]);
	}

	doomed.push_back(doomed.front());
	doomed.push_back({});

	const u64 structureVersion = batch.m_Runtime.m_StructureVersion;
	scene::DestroyNodes(batch, doomed);
	scene::FlushStructure(batch);

	for (scene::NodeHandle node : doomed)
	{
		scene::DestroyNode(oneByOne, node);
	}

	scene::FlushStructure(oneByOne);

	CHECK(batch.m_Runtime.m_StructureVersion == structureVersion + 1);
	CHECK(batch.m_Parents.size() < nodes.size());
	CHECK(batch.m_Parents == oneByOne.m_Parents);
	CHECK(batch.m_Names == oneByOne.m_Names);
	CHECK(batch.m_Runtime.m_Slots == oneByOne.m_Runtime.m_Slots);
	CHECK(batch.m_Runtime.m_SlotGenerations == oneByOne.m_Runtime.m_SlotGenerations);
	CHECK(batch.m_Runtime.m_FreeSlots == oneByOne.m_Runtime.m_FreeSlots);
	const scene::SceneCheck check = scene::CheckInvariants(batch);
	CHECK_MESSAGE(check.m_IsValid, check.m_Message.c_str());

	// Nothing left to take: no edit is counted.
	const u64 version = batch.m_Runtime.m_Version;
	scene::DestroyNodes(batch, doomed);
	CHECK(batch.m_Runtime.m_Version == version);
}

TEST_CASE("RepeatedFlushesKeepEveryColumnWithItsNodeAndReuseTheScratch")
{
	Random random;
	scene::SceneTables scene;
	std::vector<scene::NodeHandle> nodes = BuildRandomScene(scene, random, 200);
	std::vector<std::string> expectedNames;

	for (u32 i = 0; i < nodes.size(); ++i)
	{
		expectedNames.push_back("node " + std::to_string(i));
	}

	scene::FlushStructure(scene);

	// Each round destroys one node, moves one and adds one, so the flush permutes every column again into the same scratch.
	for (u32 round = 0; round < 20; ++round)
	{
		const u32 nodeCount = static_cast<u32>(nodes.size());
		scene::DestroyNode(scene, nodes[random.Below(nodeCount)]);
		scene::SetParent(scene, nodes[random.Below(nodeCount)], nodes[random.Below(nodeCount)]);
		expectedNames.push_back("extra " + std::to_string(round));
		nodes.push_back(scene::CreateNode(scene, { .m_Name = expectedNames.back() }));
		scene::FlushStructure(scene);

		const scene::SceneCheck check = scene::CheckInvariants(scene);
		REQUIRE_MESSAGE(check.m_IsValid, check.m_Message.c_str());

		for (u32 i = 0; i < nodes.size(); ++i)
		{
			if (scene::IsAlive(scene, nodes[i]))
			{
				CHECK(scene.m_Names[scene::RowOf(scene, nodes[i])] == expectedNames[i]);
			}
		}
	}

	CHECK(scene.m_Runtime.m_ScratchNames.capacity() > 0);
	CHECK(scene.m_Runtime.m_ScratchBytes.capacity() > 0);
	// The flush's own row map and level table live in the runtime too: a second flush must reuse their storage.
	CHECK(scene.m_Runtime.m_ScratchNewRows.capacity() > 0);
	const u32* const levelStartsStorage = scene.m_Runtime.m_LevelStarts.data();
	const std::size_t scratchNewRowsCapacity = scene.m_Runtime.m_ScratchNewRows.capacity();
	// a real structure change: a new child under the last node, so the flush has to rebuild the level table
	const scene::NodeHandle extraChild = scene::CreateNode(scene, { .m_Name = "reused scratch child" });
	scene::SetParent(scene, extraChild, nodes.back());
	scene::FlushStructure(scene);
	CHECK(scene::IsAlive(scene, extraChild));
	CHECK(scene.m_Runtime.m_LevelStarts.data() == levelStartsStorage);
	CHECK(scene.m_Runtime.m_ScratchNewRows.capacity() == scratchNewRowsCapacity);
}

TEST_CASE("EveryRowOfEveryColumnIsWrittenWhenTheFlushShrinksThenGrowsTheScratch")
{
	// What a node must read back after any number of flushes: the scratch a flush writes into holds the column of the flush
	// before (another size, other rows), so a row a flush forgot to write would show as another node's value.
	struct ExpectedNode
	{
		std::string m_Name;
		f32 m_PositionX = 0.0f;
		u8 m_IsVisible = 0;
		scene::NodeHandle m_Parent = {};
	};

	scene::SceneTables scene;
	std::vector<scene::NodeHandle> nodes;
	std::vector<ExpectedNode> expected;

	const auto addNodes = [&](u32 count, const char* prefix)
	{
		for (u32 i = 0; i < count; ++i)
		{
			const u32 id = static_cast<u32>(nodes.size());
			const bool hasParent = i % 4 != 0 && !nodes.empty();
			scene::NodeDesc desc;
			desc.m_Name = std::string(prefix) + std::to_string(id);
			desc.m_Local.m_Position[0] = static_cast<f32>(id) + 1.0f;
			desc.m_IsVisible = id % 2 == 0;
			desc.m_Parent = hasParent ? nodes.back() : scene::NodeHandle{};
			nodes.push_back(scene::CreateNode(scene, desc));
			REQUIRE(nodes.back().m_Generation != 0);
			expected.push_back
			(
				{ desc.m_Name, desc.m_Local.m_Position[0], static_cast<u8>(desc.m_IsVisible ? 1 : 0), desc.m_Parent }
			);
		}
	};

	// Counts the live nodes it checked, so a round that checked nothing cannot pass.
	const auto checkEveryNode = [&]() -> u32
	{
		scene::FlushStructure(scene);
		const scene::SceneCheck check = scene::CheckInvariants(scene);
		CHECK_MESSAGE(check.m_IsValid, check.m_Message.c_str());
		u32 checkedCount = 0;

		for (u32 i = 0; i < nodes.size(); ++i)
		{
			if (!scene::IsAlive(scene, nodes[i]))
			{
				continue;
			}

			const u32 row = scene::RowOf(scene, nodes[i]);
			CHECK(scene.m_Names[row] == expected[i].m_Name);
			CHECK(scene.m_Locals[row].m_Position[0] == expected[i].m_PositionX);
			CHECK(static_cast<u32>(scene.m_IsVisible[row]) == static_cast<u32>(expected[i].m_IsVisible));
			CHECK(scene::ParentOf(scene, nodes[i]) == expected[i].m_Parent);
			++checkedCount;
		}

		return checkedCount;
	};

	constexpr u32 FIRST_COUNT = 300;
	constexpr u32 SECOND_COUNT = 400;
	addNodes(FIRST_COUNT, "first ");
	CHECK(checkEveryNode() == FIRST_COUNT);

	// Shrink: every third node goes (with the nodes that hang below it), so the new column is smaller than the scratch.
	std::vector<scene::NodeHandle> doomed;

	for (u32 i = 0; i < nodes.size(); i += 3)
	{
		doomed.push_back(nodes[i]);
	}

	scene::DestroyNodes(scene, doomed);
	const u32 shrunkCount = checkEveryNode();
	CHECK(shrunkCount > 0);
	CHECK(shrunkCount < FIRST_COUNT);

	// Grow: more new nodes than the scratch has rows.
	addNodes(SECOND_COUNT, "second ");
	const u32 grownCount = checkEveryNode();
	CHECK(grownCount == shrunkCount + SECOND_COUNT);

	// Shrink again, from the scratch the growing flush left behind.
	doomed.clear();

	for (u32 i = 1; i < nodes.size(); i += 2)
	{
		doomed.push_back(nodes[i]);
	}

	scene::DestroyNodes(scene, doomed);
	const u32 secondShrunkCount = checkEveryNode();
	CHECK(secondShrunkCount > 0);
	CHECK(secondShrunkCount < grownCount);
}

TEST_CASE("SetParentHeightIgnoresMarksOfAnEarlierCall")
{
	// A chain whose tip leaves room for one more level below it, but not for two.
	constexpr u32 CHAIN_LENGTH = scene::MAX_HIERARCHY_DEPTH - 2;
	scene::SceneTables scene;
	scene::NodeHandle tip = scene::CreateNode(scene, { .m_Name = "0" });

	for (u32 depth = 1; depth < CHAIN_LENGTH; ++depth)
	{
		tip = scene::CreateNode(scene, { .m_Parent = tip });
		REQUIRE(tip.m_Generation != 0);
	}

	const scene::NodeHandle bush = scene::CreateNode(scene, { .m_Name = "bush" });
	const scene::NodeHandle bushChild = scene::CreateNode(scene, { .m_Parent = bush, .m_Name = "bush child" });
	scene::CreateNode(scene, { .m_Parent = bushChild, .m_Name = "bush grandchild" });
	const scene::NodeHandle lone = scene::CreateNode(scene, { .m_Name = "lone" });

	// The refused move marks the whole bush subtree in the scratch; the next call must start from clean marks.
	CHECK(scene::SetParent(scene, bush, tip) == scene::SceneResult::TOO_DEEP);
	CHECK(scene::SetParent(scene, lone, tip) == scene::SceneResult::OK);
	CHECK(scene::SetParent(scene, bushChild, tip) == scene::SceneResult::OK);
	CHECK(scene::ParentOf(scene, lone) == tip);
	CHECK(scene::ParentOf(scene, bushChild) == tip);
	const scene::SceneCheck check = scene::CheckInvariants(scene);
	CHECK_MESSAGE(check.m_IsValid, check.m_Message.c_str());
}

// ------------------------------------------------------------------------------------------------ propagation
TEST_CASE("PropagationMatchesTheSerialReferenceInlineAndWithWorkers")
{
	Random random;
	scene::SceneTables scene;
	// Wide enough that levels pass PARALLEL_LEVEL_MIN_ROWS: 30000 nodes, most with a parent among the first 3000.
	std::vector<scene::NodeHandle> nodes;

	for (u32 i = 0; i < 30000; ++i)
	{
		scene::NodeDesc desc;
		desc.m_Local = RandomLocal(random);

		if (i >= 40)
		{
			desc.m_Parent = nodes[random.Below(i < 3000 ? i : 3000)];
		}

		nodes.push_back(scene::CreateNode(scene, desc));
	}

	jobs::JobSystem inlineJobs({ .m_WorkerThreadCount = 0 });
	scene::UpdateTransforms(scene, inlineJobs);
	CHECK(AllWorldsMatchReference(scene));
	const u64 inlineChecksum = scene::SceneChecksum(scene);
	CHECK(scene::LevelCount(scene) > 2);

	jobs::JobSystem workers({ .m_WorkerThreadCount = WORKER_THREADS });
	scene::MarkAllDirty(scene);
	scene::UpdateTransforms(scene, workers);
	CHECK(AllWorldsMatchReference(scene));
	CHECK(scene::SceneChecksum(scene) == inlineChecksum);

	scene::MarkAllDirty(scene);
	scene::UpdateTransformsSerial(scene);
	CHECK(scene::SceneChecksum(scene) == inlineChecksum);
}

TEST_CASE("OnlyTheSubtreeOfAnEditedNodeIsRecomputed")
{
	Random random;
	scene::SceneTables scene;
	const std::vector<scene::NodeHandle> nodes = BuildRandomScene(scene, random, 2000);
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	scene::UpdateTransforms(scene, jobs);

	scene::UpdateTransforms(scene, jobs); // nothing dirty: all changed flags clear
	REQUIRE(scene.m_Runtime.m_WorldChanged.size() == scene.m_Parents.size()); // an empty column would pass the loop below

	for (u8 flag : scene.m_Runtime.m_WorldChanged)
	{
		REQUIRE(flag == 0);
	}

	const scene::NodeHandle edited = nodes[random.Below(2000)];
	scene::SetLocal(scene, edited, RandomLocal(random));
	scene::UpdateTransforms(scene, jobs);
	CHECK(AllWorldsMatchReference(scene));
	const u32 editedRow = scene::RowOf(scene, edited);

	for (u32 row = 0; row < scene.m_Parents.size(); ++row)
	{
		bool isInSubtree = false;

		for (u32 up = row; up != scene::NO_ROW; up = scene.m_Parents[up])
		{
			isInSubtree = isInSubtree || up == editedRow;
		}

		REQUIRE((scene.m_Runtime.m_WorldChanged[row] != 0) == isInSubtree);
	}

	// Reparenting moves the child and its subtree; the result still matches the reference.
	const scene::NodeHandle other = nodes[random.Below(2000)];

	if (scene::SetParent(scene, edited, other) == scene::SceneResult::OK)
	{
		scene::UpdateTransforms(scene, jobs);
		CHECK(AllWorldsMatchReference(scene));
	}
}

TEST_CASE("AnEditClearsTheChangedFlagsOfTheEditBefore")
{
	scene::SceneTables scene;
	const scene::NodeHandle first = scene::CreateNode(scene, { .m_Name = "first" });
	const scene::NodeHandle firstChild = scene::CreateNode(scene, { .m_Parent = first, .m_Name = "first child" });
	const scene::NodeHandle second = scene::CreateNode(scene, { .m_Name = "second" });
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	scene::UpdateTransforms(scene, jobs);

	scene::SetLocal
	(
		scene,
		first,
		{
			.m_Position = { 1.0f, 2.0f, 3.0f },
		}
	);

	scene::UpdateTransforms(scene, jobs);
	CHECK(scene.m_Runtime.m_WorldChanged[scene::RowOf(scene, first)] != 0);
	CHECK(scene.m_Runtime.m_WorldChanged[scene::RowOf(scene, firstChild)] != 0);

	// No update without an edit lies between the two, so only the row loop can clear the flags.
	scene::SetLocal
	(
		scene,
		second,
		{
			.m_Position = { 4.0f, 5.0f, 6.0f },
		}
	);

	scene::UpdateTransforms(scene, jobs);
	CHECK(scene.m_Runtime.m_WorldChanged[scene::RowOf(scene, first)] == 0);
	CHECK(scene.m_Runtime.m_WorldChanged[scene::RowOf(scene, firstChild)] == 0);
	CHECK(scene.m_Runtime.m_WorldChanged[scene::RowOf(scene, second)] != 0);
	CHECK(AllWorldsMatchReference(scene));
}

TEST_CASE("WorkersUpdateAPartlyEditedSceneLikeTheSerialPass")
{
	constexpr u32 NODE_COUNT = 30000; // levels wide enough for the jobs, see PARALLEL_LEVEL_MIN_ROWS
	constexpr u32 EDITED_EVERY = 100;
	constexpr u32 HIDDEN_EVERY = 700;
	Random random;
	scene::SceneTables scene;
	std::vector<scene::NodeHandle> nodes;

	for (u32 i = 0; i < NODE_COUNT; ++i)
	{
		scene::NodeDesc desc;
		desc.m_Local = RandomLocal(random);

		if (i >= 40)
		{
			desc.m_Parent = nodes[random.Below(i < 3000 ? i : 3000)];
		}

		nodes.push_back(scene::CreateNode(scene, desc));
	}

	jobs::JobSystem workers({ .m_WorkerThreadCount = WORKER_THREADS });
	scene::UpdateTransforms(scene, workers);

	for (u32 i = 0; i < NODE_COUNT; i += EDITED_EVERY)
	{
		scene::SetLocal(scene, nodes[i], RandomLocal(random));
	}

	for (u32 i = 0; i < NODE_COUNT; i += HIDDEN_EVERY)
	{
		scene::SetVisible(scene, nodes[i], false);
	}

	scene::SceneTables serial = scene;
	scene::UpdateTransforms(scene, workers);
	scene::UpdateTransformsSerial(serial);
	CHECK(AllWorldsMatchReference(scene));
	CHECK(scene.m_Runtime.m_WorldChanged == serial.m_Runtime.m_WorldChanged);
	CHECK(scene.m_Runtime.m_IsShown == serial.m_Runtime.m_IsShown);
	CHECK(scene::SceneChecksum(scene) == scene::SceneChecksum(serial));

	// From nothing: every row again gives the same visibility as the update of the edited rows alone.
	scene::MarkAllDirty(serial);
	scene::UpdateTransformsSerial(serial);
	CHECK(scene.m_Runtime.m_IsShown == serial.m_Runtime.m_IsShown);
}

TEST_CASE("VisibilityIncludesAncestors")
{
	scene::SceneTables scene;
	const scene::NodeHandle parent = scene::CreateNode(scene, { .m_Name = "parent" });
	const scene::NodeHandle child = scene::CreateNode(scene, { .m_Parent = parent, .m_Name = "child" });
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	scene::UpdateTransforms(scene, jobs);
	CHECK(scene.m_Runtime.m_IsShown[scene::RowOf(scene, child)] == 1);
	scene::SetVisible(scene, parent, false);
	scene::UpdateTransforms(scene, jobs);
	CHECK(scene.m_Runtime.m_IsShown[scene::RowOf(scene, child)] == 0);
	CHECK(scene.m_Runtime.m_IsShown[scene::RowOf(scene, parent)] == 0);
	scene::SetVisible(scene, parent, true);
	scene::UpdateTransforms(scene, jobs);
	CHECK(scene.m_Runtime.m_IsShown[scene::RowOf(scene, child)] == 1);
}

TEST_CASE("SelectionFollowsRowsThroughReorders")
{
	Random random;
	scene::SceneTables scene;
	const std::vector<scene::NodeHandle> nodes = BuildRandomScene(scene, random, 200);
	scene::SetSelected(scene, nodes[3], true);
	scene::SetSelected(scene, nodes[150], true);
	CHECK(scene::SelectionCount(scene) == 2);
	scene::FlushStructure(scene); // sorts by depth: rows move
	std::vector<scene::NodeHandle> selected;
	scene::CollectSelection(scene, selected);
	REQUIRE(selected.size() == 2);
	CHECK(((selected[0] == nodes[3] && selected[1] == nodes[150]) ||
		(selected[0] == nodes[150] && selected[1] == nodes[3])));

	CHECK(scene::IsSelected(scene, nodes[3]));
	scene::ClearSelection(scene);
	CHECK(scene::SelectionCount(scene) == 0);
}

TEST_CASE("ADestroyedSelectedNodeIsNotCountedAsSelected")
{
	scene::SceneTables scene;
	const scene::NodeHandle keep = scene::CreateNode(scene, { .m_Name = "keep" });
	const scene::NodeHandle doomed = scene::CreateNode(scene, { .m_Name = "doomed" });
	scene::SetSelected(scene, keep, true);
	scene::SetSelected(scene, doomed, true);
	REQUIRE(scene::SelectionCount(scene) == 2);

	scene::DestroyNode(scene, doomed);
	// SelectionCount is const and does not flush: the dead row must already be unselected.
	CHECK(scene::SelectionCount(scene) == 1);
	CHECK(scene::IsSelected(scene, keep));
}

TEST_CASE("TransformVersionIgnoresSelectionAndNames")
{
	scene::SceneTables scene;
	const scene::NodeHandle parent = scene::CreateNode(scene, { .m_Name = "parent" });
	const scene::NodeHandle child = scene::CreateNode(scene, { .m_Parent = parent, .m_Name = "child" });
	scene::UpdateTransformsSerial(scene);
	const scene::SceneRuntime& runtime = scene.m_Runtime;

	// The viewer link re-exports the matrices when this moves: a selection or a rename must leave it alone.
	u64 version = runtime.m_Version;
	u64 transformVersion = runtime.m_TransformVersion;
	scene::SetSelected(scene, child, true);
	scene::ClearSelection(scene);
	CHECK(scene::SetName(scene, child, "renamed"));
	scene::UpdateTransformsSerial(scene);
	CHECK(runtime.m_TransformVersion == transformVersion);
	CHECK(runtime.m_Version > version);

	// Every edit that changes what ExportInstanceWorlds returns moves it.
	auto isCounted = [&]()
	{
		const bool isTransformCounted = runtime.m_TransformVersion > transformVersion;
		const bool isEditCounted = runtime.m_Version > version;
		version = runtime.m_Version;
		transformVersion = runtime.m_TransformVersion;

		return isTransformCounted && isEditCounted;
	};

	isCounted(); // takes the current numbers
	CHECK(scene::SetLocal(scene, child, {}));
	CHECK(isCounted());
	scene::UpdateTransformsSerial(scene);
	CHECK(isCounted());
	CHECK(scene::SetVisible(scene, parent, false));
	CHECK(isCounted());
	scene::MarkAllDirty(scene);
	CHECK(isCounted());
	CHECK(scene::SetParent(scene, child, {}) == scene::SceneResult::OK);
	CHECK(isCounted());
	scene::FlushStructure(scene);
	CHECK(isCounted());
	scene::DestroyNode(scene, child);
	CHECK(isCounted());
	scene::ClearScene(scene);
	CHECK(isCounted());
}

// ------------------------------------------------------------------------------------------------ reflection
namespace
{
	struct SceneRegistry
	{
		reflect::Registry m_Registry = reflect::MakeRegistry();
		bool m_IsReady = false;
		std::string m_Errors;

		SceneRegistry()
		{
			scene::RegisterSceneReflection(m_Registry);
			m_IsReady = reflect::FinalizeRegistry(m_Registry, &m_Errors);
		}
	};
} // namespace

TEST_CASE("SceneTypesAreReflected")
{
	SceneRegistry registry;
	CHECK_MESSAGE(registry.m_IsReady, registry.m_Errors.c_str());
	const reflect::TypeInfo* tables = scene::SceneTablesType(registry.m_Registry);
	const reflect::TypeInfo* record = scene::NodeRecordType(registry.m_Registry);
	REQUIRE((tables != nullptr && record != nullptr));
	CHECK(reflect::FindField(*tables, "m_Parents") != nullptr);
	CHECK(reflect::FindField(*tables, "m_Locals") != nullptr);
	CHECK(reflect::FindField(*tables, "m_Runtime") == nullptr); // runtime state is skipped
	CHECK(reflect::FindField(*record, "m_Local") != nullptr);
	CHECK(reflect::FindType(registry.m_Registry, "scene::LocalTransformComponent") != nullptr);
}

TEST_CASE("SceneRoundTripsThroughReflectedJson")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	Random random;
	scene::SceneTables scene;
	std::vector<scene::NodeHandle> nodes = BuildRandomScene(scene, random, 1000);
	scene::SetVisible(scene, nodes[7], false);
	scene::SetName(scene, nodes[8], "quote \" and \\ and \n newline");
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	scene::UpdateTransforms(scene, jobs);
	const u64 checksum = scene::SceneChecksum(scene);

	const std::string text = scene::SceneToJSON(scene, registry.m_Registry);
	REQUIRE(!text.empty());
	scene::SceneTables loaded;
	const scene::SceneCheck result = scene::SceneFromJSON(loaded, text, registry.m_Registry);
	CHECK_MESSAGE(result.m_IsValid, result.m_Message.c_str());
	scene::UpdateTransforms(loaded, jobs);
	CHECK(scene::NodeCount(loaded) == 1000);
	CHECK(loaded.m_Names == scene.m_Names);
	CHECK(loaded.m_Parents == scene.m_Parents);
	CHECK(loaded.m_IsVisible == scene.m_IsVisible);
	// names, parents and the recomputed world matrices, bit for bit
	CHECK(scene::SceneChecksum(loaded) == checksum);

	CHECK(scene::CheckInvariants(loaded).m_IsValid);
	CHECK(scene::SceneToJSON(loaded, registry.m_Registry) == text);

	// Loading into a scene that already has nodes: its old handles go stale.
	const scene::NodeHandle oldHandle = nodes[0];
	CHECK(scene::SceneFromJSON(scene, text, registry.m_Registry).m_IsValid);
	CHECK
	(
		(!scene::IsAlive(scene, oldHandle) ||
			scene::RowOf(scene, oldHandle) == scene::NO_ROW ||
			scene.m_Runtime.m_SlotGenerations[oldHandle.m_Index] != oldHandle.m_Generation)
	);
}

// The layout guard of the save file: the file records the layout hash of LocalTransformComponent; another hash loads by field
// name (migration) and says so, the same hash and an old file without one (0) load silently.
TEST_CASE("SceneFileRecordsItsTransformLayout")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	scene::SceneTables scene;
	scene::CreateNode(scene, { .m_Name = "a" });
	const std::string text = scene::SceneToJSON(scene, registry.m_Registry);
	const u64 layout = reflect::LayoutHashOf(*reflect::FindType(registry.m_Registry, "scene::LocalTransformComponent"));

	CHECK(scene.m_LocalsLayoutHash == layout);
	const std::string written = "\"m_LocalsLayoutHash\":" + std::to_string(layout);
	REQUIRE(text.find(written) != std::string::npos);

	scene::SceneTables same;
	const scene::SceneCheck sameResult = scene::SceneFromJSON(same, text, registry.m_Registry);
	CHECK((sameResult.m_IsValid && sameResult.m_Message.empty()));

	std::string changed = text;
	changed.replace(changed.find(written), written.size(), "\"m_LocalsLayoutHash\":12345");
	scene::SceneTables migrated;
	const scene::SceneCheck changedResult = scene::SceneFromJSON(migrated, changed, registry.m_Registry);
	CHECK(changedResult.m_IsValid);
	CHECK(changedResult.m_Message.find("migrated") != std::string::npos);
	CHECK(scene::NodeCount(migrated) == 1);
	CHECK(migrated.m_LocalsLayoutHash == layout); // the scene now holds this build's layout

	std::string old = text;
	old.replace(old.find(written), written.size(), "\"m_LocalsLayoutHash\":0");
	scene::SceneTables oldFile;
	const scene::SceneCheck oldResult = scene::SceneFromJSON(oldFile, old, registry.m_Registry);
	CHECK((oldResult.m_IsValid && oldResult.m_Message.empty()));
}

TEST_CASE("BadSceneFilesAreRefusedAndLeaveTheSceneAlone")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	scene::SceneTables scene;
	const scene::NodeHandle keep = scene::CreateNode(scene, { .m_Name = "keep" });
	const char* const badFiles[] =
	{
		"{ \"m_Names\": [ \"a\" ], \"m_Parents\": [ 0 ] ", // truncated
		"{ \"m_FileVersion\": 99 }", // unknown version
		"{}", // no version: not a scene file
		"{ \"m_Version\": 1, \"m_Type\": \"material\" }", // another JSON file, as a material document is
		"{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\", \"b\" ], \"m_Parents\": [ 4294967295 ] }", // columns differ in length
		"{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\" ], \"m_Parents\": [ 0 ], \"m_Locals\": [ {} ], \"m_IsVisible\": [ 1 ], "
		"\"m_ModelInstances\": [ 4294967295 ], \"m_SourceNodes\": [ 4294967295 ] }", // its own parent
		"{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\", \"b\" ], \"m_Parents\": [ 1, 0 ], \"m_Locals\": [ {}, {} ], "
		"\"m_IsVisible\": [ 1, 1 ], "
		"\"m_ModelInstances\": [ 4294967295, 4294967295 ], \"m_SourceNodes\": [ 4294967295, 4294967295 ] }", // a cycle
	};

	for (const char* text : badFiles)
	{
		const scene::SceneCheck result = scene::SceneFromJSON(scene, text, registry.m_Registry);
		CHECK_MESSAGE(!result.m_IsValid, text);
		CHECK(scene::IsAlive(scene, keep));
		CHECK(scene::NodeCount(scene) == 1);
	}
}

TEST_CASE("RotationsFromFilesAreRefusedOrRepaired")
{
	scene::SceneTables scene;
	scene::CreateNode(scene, {});
	CHECK(scene::CheckSavedColumns(scene).m_IsValid);
	scene.m_Locals[0].m_Rotation[1] = std::numeric_limits<f32>::quiet_NaN();
	CHECK_FALSE(scene::CheckSavedColumns(scene).m_IsValid);
	scene.m_Locals[0].m_Rotation[1] = std::numeric_limits<f32>::infinity();
	CHECK_FALSE(scene::CheckSavedColumns(scene).m_IsValid);
	scene.m_Locals[0].m_Rotation[1] = 0.0f;
	scene.m_Locals[0].m_Rotation[3] = 0.0f;
	CHECK(scene::CheckSavedColumns(scene).m_IsValid); // zero: a load repairs it

	f32 offUnit[4] = { 0.5f, 0.0f, 0.0f, 0.5f };
	scene::RepairRotation(offUnit);
	CHECK(offUnit[0] == doctest::Approx(0.70710678f));
	CHECK(offUnit[3] == doctest::Approx(0.70710678f));

	f32 noRotation[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	scene::RepairRotation(noRotation);
	CHECK(noRotation[3] == 1.0f);
}

TEST_CASE("NonFiniteTransformsAreRejectedBySceneAndHistory")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle node = scene::CreateNode(scene, { .m_Name = "keep" });
	const f32 invalidValues[] = { std::numeric_limits<f32>::quiet_NaN(), std::numeric_limits<f32>::infinity() };

	for (f32 value : invalidValues)
	{
		for (u32 field = 0; field < 3; ++field)
		{
			scene::LocalTransformComponent invalid;

			if (field == 0)
			{
				invalid.m_Position[0] = value;
			}
			else if (field == 1)
			{
				invalid.m_Rotation[0] = value;
			}
			else
			{
				invalid.m_Scale[0] = value;
			}

			scene::NodeRecord record;
			REQUIRE(scene::FindNodeRecord(scene, node, record));
			record.m_Name = "changed";
			record.m_Local = invalid;
			CHECK_FALSE(scene::SetNodeRecord(scene, node, record));
			CHECK_FALSE(scene::SetLocal(scene, node, invalid));
			CHECK_FALSE(scene::EditSetLocal(scene, history, node, invalid));
			CHECK(undo::StepCount(history.m_Undo) == 1);
			REQUIRE(scene::FindNodeRecord(scene, node, record));
			CHECK(record.m_Name == "keep");
			CHECK(record.m_Local.m_Position[0] == 0.0f);
			CHECK(record.m_Local.m_Rotation[0] == 0.0f);
			CHECK(record.m_Local.m_Scale[0] == 1.0f);

			scene.m_Locals[0] = invalid;
			CHECK_FALSE(scene::CheckSavedColumns(scene).m_IsValid);
			scene.m_Locals[0] = {};
		}
	}

	scene::LocalTransformComponent invalid;
	invalid.m_Position[0] = std::numeric_limits<f32>::quiet_NaN();
	const scene::LocalTransformComponent valid;
	const auto bytes = [](const scene::LocalTransformComponent& local)
	{
		return std::span<const u8>(reinterpret_cast<const u8*>(&local), sizeof(local));
	};

	undo::BeginStep(history.m_Undo, "Invalid transform");
	undo::RecordChange
	(
		history.m_Undo,
		{
			.m_Domain = &scene::SCENE_CHANGES,
			.m_Op = static_cast<u16>(scene::SceneChangeOp::SET_LOCAL),
			.m_TargetIndex = node.m_Index,
			.m_TargetGeneration = node.m_Generation,
		},
		bytes(invalid),
		bytes(valid)
	);

	undo::EndStep(history.m_Undo);
	const undo::DomainBinding bindings[] =
	{
		{
			.m_Domain = &scene::SCENE_CHANGES,
			.m_Context = &scene,
		},
	};

	CHECK(undo::Undo(history.m_Undo, bindings) == undo::UndoError::APPLY_FAILED);
	CHECK(scene::CheckSavedColumns(scene).m_IsValid);
}

TEST_CASE("ASceneSavedWithAZeroRotationLoadsWithTheIdentity")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	scene::SceneTables scene;
	scene::LocalTransformComponent zero;
	zero.m_Rotation[3] = 0.0f;
	scene::CreateNode(scene, { .m_Name = "zero", .m_Local = zero });
	const std::string text = scene::SceneToJSON(scene, registry.m_Registry);

	scene::SceneTables loaded;
	const scene::SceneCheck result = scene::SceneFromJSON(loaded, text, registry.m_Registry);
	REQUIRE(result.m_IsValid);
	REQUIRE(loaded.m_Locals.size() == 1);
	CHECK(loaded.m_Locals[0].m_Rotation[3] == 1.0f);
}

TEST_CASE("NodeRecordRoundTripsThroughJson")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	const reflect::TypeInfo* type = scene::NodeRecordType(registry.m_Registry);
	REQUIRE(type != nullptr);
	scene::NodeRecord record;
	record.m_Name = "wheel";
	record.m_Local.m_Position[1] = 2.5f;
	record.m_Local.m_Rotation[2] = 0.5f;
	record.m_IsVisible = false;
	record.m_ModelInstance = 3;
	std::string text;
	reflect::WriteJSON(text, &record, *type);
	scene::NodeRecord back;
	REQUIRE(reflect::ReadJSON(text, &back, *type).m_IsOk);
	CHECK((back.m_Name == "wheel" && back.m_Local.m_Position[1] == 2.5f && back.m_Local.m_Rotation[2] == 0.5f));

	CHECK((!back.m_IsVisible && back.m_ModelInstance == 3 && back.m_SourceNode == scene::NO_LINK));
}

namespace
{
	// A save makes a new temporary file and renames it over the target. Windows refuses to replace a read-only file;
	// other systems refuse a new file in a folder without write permission.
	void SetSaveBlocked(const std::filesystem::path& target, bool isBlocked)
	{
#if defined(_WIN32)
		const std::filesystem::path& locked = target;
#else
		const std::filesystem::path locked = target.parent_path();
#endif
		const std::filesystem::perms writeBits =
			std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
		std::error_code ignored; // nothing to unlock before the first save
		std::filesystem::permissions
		(
			locked,
			writeBits,
			isBlocked ? std::filesystem::perm_options::remove : std::filesystem::perm_options::add,
			ignored
		);
	}

	bool CanBlockSaves()
	{
#if defined(_WIN32)
		return true;
#else
		return geteuid() != 0; // root writes in spite of the permissions
#endif
	}

	// A refused rename keeps its temporary file; the test removes it before it counts what a good save leaves.
	void RemoveTemporaryFiles(const std::filesystem::path& folder)
	{
		std::vector<std::filesystem::path> temporaryFiles;

		for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
		{
			if (entry.path().extension() == ".tmp")
			{
				temporaryFiles.push_back(entry.path());
			}
		}

		for (const std::filesystem::path& temporaryFile : temporaryFiles)
		{
			std::filesystem::remove(temporaryFile);
		}
	}

	// The path as UTF-8 text, the encoding the scene file functions take (a narrow string is the ANSI code page on Windows).
	std::string ToUTF8(const std::filesystem::path& path)
	{
		const std::u8string text = path.generic_u8string();

		return std::string(reinterpret_cast<const char*>(text.data()), text.size());
	}

	// The whole file, opened through the path object so a temporary folder with a non-ASCII name opens on Windows too.
	std::string ReadWholeFile(const std::filesystem::path& path)
	{
		std::ifstream file(path, std::ios::binary);
		REQUIRE(file.is_open());

		return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	}

	u32 CountEntries(const std::filesystem::path& folder)
	{
		u32 count = 0;

		for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder))
		{
			MARK_UNUSED(entry);
			++count;
		}

		return count;
	}
} // namespace

TEST_CASE("SceneFilesReportErrorsWithoutAnErrorPointerAndSaveAtomically")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	scene::SceneTables scene;
	scene::CreateNode(scene, { .m_Name = "keep" });
	const std::filesystem::path folder = platform_test::MakeUniqueTemporaryFolder("prismlab_scene_atomic");
	REQUIRE(std::filesystem::create_directories(folder));
	const std::string missing = ToUTF8(folder / "missing.json");
	const std::string missingFolder = ToUTF8(folder / "missing" / "scene.json");
	const std::filesystem::path scenePath = folder / "scene.json";
	const std::string path = ToUTF8(scenePath);
	// A null error pointer is allowed: a failure path that writes through it crashes here.
	CHECK(!scene::LoadSceneFile(scene, registry.m_Registry, missing.c_str(), nullptr));
	CHECK(!scene::SaveSceneFile(scene, registry.m_Registry, missingFolder.c_str(), nullptr));
	std::string error;
	CHECK(!scene::LoadSceneFile(scene, registry.m_Registry, missing.c_str(), &error));
	CHECK(!error.empty());

	// The save goes through a temporary file: when it cannot finish, the old scene file stays as it was.
	REQUIRE(scene::SaveSceneFile(scene, registry.m_Registry, path.c_str(), &error));
	// A file above the limit is refused before it is read; it is extended without writing its bytes.
	const std::filesystem::path largePath = folder / "large.json";
	std::filesystem::copy_file(scenePath, largePath);
	std::error_code resizeError;
	std::filesystem::resize_file(largePath, scene::MAXIMUM_SCENE_FILE_BYTES + 1, resizeError);
	REQUIRE(!resizeError);
	CHECK(!scene::LoadSceneFile(scene, registry.m_Registry, ToUTF8(largePath).c_str(), &error));
	CHECK(error == "cannot read " + ToUTF8(largePath));
	std::filesystem::remove(largePath);
	const std::string saved = ReadWholeFile(scenePath);
	scene::CreateNode(scene, { .m_Name = "second" });

	if (!CanBlockSaves())
	{
		std::filesystem::remove_all(folder);
		MESSAGE("skipped: root can write despite the folder permissions");
		engine::test::MarkTestSkipped();

		return;
	}

	SetSaveBlocked(scenePath, true);
	CHECK(!scene::SaveSceneFile(scene, registry.m_Registry, path.c_str(), &error));
	const std::string after = ReadWholeFile(scenePath);
	CHECK(after == saved);
	SetSaveBlocked(scenePath, false);
	RemoveTemporaryFiles(folder);

	REQUIRE(scene::SaveSceneFile(scene, registry.m_Registry, path.c_str(), &error));
	CHECK(CountEntries(folder) == 1);
	std::filesystem::remove_all(folder);
}

// ------------------------------------------------------------------------------------------------ history
TEST_CASE("RenameReparentAndTransformEditsUndoAndRedo")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Name = "b" });
	CHECK(scene::EditRename(scene, history, a, "alpha"));
	CHECK(!scene::EditRename(scene, history, a, "alpha")); // same name: nothing recorded
	CHECK(scene::EditReparent(scene, history, b, a) == scene::SceneResult::OK);
	scene::LocalTransformComponent moved;
	moved.m_Position[0] = 5.0f;
	CHECK(scene::EditSetLocal(scene, history, b, moved));
	CHECK(scene::EditSetVisible(scene, history, b, false));
	CHECK(undo::StepCount(history.m_Undo) == 5);

	scene::NodeRecord record;
	CHECK(scene::UndoEdit(scene, history)); // visibility
	scene::FindNodeRecord(scene, b, record);
	CHECK(record.m_IsVisible);
	CHECK(scene::UndoEdit(scene, history)); // local
	scene::FindNodeRecord(scene, b, record);
	CHECK(record.m_Local.m_Position[0] == 0.0f);
	CHECK(scene::UndoEdit(scene, history)); // reparent
	CHECK(scene::ParentOf(scene, b).m_Generation == 0);
	CHECK(scene::UndoEdit(scene, history)); // rename
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Name == "a");
	CHECK(!scene::UndoEdit(scene, history));
	CHECK(scene::CanRedo(history));

	CHECK(scene::RedoEdit(scene, history));
	CHECK(scene::RedoEdit(scene, history));
	CHECK(scene::ParentOf(scene, b) == a);
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Name == "alpha");

	// After a new edit there is nothing to redo: the undone steps stay in the tree as another branch.
	CHECK(scene::EditRename(scene, history, b, "beta"));
	CHECK(!scene::CanRedo(history));
	CHECK(scene::CheckInvariants(scene).m_IsValid);
}

TEST_CASE("UndoOfAReparentPutsTheNodeBackAmongItsSiblings")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Name = "b" });
	const scene::NodeHandle c = scene::CreateNode(scene, { .m_Name = "c" });
	const scene::NodeHandle d = scene::CreateNode(scene, { .m_Name = "d" });

	// Siblings are listed in row order.
	const auto isInFirstOrder = [&]
	{
		return scene::RowOf(scene, a) < scene::RowOf(scene, b) &&
			scene::RowOf(scene, b) < scene::RowOf(scene, c) &&
			scene::RowOf(scene, c) < scene::RowOf(scene, d);
	};

	REQUIRE(isInFirstOrder());
	scene::BeginHistoryGroup(history);
	REQUIRE(scene::EditReparent(scene, history, a, d) == scene::SceneResult::OK);
	REQUIRE(scene::EditReparent(scene, history, c, d) == scene::SceneResult::OK);
	scene::EndHistoryGroup(scene, history);
	// Where a new child lands is SetParent's choice; a redo has to choose the same.
	const bool isABeforeC = scene::RowOf(scene, a) < scene::RowOf(scene, c);

	CHECK(scene::UndoEdit(scene, history));
	CHECK(isInFirstOrder());
	CHECK(scene::CheckInvariants(scene).m_IsValid);

	CHECK(scene::RedoEdit(scene, history));
	CHECK((scene::ParentOf(scene, a) == d && scene::ParentOf(scene, c) == d));
	CHECK((scene::RowOf(scene, a) < scene::RowOf(scene, c)) == isABeforeC);
	CHECK(scene::CheckInvariants(scene).m_IsValid);

	CHECK(scene::UndoEdit(scene, history));
	CHECK(isInFirstOrder());
}

TEST_CASE("UndoDeleteRestoresSiblingOrderAfterInterleavingChanges")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Name = "b" });
	const scene::NodeHandle a1 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a1" });
	const scene::NodeHandle a2 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a2" });
	const scene::NodeHandle b1 = scene::CreateNode(scene, { .m_Parent = b, .m_Name = "b1" });
	const scene::NodeHandle deleted[] = { a2 };
	REQUIRE(scene::EditDestroyNodes(scene, history, deleted));
	REQUIRE(scene::EditReparent(scene, history, a1, b1) == scene::SceneResult::OK);
	REQUIRE(scene::UndoEdit(scene, history));
	REQUIRE(scene::UndoEdit(scene, history));
	CHECK(scene::SiblingIndexOf(scene, a1) == 0);
	CHECK(scene::SiblingIndexOf(scene, a2) == 1);
	CHECK(scene::CheckInvariants(scene).m_IsValid);
}

TEST_CASE("UndoDeleteRestoresSeveralSiblingsAndSubtrees")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Name = "b" });
	const scene::NodeHandle a1 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a1" });
	const scene::NodeHandle a2 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a2" });
	const scene::NodeHandle a3 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a3" });
	const scene::NodeHandle b1 = scene::CreateNode(scene, { .m_Parent = b, .m_Name = "b1" });
	const scene::NodeHandle a4 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a4" });
	const scene::NodeHandle child1 = scene::CreateNode(scene, { .m_Parent = a2, .m_Name = "child1" });
	const scene::NodeHandle child2 = scene::CreateNode(scene, { .m_Parent = a2, .m_Name = "child2" });
	const scene::NodeHandle deleted[] = { a2, a3 };
	REQUIRE(scene::EditDestroyNodes(scene, history, deleted));
	REQUIRE(scene::EditReparent(scene, history, a1, b1) == scene::SceneResult::OK);
	REQUIRE(scene::UndoEdit(scene, history));
	REQUIRE(scene::UndoEdit(scene, history));
	CHECK(scene::SiblingIndexOf(scene, a1) == 0);
	CHECK(scene::SiblingIndexOf(scene, a2) == 1);
	CHECK(scene::SiblingIndexOf(scene, a3) == 2);
	CHECK(scene::SiblingIndexOf(scene, a4) == 3);
	CHECK(scene::ParentOf(scene, child1) == a2);
	CHECK(scene::SiblingIndexOf(scene, child1) == 0);
	CHECK(scene::SiblingIndexOf(scene, child2) == 1);
	CHECK(scene::CheckInvariants(scene).m_IsValid);
}

TEST_CASE("UndoDeleteRestoresRootAndSiblingOrder")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Name = "b" });
	const scene::NodeHandle c = scene::CreateNode(scene, { .m_Name = "c" });
	const scene::NodeHandle a1 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a1" });
	const scene::NodeHandle a2 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a2" });
	const scene::NodeHandle b1 = scene::CreateNode(scene, { .m_Parent = b, .m_Name = "b1" });
	const scene::NodeHandle deleted[] = { c, a2 };
	REQUIRE(scene::EditDestroyNodes(scene, history, deleted));
	REQUIRE(scene::EditReparent(scene, history, a1, b1) == scene::SceneResult::OK);
	REQUIRE(scene::UndoEdit(scene, history));
	REQUIRE(scene::UndoEdit(scene, history));
	CHECK(scene::SiblingIndexOf(scene, c) == 2);
	CHECK(scene::SiblingIndexOf(scene, a1) == 0);
	CHECK(scene::SiblingIndexOf(scene, a2) == 1);
	CHECK(scene::CheckInvariants(scene).m_IsValid);
}

TEST_CASE("RedoCreateRestoresSiblingOrderAfterInterleavingChanges")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Name = "b" });
	const scene::NodeHandle a1 = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "a1" });
	const scene::NodeHandle a2 = scene::EditCreateNode(scene, history, { .m_Parent = a, .m_Name = "a2" });
	const scene::NodeHandle b1 = scene::CreateNode(scene, { .m_Parent = b, .m_Name = "b1" });
	REQUIRE(scene::UndoEdit(scene, history));
	REQUIRE(scene::SetParent(scene, a1, b1) == scene::SceneResult::OK);
	scene::FlushStructure(scene);
	REQUIRE(scene::SetParent(scene, a1, a) == scene::SceneResult::OK);
	scene::FlushStructure(scene);
	REQUIRE(scene::RedoEdit(scene, history));
	CHECK(scene::SiblingIndexOf(scene, a1) == 0);
	CHECK(scene::SiblingIndexOf(scene, a2) == 1);
	CHECK(scene::CheckInvariants(scene).m_IsValid);
}

TEST_CASE("GroupedEditsUndoAsOneStep")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Name = "b" });
	const scene::NodeHandle c = scene::CreateNode(scene, { .m_Name = "c" });
	scene::BeginHistoryGroup(history);
	scene::EditReparent(scene, history, b, a);
	scene::EditReparent(scene, history, c, a);
	scene::EditRename(scene, history, a, "group");
	scene::EndHistoryGroup(scene, history);
	CHECK(scene::EditRename(scene, history, c, "outside"));
	CHECK(scene::UndoEdit(scene, history)); // the lone rename
	CHECK(scene::UndoEdit(scene, history)); // the whole group
	CHECK((scene::ParentOf(scene, b).m_Generation == 0 && scene::ParentOf(scene, c).m_Generation == 0));
	scene::NodeRecord record;
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Name == "a");
	CHECK(scene::RedoEdit(scene, history));
	CHECK((scene::ParentOf(scene, b) == a && scene::ParentOf(scene, c) == a));
}

TEST_CASE("SceneEditsKeepTheOldBranchAndJumpBetweenBranches")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	CHECK(scene::EditRename(scene, history, a, "first")); // step 1
	CHECK(scene::UndoEdit(scene, history));
	CHECK(scene::EditRename(scene, history, a, "second")); // step 2, a branch beside step 1
	CHECK(undo::StepCount(history.m_Undo) == 3);
	CHECK(!scene::CanRedo(history));
	CHECK(scene::JumpToHistoryStep(scene, history, 1)); // across the branch point: undo 2, redo 1
	scene::NodeRecord record;
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Name == "first");
	CHECK(scene::JumpToHistoryStep(scene, history, 2));
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Name == "second");
	CHECK(!scene::JumpToHistoryStep(scene, history, 99));
}

TEST_CASE("ContinuedSceneEditsMakeOneStepAndAFreshEditStartsAnother")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	scene::LocalTransformComponent local;
	local.m_Position[0] = 1.0f;
	CHECK(scene::EditSetLocal(scene, history, a, local)); // the first frame of a drag
	local.m_Position[0] = 2.0f;
	CHECK(scene::EditSetLocal(scene, history, a, local, true));
	local.m_Position[0] = 3.0f;
	CHECK(scene::EditSetLocal(scene, history, a, local, true));
	CHECK(undo::StepCount(history.m_Undo) == 2);
	local.m_Position[0] = 4.0f;
	CHECK(scene::EditSetLocal(scene, history, a, local)); // not a continuation: a new step
	CHECK(undo::StepCount(history.m_Undo) == 3);
	CHECK(scene::UndoEdit(scene, history));
	scene::NodeRecord record;
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Local.m_Position[0] == 3.0f);
	CHECK(scene::UndoEdit(scene, history));
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Local.m_Position[0] == 0.0f); // the whole drag undone at once
	CHECK(scene::EditRename(scene, history, a, "typed"));
	CHECK(scene::EditRename(scene, history, a, "typed text", true));
	CHECK(scene::UndoEdit(scene, history));
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Name == "a");
}

TEST_CASE("ClearHistoryMakesTheCurrentSceneTheRoot")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	CHECK(scene::EditSetVisible(scene, history, a, false));
	scene::ClearHistory(scene, history);
	CHECK((!scene::CanUndo(history) && !scene::CanRedo(history) && undo::StepCount(history.m_Undo) == 1));
	scene::NodeRecord record;
	scene::FindNodeRecord(scene, a, record);
	CHECK(!record.m_IsVisible); // the data stays as it is
}

TEST_CASE("SceneHistoryPrunesTheOldestStepsPastTheLimit")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	undo::SetStepLimit(history.m_Undo, 5);

	for (u32 i = 1; i <= 20; ++i)
	{
		CHECK(scene::EditRename(scene, history, a, "name" + std::to_string(i)));
	}

	CHECK(undo::StepCount(history.m_Undo) == 6); // the root and the five newest edits
	u32 undone = 0;

	while (scene::UndoEdit(scene, history))
	{
		++undone;
	}

	CHECK(undone == 5);
	scene::NodeRecord record;
	scene::FindNodeRecord(scene, a, record);
	CHECK(record.m_Name == "name15"); // the state the pruned root stands for
}

TEST_CASE("RefusedReparentRecordsNothing")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "b" });
	CHECK(scene::EditReparent(scene, history, a, b) == scene::SceneResult::CYCLE);
	CHECK(scene::EditReparent(scene, history, b, a) == scene::SceneResult::OK); // already there
	CHECK(undo::StepCount(history.m_Undo) == 1);
}

// A correctly sized REPARENT whose parent would make a cycle is refused by ApplySceneChange half way through a step. The
// valid change applied before it is rolled back: Undo and Redo return APPLY_FAILED, assert nothing, and leave the scene
// and the history position exactly as they were.
TEST_CASE("FailedSceneStepIsRolledBackAndLeavesTheStateUnchanged")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Parent = a, .m_Name = "b" });
	const scene::NodeHandle c = scene::CreateNode(scene, { .m_Name = "c" });
	scene::LocalTransformComponent before;
	scene::LocalTransformComponent after;
	after.m_Position[0] = 5.0f;
	scene::SetLocal(scene, c, after);

	const auto bytesOf = [](const auto& value)
	{
		std::vector<u8> bytes(sizeof(value));
		std::memcpy(bytes.data(), &value, sizeof(value));

		return bytes;
	};

	const auto record = [&](undo::ChangeDesc desc, const std::vector<u8>& oldBytes, const std::vector<u8>& newBytes)
	{
		desc.m_Domain = &scene::SCENE_CHANGES;
		undo::RecordChange(history.m_Undo, desc, oldBytes, newBytes);
	};

	// One step: a reparent of `a` under its own child `b` (cycle, on REVERT and on APPLY), then a valid SET_LOCAL.
	// Reverting runs the SET_LOCAL first (newest first), so the failing reparent comes after an applied change.
	undo::BeginStep(history.m_Undo, "Corrupt");
	record
	(
		{
			.m_Op = static_cast<u16>(scene::SceneChangeOp::REPARENT),
			.m_TargetIndex = a.m_Index,
			.m_TargetGeneration = a.m_Generation,
		},
		bytesOf(scene::ReparentPayload{ .m_Parent = b }),
		bytesOf(scene::ReparentPayload{ .m_Parent = b })
	);

	record
	(
		{
			.m_Op = static_cast<u16>(scene::SceneChangeOp::SET_LOCAL),
			.m_TargetIndex = c.m_Index,
			.m_TargetGeneration = c.m_Generation,
		},
		bytesOf(before),
		bytesOf(after)
	);

	undo::EndStep(history.m_Undo);
	REQUIRE(undo::StepCount(history.m_Undo) == 2);

	const undo::DomainBinding bindings[] =
	{
		{
			.m_Domain = &scene::SCENE_CHANGES,
			.m_Context = &scene,
		},
	};

	const auto localOfC = [&]
	{
		scene::NodeRecord node;
		REQUIRE(scene::FindNodeRecord(scene, c, node));

		return node.m_Local.m_Position[0];
	};

	// Undo: SET_LOCAL reverts (x -> 0), then the reparent fails; the x is put back.
	CHECK(undo::Undo(history.m_Undo, bindings) == undo::UndoError::APPLY_FAILED);
	CHECK(localOfC() == 5.0f);
	CHECK(scene::ParentOf(scene, a).m_Index == scene::NodeHandle{}.m_Index);
	CHECK(scene::ParentOf(scene, b).m_Index == a.m_Index);

	CHECK(history.m_Undo.m_Current == 1);

	// Redo: a second step whose SET_LOCAL applies and whose reparent then fails (APPLY side); its REVERT side is valid.
	const auto recordStep =
		[&](scene::SceneHistory& target, const char* label, scene::NodeHandle oldParent, scene::NodeHandle newParent)
	{
		undo::BeginStep(target.m_Undo, label);
		undo::RecordChange
		(
			target.m_Undo,
			{
				.m_Domain = &scene::SCENE_CHANGES,
				.m_Op = static_cast<u16>(scene::SceneChangeOp::SET_LOCAL),
				.m_TargetIndex = c.m_Index,
				.m_TargetGeneration = c.m_Generation,
			},
			bytesOf(before),
			bytesOf(after)
		);

		undo::RecordChange
		(
			target.m_Undo,
			{
				.m_Domain = &scene::SCENE_CHANGES,
				.m_Op = static_cast<u16>(scene::SceneChangeOp::REPARENT),
				.m_TargetIndex = a.m_Index,
				.m_TargetGeneration = a.m_Generation,
			},
			bytesOf(scene::ReparentPayload{ .m_Parent = oldParent }),
			bytesOf(scene::ReparentPayload{ .m_Parent = newParent })
		);

		undo::EndStep(target.m_Undo);
	};

	scene::SceneHistory redoHistory;
	recordStep(redoHistory, "CyclicRedo", scene::NodeHandle{}, b);
	const undo::DomainBinding redoBindings[] =
	{
		{
			.m_Domain = &scene::SCENE_CHANGES,
			.m_Context = &scene,
		},
	};

	REQUIRE(undo::Undo(redoHistory.m_Undo, redoBindings) == undo::UndoError::NONE);
	CHECK(localOfC() == 0.0f);
	CHECK(undo::Redo(redoHistory.m_Undo, redoBindings) == undo::UndoError::APPLY_FAILED);
	CHECK(localOfC() == 0.0f); // the SET_LOCAL that did apply was reverted again
	CHECK(scene::ParentOf(scene, a).m_Index == scene::NodeHandle{}.m_Index);
	CHECK(redoHistory.m_Undo.m_Current == 0);
}

// ------------------------------------------------------------------------------------------------ model links
TEST_CASE("DecomposeAffineInvertsTheLocalMatrix")
{
	Random random;

	for (u32 i = 0; i < 200; ++i)
	{
		const scene::LocalTransformComponent local = RandomLocal(random);
		scene::LocalTransformComponent back;
		render::DecomposeAffine(scene::LocalMatrix(local), back.m_Position, back.m_Rotation, back.m_Scale);
		REQUIRE(NearlyEqual(scene::LocalMatrix(back), scene::LocalMatrix(local)));
	}
}

TEST_CASE("DecomposeAffineKeepsTheRotationOfAZeroScale")
{
	Random random;
	constexpr u32 ALL_AXES = 7;

	for (u32 i = 0; i < 200; ++i)
	{
		// every choice of one, two or three axes with a zero scale
		const u32 zeroAxes = 1 + i % ALL_AXES;
		scene::LocalTransformComponent local = RandomLocal(random);

		for (u32 axis = 0; axis < 3; ++axis)
		{
			local.m_Scale[axis] = (zeroAxes & (1u << axis)) != 0 ? 0.0f : local.m_Scale[axis];
		}

		scene::LocalTransformComponent back;
		render::DecomposeAffine(scene::LocalMatrix(local), back.m_Position, back.m_Rotation, back.m_Scale);
		scene::RepairRotation(back.m_Rotation);
		CAPTURE(zeroAxes);
		CHECK(NearlyEqual(scene::LocalMatrix(back), scene::LocalMatrix(local)));
	}
}

TEST_CASE("GLTFNodesFillTheSceneAndMatchTheImportedWorlds")
{
	render::ModelAsset model;
	REQUIRE(ImportHierarchy(model));
	REQUIRE(model.m_Nodes.size() == 3);
	CHECK((model.m_Nodes[1].m_Parent == 0 && model.m_Nodes[0].m_Parent == render::NO_MODEL_INDEX));
	CHECK(model.m_Nodes[1].m_Name == "child");

	scene::SceneTables scene;
	std::vector<scene::NodeHandle> handles;
	CHECK(scene::FillSceneFromModel(scene, model, &handles) == 3);
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	scene::UpdateTransforms(scene, jobs);
	CHECK(scene::CheckInvariants(scene).m_IsValid);
	REQUIRE(model.m_Instances.size() == 2);

	for (const render::ModelInstance& instance : model.m_Instances)
	{
		const scene::NodeHandle node = handles[instance.m_Node];
		CHECK(NearlyEqual(scene::WorldOf(scene, node), instance.m_WorldFromLocal));
	}

	scene::NodeRecord record;
	scene::FindNodeRecord(scene, handles[2], record);
	CHECK((record.m_Name == "spinner" && record.m_SourceNode == 2 && record.m_ModelInstance == scene::NO_LINK));

	CHECK(std::fabs(record.m_Local.m_Rotation[1] - 0.7071068f) < MATRIX_TOLERANCE);
}

namespace
{
	u32 g_ModelWarningCount = 0;

	void CountModelWarnings(void*, core::LogLevel level, const char*)
	{
		g_ModelWarningCount += level == core::LogLevel::WARNING ? 1u : 0u;
	}
} // namespace

TEST_CASE("ModelNodesPastTheDepthLimitAreLeftOutWithTheirDescendantsOnly")
{
	// A chain two nodes longer than the scene allows, then a root of its own with one child.
	constexpr u32 CHAIN_LENGTH = scene::MAX_HIERARCHY_DEPTH + 2;
	constexpr u32 LATER_ROOT = CHAIN_LENGTH;
	constexpr u32 LATER_CHILD = CHAIN_LENGTH + 1;
	render::ModelAsset model;
	model.m_Nodes.resize(CHAIN_LENGTH + 2);

	for (u32 node = 1; node < CHAIN_LENGTH; ++node)
	{
		model.m_Nodes[node].m_Parent = node - 1;
	}

	model.m_Nodes[LATER_CHILD].m_Parent = LATER_ROOT;
	// The first node past the limit carries two instances: neither it nor a node for the second one may appear.
	model.m_Instances.resize(2);
	model.m_Instances[0].m_Node = scene::MAX_HIERARCHY_DEPTH;
	model.m_Instances[1].m_Node = scene::MAX_HIERARCHY_DEPTH;

	scene::SceneTables scene;
	std::vector<scene::NodeHandle> handles;
	// The import must say that nodes were left out: exactly one warning, from this call.
	g_ModelWarningCount = 0;
	const core::LogLevel previousLevel = core::GetMinimumLogLevel();
	core::SetMinimumLogLevel(core::LogLevel::WARNING);
	core::SetLogSink(CountModelWarnings, nullptr);
	const u32 createdCount = scene::FillSceneFromModel(scene, model, &handles);
	core::SetLogSink(nullptr, nullptr);
	core::SetMinimumLogLevel(previousLevel);
	CHECK(g_ModelWarningCount == 1);
	CHECK(createdCount == scene::MAX_HIERARCHY_DEPTH + 2);
	CHECK(handles[scene::MAX_HIERARCHY_DEPTH - 1].m_Generation != 0);
	CHECK(handles[scene::MAX_HIERARCHY_DEPTH].m_Generation == 0);
	CHECK(handles[scene::MAX_HIERARCHY_DEPTH + 1].m_Generation == 0);
	REQUIRE(handles[LATER_ROOT].m_Generation != 0);
	CHECK(scene::ParentOf(scene, handles[LATER_CHILD]) == handles[LATER_ROOT]);
	u32 rootCount = 0;

	for (const u32 parent : scene.m_Parents)
	{
		rootCount += parent == scene::NO_ROW ? 1u : 0u;
	}

	CHECK(rootCount == 2);
}

TEST_CASE("ModelExtraPrimitiveNodeRefusedAtTheDepthLimitIsWarnedAbout")
{
	// The chain reaches the last allowed level exactly, so every node exists; only the second primitive of the last
	// node (a child one level deeper) is refused, and the import must still say so.
	constexpr u32 CHAIN_LENGTH = scene::MAX_HIERARCHY_DEPTH;
	constexpr u32 LAST_NODE = CHAIN_LENGTH - 1;
	render::ModelAsset model;
	model.m_Nodes.resize(CHAIN_LENGTH);

	for (u32 node = 1; node < CHAIN_LENGTH; ++node)
	{
		model.m_Nodes[node].m_Parent = node - 1;
	}

	model.m_Instances.resize(2);
	model.m_Instances[0].m_Node = LAST_NODE;
	model.m_Instances[1].m_Node = LAST_NODE;

	scene::SceneTables scene;
	std::vector<scene::NodeHandle> handles;
	g_ModelWarningCount = 0;
	const core::LogLevel previousLevel = core::GetMinimumLogLevel();
	core::SetMinimumLogLevel(core::LogLevel::WARNING);
	core::SetLogSink(CountModelWarnings, nullptr);
	const u32 createdCount = scene::FillSceneFromModel(scene, model, &handles);
	core::SetLogSink(nullptr, nullptr);
	core::SetMinimumLogLevel(previousLevel);
	CHECK(g_ModelWarningCount == 1);
	CHECK(createdCount == CHAIN_LENGTH);
	CHECK(handles[LAST_NODE].m_Generation != 0);
}

TEST_CASE("BuiltInModelsBecomeARootWithOneNodePerInstance")
{
	const render::ModelAsset model = render::MakeMaterialGridModel(3, 2);
	scene::SceneTables scene;
	CHECK(scene::FillSceneFromModel(scene, model) == 1 + model.m_Instances.size());
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	scene::UpdateTransforms(scene, jobs);
	std::vector<core::Affine> worlds;
	std::vector<u8> shown;
	scene::ExportInstanceWorlds(scene, static_cast<u32>(model.m_Instances.size()), worlds, shown);

	for (size_t i = 0; i < model.m_Instances.size(); ++i)
	{
		CHECK(shown[i] == 1);
		CHECK(NearlyEqual(worlds[i], model.m_Instances[i].m_WorldFromLocal));
	}
}

TEST_CASE("ExportInstanceWorldsKeepsMovesAcrossSkippedUpdates")
{
	scene::SceneTables scene;
	const scene::NodeHandle parent = scene::CreateNode(scene, { .m_ModelInstance = 0 });
	scene::CreateNode(scene, { .m_Parent = parent, .m_ModelInstance = 1 });
	scene::UpdateTransformsSerial(scene);
	std::vector<core::Affine> worlds;
	std::vector<u8> shown;
	constexpr u32 INSTANCE_COUNT = 2;
	scene::ExportInstanceWorlds(scene, INSTANCE_COUNT, worlds, shown);
	const u64 previousVersion = scene.m_Runtime.m_TransformVersion;
	scene::LocalTransformComponent moved;
	moved.m_Position[0] = 10.0f;
	CHECK(scene::SetLocal(scene, parent, moved));
	scene::UpdateTransformsSerial(scene);
	scene::UpdateTransformsSerial(scene);
	CHECK(scene.m_Runtime.m_TransformVersion != previousVersion);
	scene::ExportInstanceWorlds(scene, INSTANCE_COUNT, worlds, shown);
	CHECK(worlds[0].m_Values[3] == 10.0f);
	CHECK(worlds[1].m_Values[3] == 10.0f);
	CHECK(shown[0] == 1);
	CHECK(shown[1] == 1);
}

// A history file with a valid checksum but a truncated reparent payload is refused when it is read, so no undo can reach
// ApplySceneChange half way through a step.
TEST_CASE("UndoFileWithATruncatedReparentPayloadIsRefusedOnLoad")
{
	scene::SceneTables scene;
	scene::SceneHistory history;
	const scene::NodeHandle a = scene::CreateNode(scene, { .m_Name = "a" });
	const scene::NodeHandle b = scene::CreateNode(scene, { .m_Name = "b" });
	REQUIRE(scene::EditReparent(scene, history, b, a) == scene::SceneResult::OK);

	// One step with a good reparent, then a reparent whose bytes are shorter than a ReparentPayload.
	const u8 truncated[3] = { 1, 2, 3 };
	undo::ChangeDesc desc;
	desc.m_Domain = &scene::SCENE_CHANGES;
	desc.m_Op = static_cast<u16>(scene::SceneChangeOp::REPARENT);
	desc.m_TargetIndex = b.m_Index;
	desc.m_TargetGeneration = b.m_Generation;
	undo::BeginStep(history.m_Undo, "Corrupt");
	undo::RecordChange(history.m_Undo, desc, truncated, std::span<const u8>(truncated, 2));
	undo::EndStep(history.m_Undo);

	const undo::ChangeDomain* const domains[] = { &scene::SCENE_CHANGES };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 7 };
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history.m_Undo, context, bytes) == undo::UndoFileStatus::OK);

	undo::UndoHistory loaded = undo::CreateHistory();
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::MALFORMED);
	CHECK(undo::StepCount(loaded) == 1); // untouched: only the root

	// A well formed reparent still loads and undoes.
	scene::SceneTables cleanScene;
	scene::SceneHistory cleanHistory;
	const scene::NodeHandle p = scene::CreateNode(cleanScene, { .m_Name = "p" });
	const scene::NodeHandle c = scene::CreateNode(cleanScene, { .m_Name = "c" });
	REQUIRE(scene::EditReparent(cleanScene, cleanHistory, c, p) == scene::SceneResult::OK);
	REQUIRE(undo::WriteHistory(cleanHistory.m_Undo, context, bytes) == undo::UndoFileStatus::OK);
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
	CHECK(undo::StepCount(loaded) == 2);
}
