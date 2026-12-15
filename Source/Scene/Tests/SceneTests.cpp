// Source/Scene/Tests/SceneTests.cpp
// Host-free tests of the scene tables: hierarchy invariants under random edits, handles, propagation against a serial reference
// (inline, 4 workers, serial path), incremental updates, JSON round trip through reflection, undo / redo, glTF fill and renderer
// extraction.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "doctest/doctest.h"

#include "Jobs/JobSystem.h"
#include "Reflect/JSON.h"
#include "Reflect/Registry.h"
#include "Render/GltfImport.h"
#include "Render/ModelAsset.h"
#include "Scene/ModelScene.h"
#include "Scene/Scene.h"
#include "Scene/SceneHistory.h"
#include "Scene/SceneJSON.h"
#include "Undo/UndoFile.h"

using namespace scene;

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

	LocalTransformComponent RandomLocal(Random& random)
	{
		LocalTransformComponent local;
		local.m_Position[0] = random.Unit() * 4.0f - 2.0f;
		local.m_Position[1] = random.Unit() * 4.0f - 2.0f;
		local.m_Position[2] = random.Unit() * 4.0f - 2.0f;
		const core::Vec3 axis = core::Normalize({
			.x = random.Unit() + 0.1f,
			.y = random.Unit(),
			.z = random.Unit(),
		});

		QuaternionFromAxisAngle(axis, random.Unit() * 6.0f, local.m_Rotation);
		local.m_Scale[0] = 0.5f + random.Unit();
		local.m_Scale[1] = 0.5f + random.Unit();
		local.m_Scale[2] = 0.5f + random.Unit();

		return local;
	}

	// A random forest: each node picks a random earlier node as parent (or none), so creation order is not level order.
	std::vector<NodeHandle> BuildRandomScene(SceneTables& scene, Random& random, u32 count)
	{
		std::vector<NodeHandle> nodes;

		for (u32 i = 0; i < count; ++i)
		{
			NodeDesc desc;
			desc.m_Name = "node " + std::to_string(i);
			desc.m_Local = RandomLocal(random);

			if (!nodes.empty() && random.Below(10) != 0)
			{
				desc.m_Parent = nodes[random.Below(static_cast<u32>(nodes.size()))];
			}

			nodes.push_back(CreateNode(scene, desc));
		}

		return nodes;
	}

	// The reference: walk each node up to its root, then multiply down. Shares no code with the propagation loop except the two
	// matrix functions (whose bits it must reproduce).
	core::Affine ReferenceWorld(SceneTables& scene, u32 row)
	{
		std::vector<u32> chain;

		for (u32 up = row; up != NO_ROW; up = scene.m_Parents[up])
		{
			chain.push_back(up);
		}

		core::Affine world = LocalMatrix(scene.m_Locals[chain.back()]);

		for (size_t i = chain.size() - 1; i-- > 0;)
		{
			world = MultiplyAffine(world, LocalMatrix(scene.m_Locals[chain[i]]));
		}

		return world;
	}

	bool SameBits(const core::Affine& a, const core::Affine& b)
	{
		return std::memcmp(a.m_Values, b.m_Values, sizeof(core::Affine)) == 0;
	}

	bool AllWorldsMatchReference(SceneTables& scene)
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
			if (!std::isfinite(a.m_Values[i]) || !std::isfinite(b.m_Values[i]) ||
				std::fabs(a.m_Values[i] - b.m_Values[i]) > MATRIX_TOLERANCE)
			{
				return false;
			}
		}

		return true;
	}

	// Two triangles' worth of glTF: node 0 at x = 2 with a mesh and a child at y = 3 (scale 2) with the same mesh; node 2 carries a rotation
	// quaternion and no mesh.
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
		render::GltfReport report;

		return render::ImportGltfMemory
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
	SceneTables scene;
	std::vector<NodeHandle> nodes = BuildRandomScene(scene, random, 500);
	FlushStructure(scene);
	SceneCheck check = CheckInvariants(scene);
	CHECK_MESSAGE(check.m_IsValid, check.m_Message.c_str());
	CHECK(NodeCount(scene) == 500);

	u32 okCount = 0;

	for (u32 step = 0; step < 300; ++step)
	{
		const NodeHandle child = nodes[random.Below(static_cast<u32>(nodes.size()))];
		const NodeHandle parent = random.Below(8) == 0
			? NodeHandle{}
			: nodes[random.Below(static_cast<u32>(nodes.size()))];
		okCount += SetParent(scene, child, parent) == SceneResult::OK ? 1 : 0;

		if (step % 25 == 0)
		{
			DestroyNode(scene, nodes[random.Below(static_cast<u32>(nodes.size()))]);
		}

		FlushStructure(scene);
		check = CheckInvariants(scene);
		REQUIRE(check.m_IsValid);
	}

	CHECK(okCount > 100);

	// Handles of surviving nodes still find their rows; dead ones are stale.
	u32 aliveCount = 0;

	for (NodeHandle node : nodes)
	{
		if (IsAlive(scene, node))
		{
			++aliveCount;
			CHECK(HandleAt(scene, RowOf(scene, node)) == node);
		}
		else
		{
			CHECK(RowOf(scene, node) == NO_ROW);
		}
	}

	CHECK(aliveCount == NodeCount(scene));
}

TEST_CASE("SetParentRefusesSelfCycleStaleAndTooDeep")
{
	SceneTables scene;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	const NodeHandle b = CreateNode(scene, { .m_Parent = a, .m_Name = "b" });
	const NodeHandle c = CreateNode(scene, { .m_Parent = b, .m_Name = "c" });
	CHECK(SetParent(scene, a, a) == SceneResult::SELF_PARENT);
	CHECK(SetParent(scene, a, c) == SceneResult::CYCLE);
	CHECK(SetParent(scene, a, b) == SceneResult::CYCLE);
	CHECK(SetParent(scene, c, a) == SceneResult::OK);
	CHECK(ParentOf(scene, c) == a);
	DestroyNode(scene, b);
	CHECK(SetParent(scene, b, a) == SceneResult::STALE_HANDLE);
	CHECK(SetParent(scene, c, b) == SceneResult::STALE_HANDLE);
	CHECK(!CreateNode(scene, { .m_Parent = b }).m_Generation); // stale parent -> null handle

	// A chain as deep as allowed; one more level is refused, by Create and by SetParent.
	SceneTables chain;
	NodeHandle tip = CreateNode(chain, { .m_Name = "0" });

	for (u32 depth = 1; depth < MAX_HIERARCHY_DEPTH; ++depth)
	{
		tip = CreateNode(chain, { .m_Parent = tip });
		REQUIRE(tip.m_Generation != 0);
	}

	CHECK(CreateNode(chain, { .m_Parent = tip }).m_Generation == 0);
	const NodeHandle loose = CreateNode(chain, { .m_Name = "loose" });
	CHECK(SetParent(chain, loose, tip) == SceneResult::TOO_DEEP);
}

TEST_CASE("HandlesGoStaleOnDestroyAndSlotsAreReused")
{
	SceneTables scene;
	const NodeHandle first = CreateNode(scene, { .m_Name = "first" });
	const NodeHandle child = CreateNode(scene, { .m_Parent = first, .m_Name = "child" });
	DestroyNode(scene, first);
	CHECK(!IsAlive(scene, first));
	CHECK(!IsAlive(scene, child)); // the subtree goes with it
	CHECK(NodeCount(scene) == 0);
	const NodeHandle again = CreateNode(scene, { .m_Name = "again" });
	CHECK(IsAlive(scene, again));
	CHECK(!IsAlive(scene, first)); // the slot was reused with a newer generation
	CHECK((again.m_Index == first.m_Index || again.m_Index == child.m_Index));
	CHECK(again.m_Generation > 1);
}

TEST_CASE("DestroyNodesMatchesOneByOneAndFlushesOnce")
{
	Random random;
	SceneTables batch;
	const std::vector<NodeHandle> nodes = BuildRandomScene(batch, random, 300);
	FlushStructure(batch);

	for (u32 row = 0; row < batch.m_Parents.size(); ++row)
	{
		// stand-ins for extracted rows: the removal list records them
		batch.m_Runtime.m_RenderRows[row] = row;
	}

	SceneTables oneByOne = batch; // the same rows and handles

	// Unordered picks, so descendants come before ancestors too; then a repeated and a null handle.
	std::vector<NodeHandle> doomed;

	for (u32 pick = 0; pick < 40; ++pick)
	{
		doomed.push_back(nodes[random.Below(static_cast<u32>(nodes.size()))]);
	}

	doomed.push_back(doomed.front());
	doomed.push_back({});

	const u64 structureVersion = batch.m_Runtime.m_StructureVersion;
	DestroyNodes(batch, doomed);
	FlushStructure(batch);

	for (NodeHandle node : doomed)
	{
		DestroyNode(oneByOne, node);
	}

	FlushStructure(oneByOne);

	CHECK(batch.m_Runtime.m_StructureVersion == structureVersion + 1);
	CHECK(batch.m_Parents.size() < nodes.size());
	CHECK(batch.m_Parents == oneByOne.m_Parents);
	CHECK(batch.m_Names == oneByOne.m_Names);
	CHECK(batch.m_Runtime.m_Slots == oneByOne.m_Runtime.m_Slots);
	CHECK(batch.m_Runtime.m_SlotGenerations == oneByOne.m_Runtime.m_SlotGenerations);
	CHECK(batch.m_Runtime.m_FreeSlots == oneByOne.m_Runtime.m_FreeSlots);
	CHECK(batch.m_Runtime.m_RemovedRenderRows == oneByOne.m_Runtime.m_RemovedRenderRows);
	const SceneCheck check = CheckInvariants(batch);
	CHECK_MESSAGE(check.m_IsValid, check.m_Message.c_str());

	// Nothing left to take: no edit is counted.
	const u64 version = batch.m_Runtime.m_Version;
	DestroyNodes(batch, doomed);
	CHECK(batch.m_Runtime.m_Version == version);
}

// ------------------------------------------------------------------------------------------------ propagation
TEST_CASE("PropagationMatchesTheSerialReferenceInlineAndWithWorkers")
{
	Random random;
	SceneTables scene;
	// Wide enough that levels pass PARALLEL_LEVEL_MIN_ROWS: 30000 nodes, most with a parent among the first 3000.
	std::vector<NodeHandle> nodes;

	for (u32 i = 0; i < 30000; ++i)
	{
		NodeDesc desc;
		desc.m_Local = RandomLocal(random);

		if (i >= 40)
		{
			desc.m_Parent = nodes[random.Below(i < 3000 ? i : 3000)];
		}

		nodes.push_back(CreateNode(scene, desc));
	}

	jobs::JobSystem inlineJobs({ .m_WorkerThreadCount = 0 });
	UpdateTransforms(scene, inlineJobs);
	CHECK(AllWorldsMatchReference(scene));
	const u64 inlineChecksum = SceneChecksum(scene);
	CHECK(LevelCount(scene) > 2);

	jobs::JobSystem workers({ .m_WorkerThreadCount = WORKER_THREADS });
	MarkAllDirty(scene);
	UpdateTransforms(scene, workers);
	CHECK(AllWorldsMatchReference(scene));
	CHECK(SceneChecksum(scene) == inlineChecksum);

	MarkAllDirty(scene);
	UpdateTransformsSerial(scene);
	CHECK(SceneChecksum(scene) == inlineChecksum);
}

TEST_CASE("OnlyTheSubtreeOfAnEditedNodeIsRecomputed")
{
	Random random;
	SceneTables scene;
	const std::vector<NodeHandle> nodes = BuildRandomScene(scene, random, 2000);
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	UpdateTransforms(scene, jobs);

	UpdateTransforms(scene, jobs); // nothing dirty: all changed flags clear

	for (u8 flag : scene.m_Runtime.m_WorldChanged)
	{
		REQUIRE(flag == 0);
	}

	const NodeHandle edited = nodes[random.Below(2000)];
	SetLocal(scene, edited, RandomLocal(random));
	UpdateTransforms(scene, jobs);
	CHECK(AllWorldsMatchReference(scene));
	const u32 editedRow = RowOf(scene, edited);

	for (u32 row = 0; row < scene.m_Parents.size(); ++row)
	{
		bool isInSubtree = false;

		for (u32 up = row; up != NO_ROW; up = scene.m_Parents[up])
		{
			isInSubtree = isInSubtree || up == editedRow;
		}

		REQUIRE((scene.m_Runtime.m_WorldChanged[row] != 0) == isInSubtree);
	}

	// Reparenting moves the child and its subtree; the result still matches the reference.
	const NodeHandle other = nodes[random.Below(2000)];

	if (SetParent(scene, edited, other) == SceneResult::OK)
	{
		UpdateTransforms(scene, jobs);
		CHECK(AllWorldsMatchReference(scene));
	}
}

TEST_CASE("VisibilityIncludesAncestors")
{
	SceneTables scene;
	const NodeHandle parent = CreateNode(scene, { .m_Name = "parent" });
	const NodeHandle child = CreateNode(scene, { .m_Parent = parent, .m_Name = "child" });
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	UpdateTransforms(scene, jobs);
	CHECK(scene.m_Runtime.m_IsShown[RowOf(scene, child)] == 1);
	SetVisible(scene, parent, false);
	UpdateTransforms(scene, jobs);
	CHECK(scene.m_Runtime.m_IsShown[RowOf(scene, child)] == 0);
	CHECK(scene.m_Runtime.m_IsShown[RowOf(scene, parent)] == 0);
	SetVisible(scene, parent, true);
	UpdateTransforms(scene, jobs);
	CHECK(scene.m_Runtime.m_IsShown[RowOf(scene, child)] == 1);
}

TEST_CASE("SelectionFollowsRowsThroughReorders")
{
	Random random;
	SceneTables scene;
	const std::vector<NodeHandle> nodes = BuildRandomScene(scene, random, 200);
	SetSelected(scene, nodes[3], true);
	SetSelected(scene, nodes[150], true);
	CHECK(SelectionCount(scene) == 2);
	FlushStructure(scene); // sorts by depth: rows move
	std::vector<NodeHandle> selected;
	CollectSelection(scene, selected);
	REQUIRE(selected.size() == 2);
	CHECK
	(
		((selected[0] == nodes[3] && selected[1] == nodes[150]) ||
		 (selected[0] == nodes[150] && selected[1] == nodes[3]))
	);

	CHECK(IsSelected(scene, nodes[3]));
	ClearSelection(scene);
	CHECK(SelectionCount(scene) == 0);
}

TEST_CASE("TransformVersionIgnoresSelectionAndNames")
{
	SceneTables scene;
	const NodeHandle parent = CreateNode(scene, { .m_Name = "parent" });
	const NodeHandle child = CreateNode(scene, { .m_Parent = parent, .m_Name = "child" });
	UpdateTransformsSerial(scene);
	const SceneRuntime& runtime = scene.m_Runtime;

	// The viewer link re-exports the matrices when this moves: a selection or a rename must leave it alone.
	u64 version = runtime.m_Version;
	u64 transformVersion = runtime.m_TransformVersion;
	SetSelected(scene, child, true);
	ClearSelection(scene);
	CHECK(SetName(scene, child, "renamed"));
	UpdateTransformsSerial(scene);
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
	CHECK(SetLocal(scene, child, {}));
	CHECK(isCounted());
	UpdateTransformsSerial(scene);
	CHECK(isCounted());
	CHECK(SetVisible(scene, parent, false));
	CHECK(isCounted());
	MarkAllDirty(scene);
	CHECK(isCounted());
	CHECK(SetParent(scene, child, {}) == SceneResult::OK);
	CHECK(isCounted());
	FlushStructure(scene);
	CHECK(isCounted());
	DestroyNode(scene, child);
	CHECK(isCounted());
	ClearScene(scene);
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
			RegisterSceneReflection(m_Registry);
			m_IsReady = reflect::FinalizeRegistry(m_Registry, &m_Errors);
		}
	};
} // namespace

TEST_CASE("SceneTypesAreReflected")
{
	SceneRegistry registry;
	CHECK_MESSAGE(registry.m_IsReady, registry.m_Errors.c_str());
	const reflect::TypeInfo* tables = SceneTablesType(registry.m_Registry);
	const reflect::TypeInfo* record = NodeRecordType(registry.m_Registry);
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
	SceneTables scene;
	std::vector<NodeHandle> nodes = BuildRandomScene(scene, random, 1000);
	SetVisible(scene, nodes[7], false);
	SetName(scene, nodes[8], "quote \" and \\ and \n newline");
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	UpdateTransforms(scene, jobs);
	const u64 checksum = SceneChecksum(scene);

	const std::string text = SceneToJSON(scene, registry.m_Registry);
	REQUIRE(!text.empty());
	SceneTables loaded;
	const SceneCheck result = SceneFromJSON(loaded, text, registry.m_Registry);
	CHECK_MESSAGE(result.m_IsValid, result.m_Message.c_str());
	UpdateTransforms(loaded, jobs);
	CHECK(NodeCount(loaded) == 1000);
	CHECK(loaded.m_Names == scene.m_Names);
	CHECK(loaded.m_Parents == scene.m_Parents);
	CHECK(loaded.m_IsVisible == scene.m_IsVisible);
	// names, parents and the recomputed world matrices, bit for bit
	CHECK(SceneChecksum(loaded) == checksum);

	CHECK(CheckInvariants(loaded).m_IsValid);
	CHECK(SceneToJSON(loaded, registry.m_Registry) == text);

	// Loading into a scene that already has nodes: its old handles go stale.
	const NodeHandle oldHandle = nodes[0];
	CHECK(SceneFromJSON(scene, text, registry.m_Registry).m_IsValid);
	CHECK
	(
		(!IsAlive(scene, oldHandle) || RowOf(scene, oldHandle) == NO_ROW ||
		 scene.m_Runtime.m_SlotGenerations[oldHandle.m_Index] != oldHandle.m_Generation)
	);
}

// The layout guard of the save file: the file records the layout hash of LocalTransformComponent; another hash loads by field
// name (migration) and says so, the same hash and an old file without one (0) load silently.
TEST_CASE("SceneFileRecordsItsTransformLayout")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	SceneTables scene;
	CreateNode(scene, { .m_Name = "a" });
	const std::string text = SceneToJSON(scene, registry.m_Registry);
	const u64 layout = reflect::LayoutHashOf
	(
		*reflect::FindType(registry.m_Registry, "scene::LocalTransformComponent")
	);

	CHECK(scene.m_LocalsLayoutHash == layout);
	const std::string written = "\"m_LocalsLayoutHash\":" + std::to_string(layout);
	REQUIRE(text.find(written) != std::string::npos);

	SceneTables same;
	const SceneCheck sameResult = SceneFromJSON(same, text, registry.m_Registry);
	CHECK((sameResult.m_IsValid && sameResult.m_Message.empty()));

	std::string changed = text;
	changed.replace(changed.find(written), written.size(), "\"m_LocalsLayoutHash\":12345");
	SceneTables migrated;
	const SceneCheck changedResult = SceneFromJSON(migrated, changed, registry.m_Registry);
	CHECK(changedResult.m_IsValid);
	CHECK(changedResult.m_Message.find("migrated") != std::string::npos);
	CHECK(NodeCount(migrated) == 1);
	CHECK(migrated.m_LocalsLayoutHash == layout); // the scene now holds this build's layout

	std::string old = text;
	old.replace(old.find(written), written.size(), "\"m_LocalsLayoutHash\":0");
	SceneTables oldFile;
	const SceneCheck oldResult = SceneFromJSON(oldFile, old, registry.m_Registry);
	CHECK((oldResult.m_IsValid && oldResult.m_Message.empty()));
}

TEST_CASE("BadSceneFilesAreRefusedAndLeaveTheSceneAlone")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	SceneTables scene;
	const NodeHandle keep = CreateNode(scene, { .m_Name = "keep" });
	const char* const badFiles[] =
	{
		"{ \"m_Names\": [ \"a\" ], \"m_Parents\": [ 0 ] ", // truncated
		"{ \"m_FileVersion\": 99 }", // unknown version
		"{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\", \"b\" ], \"m_Parents\": [ 4294967295 ] }", // columns differ in length
		"{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\" ], \"m_Parents\": [ 0 ], \"m_Locals\": [ {} ], \"m_IsVisible\": [ 1 ], "
		"\"m_ModelInstances\": [ 4294967295 ], \"m_SourceNodes\": [ 4294967295 ] }", // its own parent
		"{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\", \"b\" ], \"m_Parents\": [ 1, 0 ], \"m_Locals\": [ {}, {} ], \"m_IsVisible\": [ 1, 1 ], "
		"\"m_ModelInstances\": [ 4294967295, 4294967295 ], \"m_SourceNodes\": [ 4294967295, 4294967295 ] }", // a cycle
	};

	for (const char* text : badFiles)
	{
		const SceneCheck result = SceneFromJSON(scene, text, registry.m_Registry);
		CHECK_MESSAGE(!result.m_IsValid, text);
		CHECK(IsAlive(scene, keep));
		CHECK(NodeCount(scene) == 1);
	}
}

TEST_CASE("RotationsFromFilesAreRefusedOrRepaired")
{
	SceneTables scene;
	CreateNode(scene, {});
	CHECK(CheckSavedColumns(scene).m_IsValid);
	scene.m_Locals[0].m_Rotation[1] = std::numeric_limits<f32>::quiet_NaN();
	CHECK_FALSE(CheckSavedColumns(scene).m_IsValid);
	scene.m_Locals[0].m_Rotation[1] = std::numeric_limits<f32>::infinity();
	CHECK_FALSE(CheckSavedColumns(scene).m_IsValid);
	scene.m_Locals[0].m_Rotation[1] = 0.0f;
	scene.m_Locals[0].m_Rotation[3] = 0.0f;
	CHECK(CheckSavedColumns(scene).m_IsValid); // zero: a load repairs it

	f32 offUnit[4] = { 0.5f, 0.0f, 0.0f, 0.5f };
	RepairRotation(offUnit);
	CHECK(offUnit[0] == doctest::Approx(0.70710678f));
	CHECK(offUnit[3] == doctest::Approx(0.70710678f));

	f32 noRotation[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	RepairRotation(noRotation);
	CHECK(noRotation[3] == 1.0f);
}

TEST_CASE("ASceneSavedWithAZeroRotationLoadsWithTheIdentity")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	SceneTables scene;
	LocalTransformComponent zero;
	zero.m_Rotation[3] = 0.0f;
	CreateNode(scene, { .m_Name = "zero", .m_Local = zero });
	const std::string text = SceneToJSON(scene, registry.m_Registry);

	SceneTables loaded;
	const SceneCheck result = SceneFromJSON(loaded, text, registry.m_Registry);
	REQUIRE(result.m_IsValid);
	REQUIRE(loaded.m_Locals.size() == 1);
	CHECK(loaded.m_Locals[0].m_Rotation[3] == 1.0f);
}

TEST_CASE("NodeRecordRoundTripsThroughJson")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	const reflect::TypeInfo* type = NodeRecordType(registry.m_Registry);
	REQUIRE(type != nullptr);
	NodeRecord record;
	record.m_Name = "wheel";
	record.m_Local.m_Position[1] = 2.5f;
	record.m_Local.m_Rotation[2] = 0.5f;
	record.m_IsVisible = false;
	record.m_ModelInstance = 3;
	std::string text;
	reflect::WriteJSON(text, &record, *type);
	NodeRecord back;
	REQUIRE(reflect::ReadJSON(text, &back, *type).m_IsOk);
	CHECK
	(
		(back.m_Name == "wheel" && back.m_Local.m_Position[1] == 2.5f &&
		 back.m_Local.m_Rotation[2] == 0.5f)
	);

	CHECK((!back.m_IsVisible && back.m_ModelInstance == 3 && back.m_SourceNode == NO_LINK));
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
		const std::filesystem::perms writeBits = std::filesystem::perms::owner_write |
			std::filesystem::perms::group_write | std::filesystem::perms::others_write;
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

		for (const std::filesystem::directory_entry& entry :
			 std::filesystem::directory_iterator(folder))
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

	u32 CountEntries(const std::filesystem::path& folder)
	{
		u32 count = 0;

		for (const std::filesystem::directory_entry& entry :
			 std::filesystem::directory_iterator(folder))
		{
			static_cast<void>(entry);
			++count;
		}

		return count;
	}
} // namespace

TEST_CASE("SceneFilesReportErrorsWithoutAnErrorPointerAndSaveAtomically")
{
	SceneRegistry registry;
	REQUIRE(registry.m_IsReady);
	SceneTables scene;
	CreateNode(scene, { .m_Name = "keep" });
	// A null error pointer is allowed: a failure path that writes through it crashes here.
	CHECK(!LoadSceneFile(scene, registry.m_Registry, "no_such_scene_file.json", nullptr));
	CHECK(!SaveSceneFile(scene, registry.m_Registry, "no_such_scene_folder/scene.json", nullptr));
	std::string error;
	CHECK(!LoadSceneFile(scene, registry.m_Registry, "no_such_scene_file.json", &error));
	CHECK(!error.empty());

	// The save goes through a temporary file: when it cannot finish, the old scene file stays as it was.
	const char* const folder = "scene_tests_atomic";
	const char* const path = "scene_tests_atomic/scene.json";
	SetSaveBlocked(path, false); // a run that stopped half way may have left it blocked
	std::filesystem::remove_all(folder);
	std::filesystem::create_directories(folder);
	REQUIRE(SaveSceneFile(scene, registry.m_Registry, path, &error));
	std::string saved;
	{
		std::FILE* file = std::fopen(path, "rb");
		REQUIRE(file != nullptr);
		char buffer[4096];
		size_t count = 0;

		while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
		{
			saved.append(buffer, count);
		}

		std::fclose(file);
	}
	CreateNode(scene, { .m_Name = "second" });

	if (!CanBlockSaves())
	{
		std::filesystem::remove_all(folder);

		return;
	}

	SetSaveBlocked(path, true);
	CHECK(!SaveSceneFile(scene, registry.m_Registry, path, &error));
	std::string after;
	{
		std::FILE* file = std::fopen(path, "rb");
		REQUIRE(file != nullptr);
		char buffer[4096];
		size_t count = 0;

		while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
		{
			after.append(buffer, count);
		}

		std::fclose(file);
	}
	CHECK(after == saved);
	SetSaveBlocked(path, false);
	RemoveTemporaryFiles(folder);

	REQUIRE(SaveSceneFile(scene, registry.m_Registry, path, &error));
	CHECK(CountEntries(folder) == 1);
	std::filesystem::remove_all(folder);
}

// ------------------------------------------------------------------------------------------------ history
TEST_CASE("RenameReparentAndTransformEditsUndoAndRedo")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	const NodeHandle b = CreateNode(scene, { .m_Name = "b" });
	CHECK(EditRename(scene, history, a, "alpha"));
	CHECK(!EditRename(scene, history, a, "alpha")); // same name: nothing recorded
	CHECK(EditReparent(scene, history, b, a) == SceneResult::OK);
	LocalTransformComponent moved;
	moved.m_Position[0] = 5.0f;
	CHECK(EditSetLocal(scene, history, b, moved));
	CHECK(EditSetVisible(scene, history, b, false));
	CHECK(undo::StepCount(history.m_Undo) == 5);

	NodeRecord record;
	CHECK(UndoEdit(scene, history)); // visibility
	GetNodeRecord(scene, b, record);
	CHECK(record.m_IsVisible);
	CHECK(UndoEdit(scene, history)); // local
	GetNodeRecord(scene, b, record);
	CHECK(record.m_Local.m_Position[0] == 0.0f);
	CHECK(UndoEdit(scene, history)); // reparent
	CHECK(ParentOf(scene, b).m_Generation == 0);
	CHECK(UndoEdit(scene, history)); // rename
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Name == "a");
	CHECK(!UndoEdit(scene, history));
	CHECK(CanRedo(history));

	CHECK(RedoEdit(scene, history));
	CHECK(RedoEdit(scene, history));
	CHECK(ParentOf(scene, b) == a);
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Name == "alpha");

	// A new edit drops the redo tail.
	CHECK(EditRename(scene, history, b, "beta"));
	CHECK(!CanRedo(history));
	CHECK(CheckInvariants(scene).m_IsValid);
}

TEST_CASE("GroupedEditsUndoAsOneStep")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	const NodeHandle b = CreateNode(scene, { .m_Name = "b" });
	const NodeHandle c = CreateNode(scene, { .m_Name = "c" });
	BeginHistoryGroup(history);
	EditReparent(scene, history, b, a);
	EditReparent(scene, history, c, a);
	EditRename(scene, history, a, "group");
	EndHistoryGroup(scene, history);
	CHECK(EditRename(scene, history, c, "outside"));
	CHECK(UndoEdit(scene, history)); // the lone rename
	CHECK(UndoEdit(scene, history)); // the whole group
	CHECK((ParentOf(scene, b).m_Generation == 0 && ParentOf(scene, c).m_Generation == 0));
	NodeRecord record;
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Name == "a");
	CHECK(RedoEdit(scene, history));
	CHECK((ParentOf(scene, b) == a && ParentOf(scene, c) == a));
}

TEST_CASE("SceneEditsKeepTheOldBranchAndJumpBetweenBranches")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	CHECK(EditRename(scene, history, a, "first")); // step 1
	CHECK(UndoEdit(scene, history));
	CHECK(EditRename(scene, history, a, "second")); // step 2, a branch beside step 1
	CHECK(undo::StepCount(history.m_Undo) == 3);
	CHECK(!CanRedo(history));
	CHECK(JumpToHistoryStep(scene, history, 1)); // across the branch point: undo 2, redo 1
	NodeRecord record;
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Name == "first");
	CHECK(JumpToHistoryStep(scene, history, 2));
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Name == "second");
	CHECK(!JumpToHistoryStep(scene, history, 99));
}

TEST_CASE("ContinuedSceneEditsMakeOneStepAndAFreshEditStartsAnother")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	LocalTransformComponent local;
	local.m_Position[0] = 1.0f;
	CHECK(EditSetLocal(scene, history, a, local)); // the first frame of a drag
	local.m_Position[0] = 2.0f;
	CHECK(EditSetLocal(scene, history, a, local, true));
	local.m_Position[0] = 3.0f;
	CHECK(EditSetLocal(scene, history, a, local, true));
	CHECK(undo::StepCount(history.m_Undo) == 2);
	local.m_Position[0] = 4.0f;
	CHECK(EditSetLocal(scene, history, a, local)); // not a continuation: a new step
	CHECK(undo::StepCount(history.m_Undo) == 3);
	CHECK(UndoEdit(scene, history));
	NodeRecord record;
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Local.m_Position[0] == 3.0f);
	CHECK(UndoEdit(scene, history));
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Local.m_Position[0] == 0.0f); // the whole drag undone at once
	CHECK(EditRename(scene, history, a, "typed"));
	CHECK(EditRename(scene, history, a, "typed text", true));
	CHECK(UndoEdit(scene, history));
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Name == "a");
}

TEST_CASE("ClearHistoryMakesTheCurrentSceneTheRoot")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	CHECK(EditSetVisible(scene, history, a, false));
	ClearHistory(scene, history);
	CHECK((!CanUndo(history) && !CanRedo(history) && undo::StepCount(history.m_Undo) == 1));
	NodeRecord record;
	GetNodeRecord(scene, a, record);
	CHECK(!record.m_IsVisible); // the data stays as it is
}

TEST_CASE("SceneHistoryPrunesTheOldestStepsPastTheLimit")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	undo::SetStepLimit(history.m_Undo, 5);

	for (u32 i = 1; i <= 20; ++i)
	{
		CHECK(EditRename(scene, history, a, "name" + std::to_string(i)));
	}

	CHECK(undo::StepCount(history.m_Undo) == 6); // the root and the five newest edits
	u32 undone = 0;

	while (UndoEdit(scene, history))
	{
		++undone;
	}

	CHECK(undone == 5);
	NodeRecord record;
	GetNodeRecord(scene, a, record);
	CHECK(record.m_Name == "name15"); // the state the pruned root stands for
}

TEST_CASE("RefusedReparentRecordsNothing")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	const NodeHandle b = CreateNode(scene, { .m_Parent = a, .m_Name = "b" });
	CHECK(EditReparent(scene, history, a, b) == SceneResult::CYCLE);
	CHECK(EditReparent(scene, history, b, a) == SceneResult::OK); // already there
	CHECK(undo::StepCount(history.m_Undo) == 1);
}

// A correctly sized REPARENT whose parent would make a cycle is refused by ApplySceneChange half way through a step. The
// valid change applied before it is rolled back: Undo and Redo return APPLY_FAILED, assert nothing, and leave the scene
// and the history position exactly as they were.
TEST_CASE("FailedSceneStepIsRolledBackAndLeavesTheStateUnchanged")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	const NodeHandle b = CreateNode(scene, { .m_Parent = a, .m_Name = "b" });
	const NodeHandle c = CreateNode(scene, { .m_Name = "c" });
	LocalTransformComponent before;
	LocalTransformComponent after;
	after.m_Position[0] = 5.0f;
	SetLocal(scene, c, after);

	const auto bytesOf = [](const auto& value)
	{
		std::vector<u8> bytes(sizeof(value));
		std::memcpy(bytes.data(), &value, sizeof(value));

		return bytes;
	};

	const auto record =
		[&](undo::ChangeDesc desc, const std::vector<u8>& oldBytes, const std::vector<u8>& newBytes)
	{
		desc.m_Domain = &SCENE_CHANGES;
		undo::RecordChange(history.m_Undo, desc, oldBytes, newBytes);
	};

	// One step: a reparent of `a` under its own child `b` (cycle, on REVERT and on APPLY), then a valid SET_LOCAL.
	// Reverting runs the SET_LOCAL first (newest first), so the failing reparent comes after an applied change.
	undo::BeginStep(history.m_Undo, "Corrupt");
	record
	(
		{ .m_Op = static_cast<u16>(SceneChangeOp::REPARENT),
		  .m_TargetIndex = a.m_Index,
		  .m_TargetGeneration = a.m_Generation },
		bytesOf(b),
		bytesOf(b)
	);

	record
	(
		{ .m_Op = static_cast<u16>(SceneChangeOp::SET_LOCAL),
		  .m_TargetIndex = c.m_Index,
		  .m_TargetGeneration = c.m_Generation },
		bytesOf(before),
		bytesOf(after)
	);

	undo::EndStep(history.m_Undo);
	REQUIRE(undo::StepCount(history.m_Undo) == 2);

	const undo::DomainBinding bindings[] =
	{
		{ .m_Domain = &SCENE_CHANGES,
			.m_Context = &scene },
	};

	const auto localOfC = [&]
	{
		NodeRecord node;
		REQUIRE(GetNodeRecord(scene, c, node));

		return node.m_Local.m_Position[0];
	};

	// Undo: SET_LOCAL reverts (x -> 0), then the reparent fails; the x is put back.
	CHECK(undo::Undo(history.m_Undo, bindings) == undo::UndoError::APPLY_FAILED);
	CHECK(localOfC() == 5.0f);
	CHECK(ParentOf(scene, a).m_Index == NodeHandle{}.m_Index);
	CHECK(ParentOf(scene, b).m_Index == a.m_Index);

	CHECK(history.m_Undo.m_Current == 1);

	// Redo: a second step whose SET_LOCAL applies and whose reparent then fails (APPLY side); its REVERT side is valid.
	const auto recordStep =
		[&](SceneHistory& target, const char* label, NodeHandle oldParent, NodeHandle newParent)
	{
		undo::BeginStep(target.m_Undo, label);
		undo::RecordChange
		(
			target.m_Undo,
			{ .m_Domain = &SCENE_CHANGES,
			  .m_Op = static_cast<u16>(SceneChangeOp::SET_LOCAL),
			  .m_TargetIndex = c.m_Index,
			  .m_TargetGeneration = c.m_Generation },
			bytesOf(before),
			bytesOf(after)
		);

		undo::RecordChange
		(
			target.m_Undo,
			{ .m_Domain = &SCENE_CHANGES,
			  .m_Op = static_cast<u16>(SceneChangeOp::REPARENT),
			  .m_TargetIndex = a.m_Index,
			  .m_TargetGeneration = a.m_Generation },
			bytesOf(oldParent),
			bytesOf(newParent)
		);

		undo::EndStep(target.m_Undo);
	};

	SceneHistory redoHistory;
	recordStep(redoHistory, "CyclicRedo", NodeHandle{}, b);
	const undo::DomainBinding redoBindings[] =
	{ { .m_Domain = &SCENE_CHANGES,
												   .m_Context = &scene } };

	REQUIRE(undo::Undo(redoHistory.m_Undo, redoBindings) == undo::UndoError::NONE);
	CHECK(localOfC() == 0.0f);
	CHECK(undo::Redo(redoHistory.m_Undo, redoBindings) == undo::UndoError::APPLY_FAILED);
	CHECK(localOfC() == 0.0f); // the SET_LOCAL that did apply was reverted again
	CHECK(ParentOf(scene, a).m_Index == NodeHandle{}.m_Index);
	CHECK(redoHistory.m_Undo.m_Current == 0);
}

// ------------------------------------------------------------------------------------------------ model links
TEST_CASE("DecomposeAffineInvertsTheLocalMatrix")
{
	Random random;

	for (u32 i = 0; i < 200; ++i)
	{
		const LocalTransformComponent local = RandomLocal(random);
		LocalTransformComponent back;
		render::DecomposeAffine(LocalMatrix(local), back.m_Position, back.m_Rotation, back.m_Scale);
		REQUIRE(NearlyEqual(LocalMatrix(back), LocalMatrix(local)));
	}
}

TEST_CASE("GltfNodesFillTheSceneAndMatchTheImportedWorlds")
{
	render::ModelAsset model;
	REQUIRE(ImportHierarchy(model));
	REQUIRE(model.m_Nodes.size() == 3);
	CHECK((model.m_Nodes[1].m_Parent == 0 && model.m_Nodes[0].m_Parent == render::NO_INDEX));
	CHECK(model.m_Nodes[1].m_Name == "child");

	SceneTables scene;
	std::vector<NodeHandle> handles;
	CHECK(FillSceneFromModel(scene, model, &handles) == 3);
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	UpdateTransforms(scene, jobs);
	CHECK(CheckInvariants(scene).m_IsValid);
	REQUIRE(model.m_Instances.size() == 2);

	for (const render::ModelInstance& instance : model.m_Instances)
	{
		const NodeHandle node = handles[instance.m_Node];
		CHECK(NearlyEqual(WorldOf(scene, node), instance.m_WorldFromLocal));
	}

	NodeRecord record;
	GetNodeRecord(scene, handles[2], record);
	CHECK((
		record.m_Name == "spinner" && record.m_SourceNode == 2 && record.m_ModelInstance == NO_LINK
	));

	CHECK(std::fabs(record.m_Local.m_Rotation[1] - 0.7071068f) < MATRIX_TOLERANCE);
}

TEST_CASE("ModelNodesPastTheDepthLimitAreLeftOutWithTheirDescendantsOnly")
{
	// A chain two nodes longer than the scene allows, then a root of its own with one child.
	constexpr u32 CHAIN_LENGTH = MAX_HIERARCHY_DEPTH + 2;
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
	model.m_Instances[0].m_Node = MAX_HIERARCHY_DEPTH;
	model.m_Instances[1].m_Node = MAX_HIERARCHY_DEPTH;

	SceneTables scene;
	std::vector<NodeHandle> handles;
	CHECK(FillSceneFromModel(scene, model, &handles) == MAX_HIERARCHY_DEPTH + 2);
	CHECK(handles[MAX_HIERARCHY_DEPTH - 1].m_Generation != 0);
	CHECK(handles[MAX_HIERARCHY_DEPTH].m_Generation == 0);
	CHECK(handles[MAX_HIERARCHY_DEPTH + 1].m_Generation == 0);
	REQUIRE(handles[LATER_ROOT].m_Generation != 0);
	CHECK(ParentOf(scene, handles[LATER_CHILD]) == handles[LATER_ROOT]);
	u32 rootCount = 0;

	for (const u32 parent : scene.m_Parents)
	{
		rootCount += parent == NO_ROW ? 1u : 0u;
	}

	CHECK(rootCount == 2);
}

TEST_CASE("BuiltInModelsBecomeARootWithOneNodePerInstance")
{
	const render::ModelAsset model = render::MakeMaterialGridModel(3, 2);
	SceneTables scene;
	CHECK(FillSceneFromModel(scene, model) == 1 + model.m_Instances.size());
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	UpdateTransforms(scene, jobs);
	std::vector<core::Affine> worlds;
	std::vector<u8> shown;
	ExportInstanceWorlds(scene, static_cast<u32>(model.m_Instances.size()), worlds, shown);

	for (size_t i = 0; i < model.m_Instances.size(); ++i)
	{
		CHECK(shown[i] == 1);
		CHECK(NearlyEqual(worlds[i], model.m_Instances[i].m_WorldFromLocal));
	}
}

TEST_CASE("ExtractionAddsMovesAndRemovesInstanceRows")
{
	render::ModelAsset model;
	REQUIRE(ImportHierarchy(model));
	render::MeshTable meshes = render::CreateMeshTable(16);
	render::MaterialTable materials = render::CreateMaterialTable(16);
	std::vector<render::MeshHandle> primitiveMeshes;

	for (const render::ModelPrimitive& primitive : model.m_Primitives)
	{
		primitiveMeshes.push_back(render::AddMesh(meshes, primitive.m_Mesh));
	}

	const render::MaterialHandle material = render::AddMaterial(materials, {});
	const ModelBinding binding =
	{ .m_Model = &model,
								   .m_PrimitiveMeshes = primitiveMeshes,
								   .m_DefaultMaterial = material };

	render::InstanceTable instances;

	SceneTables scene;
	std::vector<NodeHandle> handles;
	FillSceneFromModel(scene, model, &handles);
	jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
	UpdateTransforms(scene, jobs);
	ExtractStats stats = ExtractToInstances(scene, binding, instances, meshes);
	CHECK((stats.m_Added == 2 && stats.m_Updated == 0 && stats.m_Removed == 0));
	CHECK(render::LiveInstanceCount(instances) == 2);

	// Idle frame: nothing happens.
	UpdateTransforms(scene, jobs);
	stats = ExtractToInstances(scene, binding, instances, meshes);
	CHECK((stats.m_Added == 0 && stats.m_Updated == 0 && stats.m_Removed == 0));
	const u32 childRow = RowOf(scene, handles[1]);
	const u32 childLink = scene.m_ModelInstances[childRow];
	scene.m_ModelInstances[childRow] = NO_LINK;
	stats = ExtractToInstances(scene, binding, instances, meshes);
	CHECK(stats.m_Removed == 1);
	CHECK(render::LiveInstanceCount(instances) == 1);
	scene.m_ModelInstances[childRow] = childLink;
	stats = ExtractToInstances(scene, binding, instances, meshes);
	CHECK(stats.m_Added == 1);
	CHECK(render::LiveInstanceCount(instances) == 2);

	// Moving the parent moves both instances (the child follows).
	LocalTransformComponent moved = {};
	moved.m_Position[0] = 10.0f;
	SetLocal(scene, handles[0], moved);
	UpdateTransforms(scene, jobs);
	stats = ExtractToInstances(scene, binding, instances, meshes);
	CHECK(stats.m_Updated == 2);
	const u32 parentRow = scene.m_Runtime.m_RenderRows[RowOf(scene, handles[0])];
	REQUIRE(parentRow != NO_LINK);
	CHECK(instances.m_WorldFromLocal[parentRow].m_Values[3] == 10.0f);
	// The moved rows went through the batch scratch of the scene: it holds their capacity and is empty again.
	CHECK(scene.m_Runtime.m_MovedWorlds.capacity() >= 2);
	CHECK(scene.m_Runtime.m_MovedRenderRows.empty());

	// Hiding the parent hides the child too: both rows go back; showing adds them again.
	SetVisible(scene, handles[0], false);
	UpdateTransforms(scene, jobs);
	stats = ExtractToInstances(scene, binding, instances, meshes);
	CHECK((stats.m_Removed == 2 && render::LiveInstanceCount(instances) == 0));
	SetVisible(scene, handles[0], true);
	UpdateTransforms(scene, jobs);
	stats = ExtractToInstances(scene, binding, instances, meshes);
	CHECK((stats.m_Added == 2 && render::LiveInstanceCount(instances) == 2));

	// Destroying a node releases its row at the next extraction.
	DestroyNode(scene, handles[1]);
	UpdateTransforms(scene, jobs);
	stats = ExtractToInstances(scene, binding, instances, meshes);
	CHECK((stats.m_Removed == 1 && render::LiveInstanceCount(instances) == 1));
	render::DestroyMaterialTable(materials);
	render::DestroyMeshTable(meshes);
}

// A history file with a valid checksum but a truncated reparent payload is refused when it is read, so no undo can reach
// ApplySceneChange half way through a step.
TEST_CASE("UndoFileWithATruncatedReparentPayloadIsRefusedOnLoad")
{
	SceneTables scene;
	SceneHistory history;
	const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
	const NodeHandle b = CreateNode(scene, { .m_Name = "b" });
	REQUIRE(EditReparent(scene, history, b, a) == SceneResult::OK);

	// One step with a good reparent, then a reparent whose bytes are shorter than a NodeHandle.
	const u8 truncated[3] = { 1, 2, 3 };
	undo::ChangeDesc desc;
	desc.m_Domain = &SCENE_CHANGES;
	desc.m_Op = static_cast<u16>(SceneChangeOp::REPARENT);
	desc.m_TargetIndex = b.m_Index;
	desc.m_TargetGeneration = b.m_Generation;
	undo::BeginStep(history.m_Undo, "Corrupt");
	undo::RecordChange(history.m_Undo, desc, truncated, std::span<const u8>(truncated, 2));
	undo::EndStep(history.m_Undo);

	const undo::ChangeDomain* const domains[] = { &SCENE_CHANGES };
	const undo::UndoFileContext context = { .m_Domains = domains, .m_DocumentHash = 7 };
	std::vector<u8> bytes;
	REQUIRE(undo::WriteHistory(history.m_Undo, context, bytes) == undo::UndoFileStatus::OK);

	undo::UndoHistory loaded = undo::CreateHistory();
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::MALFORMED);
	CHECK(undo::StepCount(loaded) == 1); // untouched: only the root

	// A well formed reparent still loads and undoes.
	SceneTables cleanScene;
	SceneHistory cleanHistory;
	const NodeHandle p = CreateNode(cleanScene, { .m_Name = "p" });
	const NodeHandle c = CreateNode(cleanScene, { .m_Name = "c" });
	REQUIRE(EditReparent(cleanScene, cleanHistory, c, p) == SceneResult::OK);
	REQUIRE(undo::WriteHistory(cleanHistory.m_Undo, context, bytes) == undo::UndoFileStatus::OK);
	CHECK(undo::ReadHistory(bytes, context, loaded) == undo::UndoFileStatus::OK);
	CHECK(undo::StepCount(loaded) == 2);
}
