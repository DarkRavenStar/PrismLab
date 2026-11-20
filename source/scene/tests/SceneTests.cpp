// source/scene/tests/SceneTests.cpp
// Host-free tests of the scene tables: hierarchy invariants under random edits, handles, propagation against a serial reference
// (inline, 4 workers, serial path), incremental updates, JSON round trip through reflection, undo / redo, glTF fill and renderer
// extraction.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <jobs/JobSystem.h>
#include <render/GltfImport.h>
#include <render/ModelAsset.h>
#include <scene/ModelScene.h>
#include <scene/Scene.h>
#include <scene/SceneHistory.h>
#include <scene/SceneJson.h>
#include <test/TestFramework.h>

#include <reflect/Json.h>
#include <reflect/Registry.h>

using namespace scene;

namespace
{
// prismlab_scene_tests runs every test on the DOD backend, prismlab_scene_tests_entities (CMake) on the entity store mirror: every scene of
// this file comes from here, so both executables run the same checks against the same reference.
#if defined(SCENE_TESTS_BACKEND_ENTITIES)
constexpr SceneBackend TEST_BACKEND = SceneBackend::ENTITIES;
#else
constexpr SceneBackend TEST_BACKEND = SceneBackend::DOD;
#endif

SceneTables NewTestScene()
{
    SceneTables scene;
    SetSceneBackend(scene, TEST_BACKEND);
    return scene;
}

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
    const core::Vec3 axis = core::Normalize({ random.Unit() + 0.1f, random.Unit(), random.Unit() });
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
        if (std::fabs(a.m_Values[i] - b.m_Values[i]) > MATRIX_TOLERANCE)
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
}  // namespace

// ------------------------------------------------------------------------------------------------ structure
TEST_CASE(RandomScenesKeepTheHierarchyInvariants)
{
    Random random;
    SceneTables scene = NewTestScene();
    std::vector<NodeHandle> nodes = BuildRandomScene(scene, random, 500);
    FlushStructure(scene);
    SceneCheck check = CheckInvariants(scene);
    TEST_CHECK_MESSAGE(check.m_IsValid, check.m_Message.c_str());
    TEST_CHECK(NodeCount(scene) == 500);

    u32 okCount = 0;
    for (u32 step = 0; step < 300; ++step)
    {
        const NodeHandle child = nodes[random.Below(static_cast<u32>(nodes.size()))];
        const NodeHandle parent = random.Below(8) == 0 ? NodeHandle{} : nodes[random.Below(static_cast<u32>(nodes.size()))];
        okCount += SetParent(scene, child, parent) == SceneResult::OK ? 1 : 0;
        if (step % 25 == 0)
        {
            DestroyNode(scene, nodes[random.Below(static_cast<u32>(nodes.size()))]);
        }
        FlushStructure(scene);
        check = CheckInvariants(scene);
        TEST_REQUIRE(check.m_IsValid);
    }
    TEST_CHECK(okCount > 100);

    // Handles of surviving nodes still find their rows; dead ones are stale.
    u32 aliveCount = 0;
    for (NodeHandle node : nodes)
    {
        if (IsAlive(scene, node))
        {
            ++aliveCount;
            TEST_CHECK(HandleAt(scene, RowOf(scene, node)) == node);
        }
        else
        {
            TEST_CHECK(RowOf(scene, node) == NO_ROW);
        }
    }
    TEST_CHECK(aliveCount == NodeCount(scene));
}

TEST_CASE(SetParentRefusesSelfCycleStaleAndTooDeep)
{
    SceneTables scene = NewTestScene();
    const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
    const NodeHandle b = CreateNode(scene, { .m_Parent = a, .m_Name = "b" });
    const NodeHandle c = CreateNode(scene, { .m_Parent = b, .m_Name = "c" });
    TEST_CHECK(SetParent(scene, a, a) == SceneResult::SELF_PARENT);
    TEST_CHECK(SetParent(scene, a, c) == SceneResult::CYCLE);
    TEST_CHECK(SetParent(scene, a, b) == SceneResult::CYCLE);
    TEST_CHECK(SetParent(scene, c, a) == SceneResult::OK);
    TEST_CHECK(ParentOf(scene, c) == a);
    DestroyNode(scene, b);
    TEST_CHECK(SetParent(scene, b, a) == SceneResult::STALE_HANDLE);
    TEST_CHECK(SetParent(scene, c, b) == SceneResult::STALE_HANDLE);
    TEST_CHECK(!CreateNode(scene, { .m_Parent = b }).m_Generation);  // stale parent -> null handle

    // A chain as deep as allowed; one more level is refused, by Create and by SetParent.
    SceneTables chain = NewTestScene();
    NodeHandle tip = CreateNode(chain, { .m_Name = "0" });
    for (u32 depth = 1; depth < MAX_HIERARCHY_DEPTH; ++depth)
    {
        tip = CreateNode(chain, { .m_Parent = tip });
        TEST_REQUIRE(tip.m_Generation != 0);
    }
    TEST_CHECK(CreateNode(chain, { .m_Parent = tip }).m_Generation == 0);
    const NodeHandle loose = CreateNode(chain, { .m_Name = "loose" });
    TEST_CHECK(SetParent(chain, loose, tip) == SceneResult::TOO_DEEP);
}

TEST_CASE(HandlesGoStaleOnDestroyAndSlotsAreReused)
{
    SceneTables scene = NewTestScene();
    const NodeHandle first = CreateNode(scene, { .m_Name = "first" });
    const NodeHandle child = CreateNode(scene, { .m_Parent = first, .m_Name = "child" });
    DestroyNode(scene, first);
    TEST_CHECK(!IsAlive(scene, first));
    TEST_CHECK(!IsAlive(scene, child));  // the subtree goes with it
    TEST_CHECK(NodeCount(scene) == 0);
    const NodeHandle again = CreateNode(scene, { .m_Name = "again" });
    TEST_CHECK(IsAlive(scene, again));
    TEST_CHECK(!IsAlive(scene, first));  // the slot was reused with a newer generation
    TEST_CHECK(again.m_Index == first.m_Index || again.m_Index == child.m_Index);
    TEST_CHECK(again.m_Generation > 1);
}

// ------------------------------------------------------------------------------------------------ propagation
TEST_CASE(PropagationMatchesTheSerialReferenceInlineAndWithWorkers)
{
    Random random;
    SceneTables scene = NewTestScene();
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
    TEST_CHECK(AllWorldsMatchReference(scene));
    const u64 inlineChecksum = SceneChecksum(scene);
    TEST_CHECK(LevelCount(scene) > 2);

    jobs::JobSystem workers({ .m_WorkerThreadCount = WORKER_THREADS });
    MarkAllDirty(scene);
    UpdateTransforms(scene, workers);
    TEST_CHECK(AllWorldsMatchReference(scene));
    TEST_CHECK(SceneChecksum(scene) == inlineChecksum);

    MarkAllDirty(scene);
    UpdateTransformsSerial(scene);
    TEST_CHECK(SceneChecksum(scene) == inlineChecksum);
}

TEST_CASE(OnlyTheSubtreeOfAnEditedNodeIsRecomputed)
{
    Random random;
    SceneTables scene = NewTestScene();
    const std::vector<NodeHandle> nodes = BuildRandomScene(scene, random, 2000);
    jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
    UpdateTransforms(scene, jobs);

    UpdateTransforms(scene, jobs);  // nothing dirty: all changed flags clear
    for (u8 flag : scene.m_Runtime.m_WorldChanged)
    {
        TEST_REQUIRE(flag == 0);
    }

    const NodeHandle edited = nodes[random.Below(2000)];
    SetLocal(scene, edited, RandomLocal(random));
    UpdateTransforms(scene, jobs);
    TEST_CHECK(AllWorldsMatchReference(scene));
    const u32 editedRow = RowOf(scene, edited);
    for (u32 row = 0; row < scene.m_Parents.size(); ++row)
    {
        bool isInSubtree = false;
        for (u32 up = row; up != NO_ROW; up = scene.m_Parents[up])
        {
            isInSubtree = isInSubtree || up == editedRow;
        }
        TEST_REQUIRE((scene.m_Runtime.m_WorldChanged[row] != 0) == isInSubtree);
    }

    // Reparenting moves the child and its subtree; the result still matches the reference.
    const NodeHandle other = nodes[random.Below(2000)];
    if (SetParent(scene, edited, other) == SceneResult::OK)
    {
        UpdateTransforms(scene, jobs);
        TEST_CHECK(AllWorldsMatchReference(scene));
    }
}

TEST_CASE(VisibilityIncludesAncestors)
{
    SceneTables scene = NewTestScene();
    const NodeHandle parent = CreateNode(scene, { .m_Name = "parent" });
    const NodeHandle child = CreateNode(scene, { .m_Parent = parent, .m_Name = "child" });
    jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
    UpdateTransforms(scene, jobs);
    TEST_CHECK(scene.m_Runtime.m_IsShown[RowOf(scene, child)] == 1);
    SetVisible(scene, parent, false);
    UpdateTransforms(scene, jobs);
    TEST_CHECK(scene.m_Runtime.m_IsShown[RowOf(scene, child)] == 0);
    TEST_CHECK(scene.m_Runtime.m_IsShown[RowOf(scene, parent)] == 0);
    SetVisible(scene, parent, true);
    UpdateTransforms(scene, jobs);
    TEST_CHECK(scene.m_Runtime.m_IsShown[RowOf(scene, child)] == 1);
}

TEST_CASE(SelectionFollowsRowsThroughReorders)
{
    Random random;
    SceneTables scene = NewTestScene();
    const std::vector<NodeHandle> nodes = BuildRandomScene(scene, random, 200);
    SetSelected(scene, nodes[3], true);
    SetSelected(scene, nodes[150], true);
    TEST_CHECK(SelectionCount(scene) == 2);
    FlushStructure(scene);  // sorts by depth: rows move
    std::vector<NodeHandle> selected;
    CollectSelection(scene, selected);
    TEST_REQUIRE(selected.size() == 2);
    TEST_CHECK((selected[0] == nodes[3] && selected[1] == nodes[150]) || (selected[0] == nodes[150] && selected[1] == nodes[3]));
    TEST_CHECK(IsSelected(scene, nodes[3]));
    ClearSelection(scene);
    TEST_CHECK(SelectionCount(scene) == 0);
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
}  // namespace

TEST_CASE(SceneTypesAreReflected)
{
    SceneRegistry registry;
    TEST_CHECK_MESSAGE(registry.m_IsReady, registry.m_Errors.c_str());
    const reflect::TypeInfo* tables = SceneTablesType(registry.m_Registry);
    const reflect::TypeInfo* record = NodeRecordType(registry.m_Registry);
    TEST_REQUIRE(tables != nullptr && record != nullptr);
    TEST_CHECK(reflect::FindField(*tables, "m_Parents") != nullptr);
    TEST_CHECK(reflect::FindField(*tables, "m_Locals") != nullptr);
    TEST_CHECK(reflect::FindField(*tables, "m_Runtime") == nullptr);  // runtime state is skipped
    TEST_CHECK(reflect::FindField(*record, "m_Local") != nullptr);
    TEST_CHECK(reflect::FindType(registry.m_Registry, "scene::LocalTransformComponent") != nullptr);
}

TEST_CASE(SceneRoundTripsThroughReflectedJson)
{
    SceneRegistry registry;
    TEST_REQUIRE(registry.m_IsReady);
    Random random;
    SceneTables scene = NewTestScene();
    std::vector<NodeHandle> nodes = BuildRandomScene(scene, random, 1000);
    SetVisible(scene, nodes[7], false);
    SetName(scene, nodes[8], "quote \" and \\ and \n newline");
    jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
    UpdateTransforms(scene, jobs);
    const u64 checksum = SceneChecksum(scene);

    const std::string text = SceneToJson(scene, registry.m_Registry);
    TEST_REQUIRE(!text.empty());
    SceneTables loaded = NewTestScene();
    const SceneCheck result = SceneFromJson(loaded, text, registry.m_Registry);
    TEST_CHECK_MESSAGE(result.m_IsValid, result.m_Message.c_str());
    UpdateTransforms(loaded, jobs);
    TEST_CHECK(NodeCount(loaded) == 1000);
    TEST_CHECK(loaded.m_Names == scene.m_Names);
    TEST_CHECK(loaded.m_Parents == scene.m_Parents);
    TEST_CHECK(loaded.m_IsVisible == scene.m_IsVisible);
    TEST_CHECK(SceneChecksum(loaded) == checksum);  // names, parents and the recomputed world matrices, bit for bit
    TEST_CHECK(CheckInvariants(loaded).m_IsValid);
    TEST_CHECK(SceneToJson(loaded, registry.m_Registry) == text);

    // Loading into a scene that already has nodes: its old handles go stale.
    const NodeHandle oldHandle = nodes[0];
    TEST_CHECK(SceneFromJson(scene, text, registry.m_Registry).m_IsValid);
    TEST_CHECK(!IsAlive(scene, oldHandle) || RowOf(scene, oldHandle) == NO_ROW || scene.m_Runtime.m_SlotGenerations[oldHandle.m_Index] != oldHandle.m_Generation);
}

// The layout guard of the save file: the file records the layout hash of LocalTransformComponent; another hash loads by field
// name (migration) and says so, the same hash and an old file without one (0) load silently.
TEST_CASE(SceneFileRecordsItsTransformLayout)
{
    SceneRegistry registry;
    TEST_REQUIRE(registry.m_IsReady);
    SceneTables scene = NewTestScene();
    CreateNode(scene, { .m_Name = "a" });
    const std::string text = SceneToJson(scene, registry.m_Registry);
    const u64 layout = reflect::LayoutHashOf(*reflect::FindType(registry.m_Registry, "scene::LocalTransformComponent"));
    TEST_CHECK(scene.m_LocalsLayoutHash == layout);
    const std::string written = "\"m_LocalsLayoutHash\":" + std::to_string(layout);
    TEST_REQUIRE(text.find(written) != std::string::npos);

    SceneTables same = NewTestScene();
    const SceneCheck sameResult = SceneFromJson(same, text, registry.m_Registry);
    TEST_CHECK(sameResult.m_IsValid && sameResult.m_Message.empty());

    std::string changed = text;
    changed.replace(changed.find(written), written.size(), "\"m_LocalsLayoutHash\":12345");
    SceneTables migrated = NewTestScene();
    const SceneCheck changedResult = SceneFromJson(migrated, changed, registry.m_Registry);
    TEST_CHECK(changedResult.m_IsValid);
    TEST_CHECK(changedResult.m_Message.find("migrated") != std::string::npos);
    TEST_CHECK(NodeCount(migrated) == 1);
    TEST_CHECK(migrated.m_LocalsLayoutHash == layout);  // the scene now holds this build's layout

    std::string old = text;
    old.replace(old.find(written), written.size(), "\"m_LocalsLayoutHash\":0");
    SceneTables oldFile = NewTestScene();
    const SceneCheck oldResult = SceneFromJson(oldFile, old, registry.m_Registry);
    TEST_CHECK(oldResult.m_IsValid && oldResult.m_Message.empty());
}

TEST_CASE(BadSceneFilesAreRefusedAndLeaveTheSceneAlone)
{
    SceneRegistry registry;
    TEST_REQUIRE(registry.m_IsReady);
    SceneTables scene = NewTestScene();
    const NodeHandle keep = CreateNode(scene, { .m_Name = "keep" });
    const char* const badFiles[] = {
        "{ \"m_Names\": [ \"a\" ], \"m_Parents\": [ 0 ] ",  // truncated
        "{ \"m_FileVersion\": 99 }",  // unknown version
        "{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\", \"b\" ], \"m_Parents\": [ 4294967295 ] }",  // columns differ in length
        "{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\" ], \"m_Parents\": [ 0 ], \"m_Locals\": [ {} ], \"m_IsVisible\": [ 1 ], "
        "\"m_ModelInstances\": [ 4294967295 ], \"m_SourceNodes\": [ 4294967295 ] }",  // its own parent
        "{ \"m_FileVersion\": 1, \"m_Names\": [ \"a\", \"b\" ], \"m_Parents\": [ 1, 0 ], \"m_Locals\": [ {}, {} ], \"m_IsVisible\": [ 1, 1 ], "
        "\"m_ModelInstances\": [ 4294967295, 4294967295 ], \"m_SourceNodes\": [ 4294967295, 4294967295 ] }",  // a cycle
    };
    for (const char* text : badFiles)
    {
        const SceneCheck result = SceneFromJson(scene, text, registry.m_Registry);
        TEST_CHECK_MESSAGE(!result.m_IsValid, text);
        TEST_CHECK(IsAlive(scene, keep));
        TEST_CHECK(NodeCount(scene) == 1);
    }
}

TEST_CASE(NodeRecordRoundTripsThroughJson)
{
    SceneRegistry registry;
    TEST_REQUIRE(registry.m_IsReady);
    const reflect::TypeInfo* type = NodeRecordType(registry.m_Registry);
    TEST_REQUIRE(type != nullptr);
    NodeRecord record;
    record.m_Name = "wheel";
    record.m_Local.m_Position[1] = 2.5f;
    record.m_Local.m_Rotation[2] = 0.5f;
    record.m_IsVisible = false;
    record.m_ModelInstance = 3;
    std::string text;
    reflect::WriteJson(text, &record, *type);
    NodeRecord back;
    TEST_REQUIRE(reflect::ReadJson(text, &back, *type).m_IsOk);
    TEST_CHECK(back.m_Name == "wheel" && back.m_Local.m_Position[1] == 2.5f && back.m_Local.m_Rotation[2] == 0.5f);
    TEST_CHECK(!back.m_IsVisible && back.m_ModelInstance == 3 && back.m_SourceNode == NO_LINK);
}

TEST_CASE(SceneFilesReportErrorsWithoutAnErrorPointerAndSaveAtomically)
{
    SceneRegistry registry;
    TEST_REQUIRE(registry.m_IsReady);
    SceneTables scene = NewTestScene();
    CreateNode(scene, { .m_Name = "keep" });
    // A null error pointer used to be written through (a crash) on every failure path.
    TEST_CHECK(!LoadSceneFile(scene, registry.m_Registry, "no_such_scene_file.json", nullptr));
    TEST_CHECK(!SaveSceneFile(scene, registry.m_Registry, "no_such_scene_folder/scene.json", nullptr));
    std::string error;
    TEST_CHECK(!LoadSceneFile(scene, registry.m_Registry, "no_such_scene_file.json", &error));
    TEST_CHECK(!error.empty());

    // The save goes through a temporary file: when that file cannot be made, the old scene file stays as it was.
    // Each backend's test executable gets its own file: ctest runs prismlab_scene_tests and prismlab_scene_tests_entities in
    // parallel in the same folder, and a shared name made one fail with "File exists" on the other's temporary file.
#if defined(SCENE_TESTS_BACKEND_ENTITIES)
    const char* const path = "scene_tests_atomic_entities.json";
#else
    const char* const path = "scene_tests_atomic.json";
#endif
    TEST_REQUIRE(SaveSceneFile(scene, registry.m_Registry, path, &error));
    std::string saved;
    {
        std::FILE* file = std::fopen(path, "rb");
        TEST_REQUIRE(file != nullptr);
        char buffer[4096];
        size_t count = 0;
        while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
        {
            saved.append(buffer, count);
        }
        std::fclose(file);
    }
    const std::string temporaryPath = std::string(path) + ".tmp";
    std::filesystem::create_directories(temporaryPath);
    CreateNode(scene, { .m_Name = "second" });
    TEST_CHECK(!SaveSceneFile(scene, registry.m_Registry, path, &error));
    std::string after;
    {
        std::FILE* file = std::fopen(path, "rb");
        TEST_REQUIRE(file != nullptr);
        char buffer[4096];
        size_t count = 0;
        while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
        {
            after.append(buffer, count);
        }
        std::fclose(file);
    }
    TEST_CHECK(after == saved);
    std::filesystem::remove_all(temporaryPath);
    std::remove(path);
}

// ------------------------------------------------------------------------------------------------ history
TEST_CASE(RenameReparentAndTransformEditsUndoAndRedo)
{
    SceneTables scene = NewTestScene();
    SceneHistory history;
    const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
    const NodeHandle b = CreateNode(scene, { .m_Name = "b" });
    TEST_CHECK(EditRename(scene, history, a, "alpha"));
    TEST_CHECK(!EditRename(scene, history, a, "alpha"));  // same name: nothing recorded
    TEST_CHECK(EditReparent(scene, history, b, a) == SceneResult::OK);
    LocalTransformComponent moved;
    moved.m_Position[0] = 5.0f;
    TEST_CHECK(EditSetLocal(scene, history, b, moved));
    TEST_CHECK(EditSetVisible(scene, history, b, false));
    TEST_CHECK(history.m_UndoCount == 4);

    NodeRecord record;
    TEST_CHECK(UndoEdit(scene, history));  // visibility
    GetNodeRecord(scene, b, record);
    TEST_CHECK(record.m_IsVisible);
    TEST_CHECK(UndoEdit(scene, history));  // local
    GetNodeRecord(scene, b, record);
    TEST_CHECK(record.m_Local.m_Position[0] == 0.0f);
    TEST_CHECK(UndoEdit(scene, history));  // reparent
    TEST_CHECK(ParentOf(scene, b).m_Generation == 0);
    TEST_CHECK(UndoEdit(scene, history));  // rename
    GetNodeRecord(scene, a, record);
    TEST_CHECK(record.m_Name == "a");
    TEST_CHECK(!UndoEdit(scene, history));
    TEST_CHECK(CanRedo(history));

    TEST_CHECK(RedoEdit(scene, history));
    TEST_CHECK(RedoEdit(scene, history));
    TEST_CHECK(ParentOf(scene, b) == a);
    GetNodeRecord(scene, a, record);
    TEST_CHECK(record.m_Name == "alpha");

    // A new edit drops the redo tail.
    TEST_CHECK(EditRename(scene, history, b, "beta"));
    TEST_CHECK(!CanRedo(history));
    TEST_CHECK(CheckInvariants(scene).m_IsValid);
}

TEST_CASE(GroupedEditsUndoAsOneStep)
{
    SceneTables scene = NewTestScene();
    SceneHistory history;
    const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
    const NodeHandle b = CreateNode(scene, { .m_Name = "b" });
    const NodeHandle c = CreateNode(scene, { .m_Name = "c" });
    BeginHistoryGroup(history);
    EditReparent(scene, history, b, a);
    EditReparent(scene, history, c, a);
    EditRename(scene, history, a, "group");
    EndHistoryGroup(history);
    TEST_CHECK(EditRename(scene, history, c, "outside"));
    TEST_CHECK(UndoEdit(scene, history));  // the lone rename
    TEST_CHECK(UndoEdit(scene, history));  // the whole group
    TEST_CHECK(ParentOf(scene, b).m_Generation == 0 && ParentOf(scene, c).m_Generation == 0);
    NodeRecord record;
    GetNodeRecord(scene, a, record);
    TEST_CHECK(record.m_Name == "a");
    TEST_CHECK(RedoEdit(scene, history));
    TEST_CHECK(ParentOf(scene, b) == a && ParentOf(scene, c) == a);
}

TEST_CASE(RefusedReparentRecordsNothing)
{
    SceneTables scene = NewTestScene();
    SceneHistory history;
    const NodeHandle a = CreateNode(scene, { .m_Name = "a" });
    const NodeHandle b = CreateNode(scene, { .m_Parent = a, .m_Name = "b" });
    TEST_CHECK(EditReparent(scene, history, a, b) == SceneResult::CYCLE);
    TEST_CHECK(EditReparent(scene, history, b, a) == SceneResult::OK);  // already there
    TEST_CHECK(history.m_Edits.empty());
}

// ------------------------------------------------------------------------------------------------ model links
TEST_CASE(DecomposeAffineInvertsTheLocalMatrix)
{
    Random random;
    for (u32 i = 0; i < 200; ++i)
    {
        const LocalTransformComponent local = RandomLocal(random);
        LocalTransformComponent back;
        render::DecomposeAffine(LocalMatrix(local), back.m_Position, back.m_Rotation, back.m_Scale);
        TEST_REQUIRE(NearlyEqual(LocalMatrix(back), LocalMatrix(local)));
    }
}

TEST_CASE(GltfNodesFillTheSceneAndMatchTheImportedWorlds)
{
    render::ModelAsset model;
    TEST_REQUIRE(ImportHierarchy(model));
    TEST_REQUIRE(model.m_Nodes.size() == 3);
    TEST_CHECK(model.m_Nodes[1].m_Parent == 0 && model.m_Nodes[0].m_Parent == render::NO_INDEX);
    TEST_CHECK(model.m_Nodes[1].m_Name == "child");

    SceneTables scene = NewTestScene();
    std::vector<NodeHandle> handles;
    TEST_CHECK(FillSceneFromModel(scene, model, &handles) == 3);
    jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
    UpdateTransforms(scene, jobs);
    TEST_CHECK(CheckInvariants(scene).m_IsValid);
    TEST_REQUIRE(model.m_Instances.size() == 2);
    for (const render::ModelInstance& instance : model.m_Instances)
    {
        const NodeHandle node = handles[instance.m_Node];
        TEST_CHECK(NearlyEqual(WorldOf(scene, node), instance.m_WorldFromLocal));
    }
    NodeRecord record;
    GetNodeRecord(scene, handles[2], record);
    TEST_CHECK(record.m_Name == "spinner" && record.m_SourceNode == 2 && record.m_ModelInstance == NO_LINK);
    TEST_CHECK(std::fabs(record.m_Local.m_Rotation[1] - 0.7071068f) < MATRIX_TOLERANCE);
}

TEST_CASE(BuiltInModelsBecomeARootWithOneNodePerInstance)
{
    const render::ModelAsset model = render::MakeMaterialGridModel(3, 2);
    SceneTables scene = NewTestScene();
    TEST_CHECK(FillSceneFromModel(scene, model) == 1 + model.m_Instances.size());
    jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
    UpdateTransforms(scene, jobs);
    std::vector<core::Affine> worlds;
    std::vector<u8> shown;
    ExportInstanceWorlds(scene, static_cast<u32>(model.m_Instances.size()), worlds, shown);
    for (size_t i = 0; i < model.m_Instances.size(); ++i)
    {
        TEST_CHECK(shown[i] == 1);
        TEST_CHECK(NearlyEqual(worlds[i], model.m_Instances[i].m_WorldFromLocal));
    }
}

TEST_CASE(ExtractionAddsMovesAndRemovesInstanceRows)
{
    render::ModelAsset model;
    TEST_REQUIRE(ImportHierarchy(model));
    render::MeshTable meshes = render::CreateMeshTable(16);
    render::MaterialTable materials = render::CreateMaterialTable(16);
    std::vector<render::MeshHandle> primitiveMeshes;
    for (const render::ModelPrimitive& primitive : model.m_Primitives)
    {
        primitiveMeshes.push_back(render::AddMesh(meshes, primitive.m_Mesh));
    }
    const render::MaterialHandle material = render::AddMaterial(materials, {});
    const ModelBinding binding = { .m_Model = &model, .m_PrimitiveMeshes = primitiveMeshes, .m_DefaultMaterial = material };
    render::InstanceTable instances;

    SceneTables scene = NewTestScene();
    std::vector<NodeHandle> handles;
    FillSceneFromModel(scene, model, &handles);
    jobs::JobSystem jobs({ .m_WorkerThreadCount = 0 });
    UpdateTransforms(scene, jobs);
    ExtractStats stats = ExtractToInstances(scene, binding, instances, meshes);
    TEST_CHECK(stats.m_Added == 2 && stats.m_Updated == 0 && stats.m_Removed == 0);
    TEST_CHECK(render::LiveInstanceCount(instances) == 2);

    // Idle frame: nothing happens.
    UpdateTransforms(scene, jobs);
    stats = ExtractToInstances(scene, binding, instances, meshes);
    TEST_CHECK(stats.m_Added == 0 && stats.m_Updated == 0 && stats.m_Removed == 0);

    // Moving the parent moves both instances (the child follows).
    LocalTransformComponent moved = {};
    moved.m_Position[0] = 10.0f;
    SetLocal(scene, handles[0], moved);
    UpdateTransforms(scene, jobs);
    stats = ExtractToInstances(scene, binding, instances, meshes);
    TEST_CHECK(stats.m_Updated == 2);
    const u32 parentRow = scene.m_Runtime.m_RenderRows[RowOf(scene, handles[0])];
    TEST_REQUIRE(parentRow != NO_LINK);
    TEST_CHECK(instances.m_WorldFromLocal[parentRow].m_Values[3] == 10.0f);

    // Hiding the parent hides the child too: both rows go back; showing adds them again.
    SetVisible(scene, handles[0], false);
    UpdateTransforms(scene, jobs);
    stats = ExtractToInstances(scene, binding, instances, meshes);
    TEST_CHECK(stats.m_Removed == 2 && render::LiveInstanceCount(instances) == 0);
    SetVisible(scene, handles[0], true);
    UpdateTransforms(scene, jobs);
    stats = ExtractToInstances(scene, binding, instances, meshes);
    TEST_CHECK(stats.m_Added == 2 && render::LiveInstanceCount(instances) == 2);

    // Destroying a node releases its row at the next extraction.
    DestroyNode(scene, handles[1]);
    UpdateTransforms(scene, jobs);
    stats = ExtractToInstances(scene, binding, instances, meshes);
    TEST_CHECK(stats.m_Removed == 1 && render::LiveInstanceCount(instances) == 1);
    render::DestroyMaterialTable(materials);
    render::DestroyMeshTable(meshes);
}

// ------------------------------------------------------------------------------------------------ backend switch
TEST_CASE(BackendSwitchGivesTheSameWorldsAtAnyDepth)
{
    Random random;
    SceneTables dod;
    SetSceneBackend(dod, SceneBackend::DOD);
    SceneTables entities;
    SetSceneBackend(entities, SceneBackend::ENTITIES);
    BuildRandomScene(dod, random, 500);
    random = Random{};
    BuildRandomScene(entities, random, 500);
    jobs::JobSystem jobs(WORKER_THREADS);
    UpdateTransforms(dod, jobs);
    UpdateTransforms(entities, jobs);
    TEST_CHECK(SceneChecksum(dod) == SceneChecksum(entities));
    TEST_CHECK(AllWorldsMatchReference(entities));
    TEST_CHECK(entities.m_Runtime.m_EntityFallbackCount == (IsEntityBackendAvailable() ? 0u : 1u));

    // Switching at run time recomputes every row on the new backend; the result is the same.
    SetSceneBackend(dod, SceneBackend::ENTITIES);
    UpdateTransforms(dod, jobs);
    TEST_CHECK(SceneChecksum(dod) == SceneChecksum(entities));

    // A 1000-level chain: the entity store hierarchy pass has no depth limit, so nothing falls back to the DOD kernel.
    constexpr u32 DEEP_LEVELS = 1000;
    SceneTables deep;
    SetSceneBackend(deep, SceneBackend::ENTITIES);
    NodeHandle tip = CreateNode(deep, { .m_Name = "0" });
    for (u32 depth = 1; depth < DEEP_LEVELS; ++depth)
    {
        tip = CreateNode(deep, { .m_Parent = tip, .m_Local = { .m_Position = { 1.0f, 0.0f, 0.0f } } });
    }
    UpdateTransforms(deep, jobs);
    TEST_CHECK(deep.m_Runtime.m_EntityFallbackCount == (IsEntityBackendAvailable() ? 0u : 1u));
    TEST_CHECK(WorldOf(deep, tip).m_Values[3] == static_cast<f32>(DEEP_LEVELS - 1));
    SceneBackend parsed = SceneBackend::DOD;
    TEST_CHECK(ParseSceneBackend("entities", parsed) && parsed == SceneBackend::ENTITIES);
    TEST_CHECK(!ParseSceneBackend("archetype", parsed));
}
